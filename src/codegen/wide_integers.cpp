// Integers wider than 128 bits, rewritten into 64-bit limbs.
//
// Instruction selection keeps integers of up to 128 bits in one or two registers. Every value
// of a wider integer type iN becomes k = ceil(N / 64) values of type i64, its limbs, lowest
// first; the bits of the top limb above N are kept zero. Each instruction on such values
// becomes instructions on the limbs: carries go through i128 additions, compares and shifts
// work limb by limb, and a shift by a variable amount moves whole limbs in log2(k) steps of
// selects before shifting bits. Multiplication of up to 512 bits is inline; wider ones, and
// all division and conversion to and from floats, call the runtime (float_runtime.lil) on
// copies of the limbs in stack slots. Memory is read and written a limb at a time, in the
// layout LIL gives the integer (the low bytes first, ceil(N / 8) of them). Block parameters
// become one parameter per limb.
//
// Functions take and return such integers the way C takes and returns _BitInt(N): on x86-64
// as an array of 64-bit limbs ([k x i64], passed in memory), on AArch64 as an array of 128-bit
// chunks ([ceil(N / 128) x i128], passed by reference). Calls to declarations and through
// pointers change the same way, so every function in every module agrees.

#include "alpine/codegen/codegen.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/dominators.hpp"

#include <algorithm>
#include <expected>
#include <string>
#include <unordered_map>
#include <vector>

namespace alpine::codegen {

namespace {

using limb_list = std::vector<lil::value*>;

bool is_wide(const lil::type* t) {
    return t->is_integer() && t->integer_width() > 128;
}

bool passes_wide(const lil::type* signature) {
    return is_wide(signature->return_type()) || std::ranges::any_of(signature->params(), is_wide);
}

/// Multiplications of at most this many limbs are inline.
constexpr usize inline_multiply_limbs = 8;

class widener {
public:
    explicit widener(lil::module& m) : m_(m), types_(m.types()), b_(m), layout_(m.layout()) {}

    std::expected<usize, std::string> run() {
        for (lil::function* f : m_.functions()) {
            if (!f->is_declaration() && passes_wide(f->signature())) {
                convert_signature(*f);
            }
        }
        // Rewriting declares runtime functions, so walk a copy of the list.
        std::vector<lil::function*> functions(m_.functions().begin(), m_.functions().end());
        for (lil::function* f : functions) {
            if (f->is_declaration()) {
                continue;
            }
            if (auto r = run(*f); !r) {
                return std::unexpected(r.error());
            }
        }
        return rewritten_;
    }

private:
    // ---- Types -------------------------------------------------------------------------------

    static usize limbs(const lil::type* t) { return (t->integer_width() + 63) / 64; }
    /// Bits of the top limb above the integer.
    static u32 padding(const lil::type* t) {
        return static_cast<u32>(64 * limbs(t) - t->integer_width());
    }

    /// The type a function takes or returns a wide integer as, as C does for _BitInt.
    const lil::type* carrier(const lil::type* t) {
        if (m_.target().arch == arch::aarch64) {
            return types_.array(types_.i128(), (t->integer_width() + 127) / 128);
        }
        return types_.array(types_.i64(), limbs(t));
    }

    const lil::type* carried_signature(const lil::type* s) {
        std::vector<const lil::type*> params;
        for (const lil::type* p : s->params()) {
            params.push_back(is_wide(p) ? carrier(p) : p);
        }
        const lil::type* result = s->return_type();
        return types_.function(is_wide(result) ? carrier(result) : result, params,
                               s->is_variadic());
    }

    // ---- Constants and small helpers ---------------------------------------------------------

    lil::value* c64(u64 v) { return m_.get_int(types_.i64(), v); }
    lil::value* c128(u64 v) { return m_.get_int(types_.i128(), v); }
    lil::value* c1(bool v) { return m_.get_bool(v); }

    lil::value* bin(lil::opcode op, lil::value* a, lil::value* b, u16 flags = 0) {
        return b_.binary(op, a, b, flags);
    }
    lil::value* zext(lil::value* v, const lil::type* t) {
        return v->ty() == t ? v : b_.cast(lil::opcode::zext, v, t);
    }
    lil::value* trunc(lil::value* v, const lil::type* t) {
        return v->ty() == t ? v : b_.cast(lil::opcode::trunc, v, t);
    }
    lil::value* bool_not(lil::value* v) { return bin(lil::opcode::xor_, v, c1(true)); }
    /// hi:lo as an i128.
    lil::value* concat(lil::value* hi, lil::value* lo) {
        lil::value* h = bin(lil::opcode::shl, zext(hi, types_.i128()), c128(64));
        return bin(lil::opcode::or_, h, zext(lo, types_.i128()));
    }

    /// Clears the bits of the top limb above the integer.
    void canonical(limb_list& l, const lil::type* t) {
        if (u32 pad = padding(t); pad != 0) {
            l.back() = bin(lil::opcode::and_, l.back(), c64(~u64{0} >> pad));
        }
    }

    /// The limbs with the top one sign-extended from the integer's top bit.
    limb_list sign_extended(limb_list l, const lil::type* t) {
        if (u32 pad = padding(t); pad != 0) {
            lil::value* up = bin(lil::opcode::shl, l.back(), c64(pad));
            l.back() = bin(lil::opcode::ashr, up, c64(pad));
        }
        return l;
    }

    /// All ones when the (sign-extended) limbs are negative, otherwise zero.
    lil::value* sign_of(const limb_list& extended) {
        return bin(lil::opcode::ashr, extended.back(), c64(63));
    }

    // ---- Values ------------------------------------------------------------------------------

    /// The limbs of v, at the builder's insertion point.
    limb_list limbs_of(lil::value* v) {
        if (auto it = limbs_.find(v); it != limbs_.end()) {
            return it->second;
        }
        usize k = limbs(v->ty());
        if (v->kind() == lil::value_kind::constant_int) {
            const apint& value = static_cast<lil::constant_int*>(v)->get();
            std::span<const u64> words = value.words();
            limb_list l;
            for (usize n = 0; n < k; ++n) {
                l.push_back(c64(n < words.size() ? words[n] : 0));
            }
            return l;
        }
        // Poison, or a value only defined in unreachable code.
        return limb_list(k, m_.get_poison(types_.i64()));
    }

    void finish(lil::instruction& i, limb_list l) {
        limbs_[&i] = std::move(l);
        dead_.push_back(&i);
        ++rewritten_;
    }

    void replace(lil::instruction& i, lil::value* v) {
        i.replace_all_uses_with(v);
        dead_.push_back(&i);
        ++rewritten_;
    }

    // ---- Memory ------------------------------------------------------------------------------

    lil::value* at(lil::value* pointer, u64 offset) {
        return offset == 0 ? pointer : b_.ptradd(pointer, c64(offset));
    }

    /// A stack slot of type t, allocated at the start of the function.
    lil::value* make_slot(const lil::type* t) {
        lil::builder entry(m_);
        entry.set_insert_point(function_->entry()->instructions().front());
        return entry.alloca_(t, std::max<u64>(layout_.alignment(t), 16));
    }

    lil::value* limb_slot(usize k) { return make_slot(types_.array(types_.i64(), k)); }

    /// Pieces of a partial top limb: powers of two, largest first, so each is aligned to its
    /// size within the limb.
    static std::vector<u64> pieces(u64 bytes) {
        std::vector<u64> r;
        for (u64 p = 4; p != 0; p /= 2) {
            if ((bytes & p) != 0) {
                r.push_back(p);
            }
        }
        return r;
    }

    /// Reads an integer of type t from memory, in LIL's layout.
    limb_list load_limbs(const lil::type* t, lil::value* pointer, u64 align, u16 flags) {
        u64 bytes = layout_.store_size(t);
        limb_list l;
        for (u64 n = 0; n + 8 <= bytes; n += 8) {
            l.push_back(b_.load(types_.i64(), at(pointer, n), std::min<u64>(align, 8), flags));
        }
        if (u64 rest = bytes % 8; rest != 0) {
            u64 base = bytes - rest;
            u64 offset = 0;
            lil::value* top = nullptr;
            for (u64 p : pieces(rest)) {
                const lil::type* piece = types_.integer(static_cast<u32>(8 * p));
                lil::value* x =
                    b_.load(piece, at(pointer, base + offset), std::min(align, p), flags);
                x = zext(x, types_.i64());
                if (offset != 0) {
                    x = bin(lil::opcode::shl, x, c64(8 * offset));
                }
                top = top == nullptr ? x : bin(lil::opcode::or_, top, x);
                offset += p;
            }
            l.push_back(top);
        }
        canonical(l, t);
        return l;
    }

    void store_limbs(const limb_list& l, const lil::type* t, lil::value* pointer, u64 align,
                     u16 flags) {
        u64 bytes = layout_.store_size(t);
        for (u64 n = 0; n + 8 <= bytes; n += 8) {
            b_.store(l[n / 8], at(pointer, n), std::min<u64>(align, 8), flags);
        }
        if (u64 rest = bytes % 8; rest != 0) {
            u64 base = bytes - rest;
            u64 offset = 0;
            for (u64 p : pieces(rest)) {
                const lil::type* piece = types_.integer(static_cast<u32>(8 * p));
                lil::value* x = l.back();
                if (offset != 0) {
                    x = bin(lil::opcode::lshr, x, c64(8 * offset));
                }
                b_.store(trunc(x, piece), at(pointer, base + offset), std::min(align, p), flags);
                offset += p;
            }
        }
    }

    /// Writes whole limbs to a slot of 64-bit limbs.
    void put_limbs(const limb_list& l, lil::value* slot) {
        for (usize n = 0; n < l.size(); ++n) {
            b_.store(l[n], at(slot, 8 * n), 8);
        }
    }

    limb_list get_limbs(lil::value* slot, usize k) {
        limb_list l;
        for (usize n = 0; n < k; ++n) {
            l.push_back(b_.load(types_.i64(), at(slot, 8 * n), 8));
        }
        return l;
    }

    /// The limbs as the array a function takes them as.
    lil::value* to_carrier(const limb_list& l, const lil::type* t) {
        const lil::type* c = carrier(t);
        lil::value* slot = make_slot(c);
        limb_list all = l;
        all.resize(layout_.store_size(c) / 8, c64(0));
        put_limbs(all, slot);
        return b_.load(c, slot, layout_.alignment(c));
    }

    limb_list from_carrier(lil::value* c, const lil::type* t) {
        lil::value* slot = make_slot(c->ty());
        b_.store(c, slot, layout_.alignment(c->ty()));
        limb_list l = get_limbs(slot, limbs(t));
        canonical(l, t);
        return l;
    }

    // ---- Runtime -----------------------------------------------------------------------------

    lil::value* runtime(std::string_view name, const lil::type* result,
                        std::initializer_list<lil::value*> args) {
        std::string full = "alpine_rt_wide_" + std::string(name);
        lil::function* f = m_.find_function(full);
        if (f == nullptr) {
            std::vector<const lil::type*> params;
            for (lil::value* a : args) {
                params.push_back(a->ty());
            }
            f = m_.create_function(full, types_.function(result, params), lil::linkage::external);
        }
        std::vector<lil::value*> list(args);
        return b_.call(f, list);
    }

    // ---- Arithmetic --------------------------------------------------------------------------

    /// a + b + carry_in, modulo 2^(64k).
    limb_list add(const limb_list& a, const limb_list& b, bool carry_in) {
        limb_list r;
        lil::value* carry = carry_in ? c128(1) : nullptr;
        for (usize j = 0; j < a.size(); ++j) {
            lil::value* t =
                bin(lil::opcode::add, zext(a[j], types_.i128()), zext(b[j], types_.i128()));
            if (carry != nullptr) {
                t = bin(lil::opcode::add, t, carry);
            }
            r.push_back(trunc(t, types_.i64()));
            if (j + 1 < a.size()) {
                carry = bin(lil::opcode::lshr, t, c128(64));
            }
        }
        return r;
    }

    limb_list subtract(const limb_list& a, const limb_list& b) {
        limb_list flipped;
        for (lil::value* x : b) {
            flipped.push_back(bin(lil::opcode::xor_, x, c64(~u64{0})));
        }
        return add(a, flipped, true);
    }

    limb_list multiply(const limb_list& a, const limb_list& b) {
        usize k = a.size();
        if (k > inline_multiply_limbs) {
            lil::value* sa = limb_slot(k);
            lil::value* sb = limb_slot(k);
            lil::value* sr = limb_slot(k);
            put_limbs(a, sa);
            put_limbs(b, sb);
            runtime("mul", types_.void_type(), {sr, sa, sb, c64(k)});
            return get_limbs(sr, k);
        }
        limb_list r(k, c64(0));
        for (usize i = 0; i < k; ++i) {
            lil::value* ai = zext(a[i], types_.i128());
            lil::value* carry = nullptr;
            for (usize j = 0; i + j < k; ++j) {
                lil::value* t = bin(lil::opcode::mul, ai, zext(b[j], types_.i128()));
                if (i != 0) {
                    t = bin(lil::opcode::add, t, zext(r[i + j], types_.i128()));
                }
                if (carry != nullptr) {
                    t = bin(lil::opcode::add, t, carry);
                }
                r[i + j] = trunc(t, types_.i64());
                if (i + j + 1 < k) {
                    carry = bin(lil::opcode::lshr, t, c128(64));
                }
            }
        }
        return r;
    }

    limb_list divide(lil::opcode op, const limb_list& a, const limb_list& b, const lil::type* t) {
        bool is_signed = op == lil::opcode::sdiv || op == lil::opcode::srem;
        usize k = a.size();
        lil::value* sa = limb_slot(k);
        lil::value* sb = limb_slot(k);
        lil::value* sq = limb_slot(k);
        lil::value* sr = limb_slot(k);
        put_limbs(is_signed ? sign_extended(a, t) : a, sa);
        put_limbs(is_signed ? sign_extended(b, t) : b, sb);
        runtime("divrem", types_.void_type(),
                {sq, sr, sa, sb, c64(t->integer_width()), c1(is_signed)});
        bool quotient = op == lil::opcode::udiv || op == lil::opcode::sdiv;
        limb_list r = get_limbs(quotient ? sq : sr, k);
        canonical(r, t);
        return r;
    }

    /// Whole limbs by a constant amount: hi:lo shifted left by bits, the top 64 bits.
    lil::value* funnel_left(lil::value* hi, lil::value* lo, u64 bits) {
        if (bits == 0) {
            return hi;
        }
        lil::value* h = bin(lil::opcode::shl, hi, c64(bits));
        return bin(lil::opcode::or_, h, bin(lil::opcode::lshr, lo, c64(64 - bits)));
    }

    /// hi:lo shifted right by bits, the low 64 bits.
    lil::value* funnel_right(lil::value* hi, lil::value* lo, u64 bits) {
        if (bits == 0) {
            return lo;
        }
        lil::value* l = bin(lil::opcode::lshr, lo, c64(bits));
        return bin(lil::opcode::or_, l, bin(lil::opcode::shl, hi, c64(64 - bits)));
    }

    limb_list shift(lil::opcode op, const limb_list& value, const limb_list& amount,
                    const lil::type* t) {
        usize k = value.size();
        bool left = op == lil::opcode::shl;
        limb_list a = op == lil::opcode::ashr ? sign_extended(value, t) : value;
        lil::value* fill = op == lil::opcode::ashr ? sign_of(a) : c64(0);
        // Limb n of a, or what lies beyond it.
        auto limb = [&](usize n, bool below) -> lil::value* {
            if (n < k) {
                return a[n];
            }
            return below ? c64(0) : fill;
        };
        limb_list r;
        const auto* known = amount[0]->kind() == lil::value_kind::constant_int
                                ? static_cast<const lil::constant_int*>(amount[0])
                                : nullptr;
        bool constant = known != nullptr;
        for (usize n = 1; n < k && constant; ++n) {
            constant = amount[n]->kind() == lil::value_kind::constant_int &&
                       static_cast<const lil::constant_int*>(amount[n])->get().is_zero();
        }
        if (constant) {
            u64 s = known->get().low_u64();
            if (s >= t->integer_width()) {
                return limb_list(k, m_.get_poison(types_.i64()));
            }
            usize words = s / 64;
            u64 bits = s % 64;
            for (usize j = 0; j < k; ++j) {
                if (left) {
                    lil::value* hi = j >= words ? a[j - words] : c64(0);
                    lil::value* lo = j >= words + 1 ? a[j - words - 1] : c64(0);
                    r.push_back(funnel_left(hi, lo, bits));
                } else {
                    r.push_back(
                        funnel_right(limb(j + words + 1, false), limb(j + words, false), bits));
                }
            }
            canonical(r, t);
            return r;
        }
        // Whole limbs first, a power of two of them at a time, then the bits within a limb.
        lil::value* s = amount[0];
        lil::value* words = bin(lil::opcode::lshr, s, c64(6));
        r = a;
        for (usize step = 1; step < k; step *= 2) {
            lil::value* bit = bin(lil::opcode::and_, words, c64(step));
            lil::value* on = b_.icmp(lil::int_predicate::ne, bit, c64(0));
            limb_list moved;
            for (usize j = 0; j < k; ++j) {
                lil::value* from = nullptr;
                if (left) {
                    from = j >= step ? r[j - step] : c64(0);
                } else {
                    from = j + step < k ? r[j + step] : fill;
                }
                moved.push_back(b_.select(on, from, r[j]));
            }
            r = std::move(moved);
        }
        lil::value* bits = zext(bin(lil::opcode::and_, s, c64(63)), types_.i128());
        limb_list out;
        for (usize j = 0; j < k; ++j) {
            if (left) {
                lil::value* lo = j > 0 ? r[j - 1] : c64(0);
                lil::value* up = bin(lil::opcode::shl, concat(r[j], lo), bits);
                out.push_back(trunc(bin(lil::opcode::lshr, up, c128(64)), types_.i64()));
            } else {
                lil::value* hi = j + 1 < k ? r[j + 1] : fill;
                lil::value* down = bin(lil::opcode::lshr, concat(hi, r[j]), bits);
                out.push_back(trunc(down, types_.i64()));
            }
        }
        canonical(out, t);
        return out;
    }

    limb_list bitwise(lil::opcode op, const limb_list& a, const limb_list& b) {
        limb_list r;
        for (usize j = 0; j < a.size(); ++j) {
            r.push_back(bin(op, a[j], b[j]));
        }
        return r;
    }

    /// a < b, comparing the top limb signed or not.
    lil::value* less(const limb_list& a, const limb_list& b, bool is_signed) {
        lil::value* lt = b_.icmp(lil::int_predicate::ult, a[0], b[0]);
        for (usize j = 1; j < a.size(); ++j) {
            bool top = j + 1 == a.size();
            auto p = top && is_signed ? lil::int_predicate::slt : lil::int_predicate::ult;
            lil::value* same = b_.icmp(lil::int_predicate::eq, a[j], b[j]);
            lt = b_.select(same, lt, b_.icmp(p, a[j], b[j]));
        }
        return lt;
    }

    lil::value* equal(const limb_list& a, const limb_list& b) {
        lil::value* diff = nullptr;
        for (usize j = 0; j < a.size(); ++j) {
            lil::value* x = bin(lil::opcode::xor_, a[j], b[j]);
            diff = diff == nullptr ? x : bin(lil::opcode::or_, diff, x);
        }
        return b_.icmp(lil::int_predicate::eq, diff, c64(0));
    }

    lil::value* compare(lil::int_predicate p, limb_list a, limb_list b, const lil::type* t) {
        using lil::int_predicate;
        switch (p) {
        case int_predicate::eq:
            return equal(a, b);
        case int_predicate::ne:
            return bool_not(equal(a, b));
        default:
            break;
        }
        bool is_signed = p == int_predicate::slt || p == int_predicate::sle ||
                         p == int_predicate::sgt || p == int_predicate::sge;
        if (is_signed) {
            a = sign_extended(std::move(a), t);
            b = sign_extended(std::move(b), t);
        }
        switch (p) {
        case int_predicate::ult:
        case int_predicate::slt:
            return less(a, b, is_signed);
        case int_predicate::ugt:
        case int_predicate::sgt:
            return less(b, a, is_signed);
        case int_predicate::ule:
        case int_predicate::sle:
            return bool_not(less(b, a, is_signed));
        default:
            return bool_not(less(a, b, is_signed));
        }
    }

    // ---- Casts -------------------------------------------------------------------------------

    /// An integer of at most 128 bits, extended to k limbs.
    limb_list extend_narrow(lil::value* v, usize k, bool is_signed) {
        u32 width = v->ty()->integer_width();
        lil::opcode ext = is_signed ? lil::opcode::sext : lil::opcode::zext;
        limb_list l;
        if (width <= 64) {
            l.push_back(width < 64 ? b_.cast(ext, v, types_.i64()) : v);
        } else {
            lil::value* x = width < 128 ? b_.cast(ext, v, types_.i128()) : v;
            l.push_back(trunc(x, types_.i64()));
            l.push_back(trunc(bin(lil::opcode::lshr, x, c128(64)), types_.i64()));
        }
        lil::value* fill = is_signed ? bin(lil::opcode::ashr, l.back(), c64(63)) : c64(0);
        l.resize(k, fill);
        return l;
    }

    /// The low bits of the limbs as an integer of at most 128 bits.
    lil::value* truncate_narrow(const limb_list& l, const lil::type* to) {
        if (to->integer_width() <= 64) {
            return trunc(l[0], to);
        }
        return trunc(concat(l[1], l[0]), to);
    }

    std::pair<u64, u64> float_fields(const lil::type* t) {
        float_format_info info = alpine::info(t->float_kind());
        return {info.mantissa_bits, info.exponent_bits};
    }

    lil::value* int_to_float(const limb_list& value, const lil::type* from, bool is_signed,
                             const lil::type* to) {
        usize k = value.size();
        lil::value* slot = limb_slot(k);
        put_limbs(is_signed ? sign_extended(value, from) : value, slot);
        auto [f, eb] = float_fields(to);
        lil::value* bits =
            runtime("from_int", types_.i128(), {slot, c64(k), c1(is_signed), c64(f), c64(eb)});
        const lil::type* raw = types_.integer(bit_width(to->float_kind()));
        return b_.cast(lil::opcode::bitcast, trunc(bits, raw), to);
    }

    limb_list float_to_int(lil::value* v, const lil::type* to) {
        usize k = limbs(to);
        const lil::type* raw = types_.integer(bit_width(v->ty()->float_kind()));
        lil::value* bits = zext(b_.cast(lil::opcode::bitcast, v, raw), types_.i128());
        auto [f, eb] = float_fields(v->ty());
        lil::value* slot = limb_slot(k);
        runtime("to_int", types_.void_type(), {slot, c64(k), bits, c64(f), c64(eb)});
        limb_list l = get_limbs(slot, k);
        canonical(l, to);
        return l;
    }

    /// A bitcast to or from a wide integer, through a stack slot.
    void reinterpret(lil::instruction& i) {
        lil::value* v = i.operand(0);
        const lil::type* from = v->ty();
        const lil::type* to = i.ty();
        u64 size = std::max(layout_.store_size(from), layout_.store_size(to));
        lil::value* slot = make_slot(types_.array(types_.i8(), size));
        if (is_wide(from)) {
            store_limbs(limbs_of(v), from, slot, 16, 0);
        } else {
            b_.store(v, slot, 16);
        }
        if (is_wide(to)) {
            finish(i, load_limbs(to, slot, 16, 0));
        } else {
            replace(i, b_.load(to, slot, 16));
        }
    }

    void cast(lil::instruction& i) {
        lil::value* v = i.operand(0);
        const lil::type* from = v->ty();
        const lil::type* to = i.ty();
        switch (i.op()) {
        case lil::opcode::trunc:
            if (is_wide(to)) {
                limb_list l = limbs_of(v);
                l.resize(limbs(to));
                canonical(l, to);
                finish(i, std::move(l));
            } else {
                replace(i, truncate_narrow(limbs_of(v), to));
            }
            return;
        case lil::opcode::zext:
        case lil::opcode::sext: {
            bool is_signed = i.op() == lil::opcode::sext;
            limb_list l;
            if (is_wide(from)) {
                l = limbs_of(v);
                if (is_signed) {
                    l = sign_extended(std::move(l), from);
                }
                lil::value* fill = is_signed ? sign_of(l) : c64(0);
                l.resize(limbs(to), fill);
            } else {
                l = extend_narrow(v, limbs(to), is_signed);
            }
            canonical(l, to);
            finish(i, std::move(l));
            return;
        }
        case lil::opcode::ptrtoint:
            finish(i, extend_narrow(b_.cast(lil::opcode::ptrtoint, v, types_.i64()), limbs(to),
                                    false));
            return;
        case lil::opcode::inttoptr:
            replace(i, b_.cast(lil::opcode::inttoptr, limbs_of(v)[0], to));
            return;
        case lil::opcode::uitofp:
        case lil::opcode::sitofp:
            replace(i, int_to_float(limbs_of(v), from, i.op() == lil::opcode::sitofp, to));
            return;
        case lil::opcode::fptoui:
        case lil::opcode::fptosi:
            finish(i, float_to_int(v, to));
            return;
        case lil::opcode::bitcast:
            reinterpret(i);
            return;
        default:
            return; // reported by the check at the end
        }
    }

    // ---- Functions and control flow ----------------------------------------------------------

    void convert_signature(lil::function& f) {
        function_ = &f;
        std::vector<lil::argument*> args = f.replace_signature(carried_signature(f.signature()));
        b_.set_insert_point(f.entry()->instructions().front());
        for (usize n = 0; n < args.size(); ++n) {
            lil::argument* a = args[n];
            if (is_wide(a->ty())) {
                limbs_[a] = from_carrier(f.arg(n), a->ty());
            } else {
                a->replace_all_uses_with(f.arg(n));
            }
        }
    }

    std::expected<void, std::string> run(lil::function& f) {
        function_ = &f;
        dead_.clear();
        lil::dominator_tree dt(f);
        std::vector<lil::basic_block*> order = dt.reverse_post_order();
        for (lil::basic_block& block : f.blocks()) {
            if (!dt.reachable(&block)) {
                order.push_back(&block);
            }
        }

        // Each wide block parameter becomes one parameter per limb, added at the end.
        std::vector<std::pair<lil::basic_block*, usize>> old_params;
        for (lil::basic_block* block : order) {
            usize count = block->params().size();
            for (usize n = 0; n < count; ++n) {
                lil::block_param* p = block->param(n);
                if (!is_wide(p->ty())) {
                    continue;
                }
                limb_list l;
                for (usize k = 0; k < limbs(p->ty()); ++k) {
                    l.push_back(block->add_param(types_.i64()));
                }
                limbs_[p] = std::move(l);
                old_params.emplace_back(block, n);
            }
        }

        for (lil::basic_block* block : order) {
            std::vector<lil::instruction*> work;
            for (lil::instruction& i : block->instructions()) {
                work.push_back(&i);
            }
            for (lil::instruction* i : work) {
                visit(*i);
            }
        }

        for (lil::instruction* i : dead_) {
            if (i->has_uses()) {
                i->replace_all_uses_with(m_.get_poison(i->ty()));
            }
        }
        for (lil::instruction* i : dead_) {
            i->erase_from_parent();
        }
        for (auto it = old_params.rbegin(); it != old_params.rend(); ++it) {
            lil::block_param* p = it->first->param(it->second);
            if (p->has_uses()) {
                p->replace_all_uses_with(m_.get_poison(p->ty()));
            }
            it->first->erase_param(it->second);
        }

        for (lil::basic_block& block : f.blocks()) {
            for (lil::instruction& i : block.instructions()) {
                bool left = is_wide(i.ty());
                for (usize n = 0; n < i.operand_count(); ++n) {
                    left = left || is_wide(i.operand(n)->ty());
                }
                if (left) {
                    return std::unexpected("in function '@" + std::string(f.name()) +
                                           "': cannot split '" +
                                           std::string(lil::opcode_name(i.op())) +
                                           "' on integers wider than 128 bits into limbs");
                }
            }
        }
        return {};
    }

    void visit(lil::instruction& i) {
        b_.set_insert_point(&i);
        b_.set_location(i.location());
        switch (i.op()) {
        case lil::opcode::call:
            visit_call(i);
            return;
        case lil::opcode::ret:
            if (i.operand_count() != 0 && is_wide(i.operand(0)->ty())) {
                b_.ret(to_carrier(limbs_of(i.operand(0)), i.operand(0)->ty()));
                dead_.push_back(&i);
                ++rewritten_;
            }
            return;
        case lil::opcode::jmp:
        case lil::opcode::br:
        case lil::opcode::switch_:
            visit_edges(i);
            return;
        default:
            break;
        }
        bool any = is_wide(i.ty());
        for (usize n = 0; n < i.operand_count(); ++n) {
            any = any || is_wide(i.operand(n)->ty());
        }
        if (!any) {
            return;
        }
        const lil::type* t = i.ty();
        switch (i.op()) {
        case lil::opcode::add:
            finish(i,
                   with_canonical(add(limbs_of(i.operand(0)), limbs_of(i.operand(1)), false), t));
            return;
        case lil::opcode::sub:
            finish(i, with_canonical(subtract(limbs_of(i.operand(0)), limbs_of(i.operand(1))), t));
            return;
        case lil::opcode::mul:
            finish(i, with_canonical(multiply(limbs_of(i.operand(0)), limbs_of(i.operand(1))), t));
            return;
        case lil::opcode::udiv:
        case lil::opcode::sdiv:
        case lil::opcode::urem:
        case lil::opcode::srem:
            finish(i, divide(i.op(), limbs_of(i.operand(0)), limbs_of(i.operand(1)), t));
            return;
        case lil::opcode::shl:
        case lil::opcode::lshr:
        case lil::opcode::ashr:
            finish(i, shift(i.op(), limbs_of(i.operand(0)), limbs_of(i.operand(1)), t));
            return;
        case lil::opcode::and_:
        case lil::opcode::or_:
        case lil::opcode::xor_:
            finish(i, bitwise(i.op(), limbs_of(i.operand(0)), limbs_of(i.operand(1))));
            return;
        case lil::opcode::icmp:
            replace(i, compare(i.int_pred(), limbs_of(i.operand(0)), limbs_of(i.operand(1)),
                               i.operand(0)->ty()));
            return;
        case lil::opcode::select: {
            limb_list a = limbs_of(i.operand(1));
            limb_list b = limbs_of(i.operand(2));
            limb_list r;
            for (usize j = 0; j < a.size(); ++j) {
                r.push_back(b_.select(i.operand(0), a[j], b[j]));
            }
            finish(i, std::move(r));
            return;
        }
        case lil::opcode::freeze: {
            limb_list r;
            for (lil::value* x : limbs_of(i.operand(0))) {
                r.push_back(b_.freeze(x));
            }
            canonical(r, t);
            finish(i, std::move(r));
            return;
        }
        case lil::opcode::load: {
            u64 align = i.align() != 0 ? i.align() : layout_.alignment(t);
            finish(i, load_limbs(t, i.operand(0), align, i.flags()));
            return;
        }
        case lil::opcode::store: {
            const lil::type* v = i.operand(0)->ty();
            u64 align = i.align() != 0 ? i.align() : layout_.alignment(v);
            store_limbs(limbs_of(i.operand(0)), v, i.operand(1), align, i.flags());
            dead_.push_back(&i);
            ++rewritten_;
            return;
        }
        case lil::opcode::ptradd:
            replace(i, b_.ptradd(i.operand(0), limbs_of(i.operand(1))[0], i.flags()));
            return;
        case lil::opcode::extractelement:
            replace(i, b_.extract_element(i.operand(0), limbs_of(i.operand(1))[0]));
            return;
        case lil::opcode::insertelement:
            if (!is_wide(i.operand(1)->ty())) {
                replace(i,
                        b_.insert_element(i.operand(0), i.operand(1), limbs_of(i.operand(2))[0]));
            }
            return;
        default:
            break;
        }
        if (lil::category(i.op()) == lil::opcode_category::cast) {
            cast(i);
        }
    }

    limb_list with_canonical(limb_list l, const lil::type* t) {
        canonical(l, t);
        return l;
    }

    void visit_call(lil::instruction& i) {
        bool any = is_wide(i.ty());
        for (usize n = 0; n < i.call_arg_count(); ++n) {
            any = any || is_wide(i.call_arg(n)->ty());
        }
        if (!any) {
            return;
        }
        std::vector<lil::value*> args;
        for (usize n = 0; n < i.call_arg_count(); ++n) {
            lil::value* a = i.call_arg(n);
            args.push_back(is_wide(a->ty()) ? to_carrier(limbs_of(a), a->ty()) : a);
        }
        lil::instruction* call =
            b_.call(carried_signature(i.aux_type()), i.callee(), args, i.flags());
        if (is_wide(i.ty())) {
            finish(i, from_carrier(call, i.ty()));
        } else {
            replace(i, call);
        }
    }

    /// Rebuilds a branch whose edges carry wide integers, passing their limbs instead, after
    /// the other arguments; a switch on a wide integer becomes one on the index of the case.
    void visit_edges(lil::instruction& i) {
        bool wide_switch = i.op() == lil::opcode::switch_ && is_wide(i.operand(0)->ty());
        bool any = wide_switch;
        for (usize t = 0; t < i.target_count(); ++t) {
            for (const lil::use& u : i.target_args(t)) {
                any = any || is_wide(u.get()->ty());
            }
        }
        if (!any) {
            return;
        }
        std::vector<std::vector<lil::value*>> args(i.target_count());
        for (usize t = 0; t < i.target_count(); ++t) {
            limb_list extra;
            for (const lil::use& u : i.target_args(t)) {
                if (is_wide(u.get()->ty())) {
                    limb_list l = limbs_of(u.get());
                    extra.insert(extra.end(), l.begin(), l.end());
                } else {
                    args[t].push_back(u.get());
                }
            }
            args[t].insert(args[t].end(), extra.begin(), extra.end());
        }
        auto to = [&](usize t) { return lil::jump_to{i.target(t), args[t]}; };
        switch (i.op()) {
        case lil::opcode::jmp:
            b_.jmp(to(0));
            break;
        case lil::opcode::br:
            b_.br(i.operand(0), to(0), to(1));
            break;
        default: {
            std::vector<lil::switch_case> cases;
            if (wide_switch) {
                limb_list v = limbs_of(i.operand(0));
                lil::value* index = c64(i.case_count());
                for (usize c = i.case_count(); c-- > 0;) {
                    lil::value* hit =
                        equal(v, limbs_of(const_cast<lil::constant_int*>(i.case_value(c))));
                    index = b_.select(hit, c64(c), index);
                }
                for (usize c = 0; c < i.case_count(); ++c) {
                    cases.push_back({apint(64, c), to(c + 1)});
                }
                b_.switch_(index, to(0), cases);
            } else {
                for (usize c = 0; c < i.case_count(); ++c) {
                    cases.push_back({i.case_value(c)->get(), to(c + 1)});
                }
                b_.switch_(i.operand(0), to(0), cases);
            }
            break;
        }
        }
        dead_.push_back(&i);
        ++rewritten_;
    }

    lil::module& m_;
    lil::type_table& types_;
    lil::builder b_;
    const lil::data_layout& layout_;
    usize rewritten_ = 0;
    std::unordered_map<const lil::value*, limb_list> limbs_;
    lil::function* function_ = nullptr;
    std::vector<lil::instruction*> dead_;
};

} // namespace

std::expected<usize, std::string> lower_wide_integers(lil::module& m) {
    return widener(m).run();
}

} // namespace alpine::codegen
