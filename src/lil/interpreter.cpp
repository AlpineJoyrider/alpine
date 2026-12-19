#include "alpine/lil/interpreter.hpp"

#include "alpine/context.hpp"
#include "alpine/lil/parser.hpp"

#include <algorithm>
#include <array>

#if defined(_MSC_VER) && defined(_M_X64)
#include <immintrin.h>
#include <intrin.h>
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>
#endif
#include <bit>
#include <cmath>

namespace alpine::lil {

struct interpreter::allocation {
    u64 base = 0;
    std::vector<u8> bytes;
    std::vector<u8>
        poison; ///< One flag per byte: 1 when the byte holds poison or is uninitialized.
    bool read_only = false;
    bool stack = false;
    bool live = true;
    const function* fn = nullptr; ///< Set when this is a function's address.
};

/// The f128 runtime (the float runtime's LIL), parsed and run in a nested interpreter.
struct interpreter::f128_runtime {
    context ctx;
    source_manager sources;
    std::unique_ptr<module> m;
    std::unique_ptr<interpreter> run;
};

struct interpreter::frame {
    const function* fn = nullptr;
    std::unordered_map<const value*, rt_value> values;
    std::vector<u64> stack_allocations;
    std::vector<rt_value> varargs;         ///< A variadic function's extra arguments.
    std::vector<const type*> vararg_types; ///< Their types, from the call site.
};

namespace {

std::unexpected<std::string> fail(std::string message) {
    return std::unexpected(std::move(message));
}

/// The host's cpuid result (eax, ebx, ecx, edx), so that interpreted code sees the features
/// of the machine native code would run on; zeros on other hosts.
std::array<u32, 4> host_cpuid(u32 leaf, u32 subleaf) {
    std::array<u32, 4> r{};
#if defined(_MSC_VER) && defined(_M_X64)
    int regs[4];
    __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(subleaf));
    for (usize n = 0; n < 4; ++n) {
        r[n] = static_cast<u32>(regs[n]);
    }
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    __cpuid_count(leaf, subleaf, r[0], r[1], r[2], r[3]);
#else
    (void)leaf;
    (void)subleaf;
#endif
    return r;
}

u64 host_xgetbv(u32 index) {
#if defined(_MSC_VER) && defined(_M_X64)
    return _xgetbv(index);
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    u32 low = 0;
    u32 high = 0;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(index));
    return (u64{high} << 32) | low;
#else
    (void)index;
    return 0;
#endif
}

/// An AArch64 ID register (0 ID_AA64ISAR0_EL1, 1 ID_AA64ISAR1_EL1, 2 ID_AA64PFR0_EL1) of the
/// host on AArch64 Linux. Elsewhere 0: a CPU with floating point and Advanced SIMD (fields
/// of 0) and nothing optional, the baseline every AArch64 Linux system has.
u64 host_aarch64_id_reg(u64 which) {
    u64 value = 0;
#if defined(__aarch64__) && defined(__linux__) && (defined(__GNUC__) || defined(__clang__))
    if (which == 0) {
        __asm__ volatile("mrs %0, ID_AA64ISAR0_EL1" : "=r"(value));
    } else if (which == 1) {
        __asm__ volatile("mrs %0, ID_AA64ISAR1_EL1" : "=r"(value));
    } else {
        __asm__ volatile("mrs %0, ID_AA64PFR0_EL1" : "=r"(value));
    }
#else
    (void)which;
#endif
    return value;
}

u64 align_up(u64 value, u64 align) {
    return (value + align - 1) / align * align;
}

bool is_f32(const type* t) {
    return t->is_float() && t->float_kind() == float_format::f32;
}
/// The formats the interpreter computes with: f16, bf16, f32 and f64 decode exactly to a
/// double. A sum, difference, product or quotient of two of them, rounded to double and then
/// to the format, is rounded correctly, since double has more than twice their precision plus
/// two bits.
bool is_supported_float(const type* t) {
    return t->is_float() && t->float_kind() != float_format::f128;
}

bool is_f128(const type* t) {
    return t->is_float() && t->float_kind() == float_format::f128;
}

bool is_f128_nan(const apint& bits) {
    apint magnitude = bits.shl(1).lshr(1);
    return apint(128, 0x7fff).shl(112).ult(magnitude);
}

/// The f128 nearest to an integer of any width (round to nearest, ties to even), as bits;
/// the runtime's from_int only takes 128 bits.
apint integer_to_f128(const apint& v, bool is_signed) {
    bool negative = is_signed && v.is_negative();
    apint m = negative ? v.neg().zext(v.width() + 1) : v.zext(v.width() + 1);
    apint sign = apint(128, negative ? 1 : 0).shl(127);
    if (m.is_zero()) {
        return sign;
    }
    u32 l = m.active_bits() - 1;
    apint q = m;
    if (l > 112) {
        u32 shift = l - 112;
        q = m.lshr(shift);
        apint rest = m.bit_and(apint::one(m.width()).shl(shift).sub(apint::one(m.width())));
        apint half = apint::one(m.width()).shl(shift - 1);
        if (rest.ugt(half) || (rest.eq(half) && q.bit(0))) {
            q = q.add(apint::one(m.width()));
            if (q.active_bits() > 113) {
                q = q.lshr(1);
                ++l;
            }
        }
    } else {
        q = m.shl(112 - l);
    }
    u64 biased = u64{l} + 16383;
    if (biased >= 0x7fff) {
        return sign.bit_or(apint(128, 0x7fff).shl(112));
    }
    apint fraction = q.zext_or_trunc(128).bit_and(apint::one(128).shl(112).sub(apint::one(128)));
    return sign.bit_or(apint(128, biased).shl(112)).bit_or(fraction);
}

/// An f128 truncated toward zero to an integer of to_bits bits, or nothing when out of range.
std::optional<apint> f128_to_integer(const apint& x, u32 to_bits, bool is_signed) {
    bool negative = x.lshr(127).low_u64() != 0;
    i64 field = static_cast<i64>(x.lshr(112).low_u64() & 0x7fff);
    if (field == 0x7fff) {
        return std::nullopt;
    }
    if (field == 0) {
        return apint::zero(to_bits); // zero or subnormal: below 1
    }
    i64 e = field - 16383;
    if (e < 0) {
        return apint::zero(to_bits);
    }
    if (e > static_cast<i64>(to_bits)) {
        return std::nullopt;
    }
    u32 w = to_bits + 128;
    apint m = x.bit_and(apint::one(128).shl(112).sub(apint::one(128)))
                  .bit_or(apint::one(128).shl(112))
                  .zext(w);
    apint magnitude =
        e >= 112 ? m.shl(static_cast<u32>(e - 112)) : m.lshr(static_cast<u32>(112 - e));
    apint limit = apint::one(w).shl(is_signed ? to_bits - 1 : to_bits);
    if (negative && !is_signed && !magnitude.is_zero()) {
        return std::nullopt;
    }
    if (magnitude.ugt(limit) || (magnitude.eq(limit) && !(is_signed && negative))) {
        return std::nullopt;
    }
    apint r = magnitude.trunc(to_bits);
    return negative ? r.neg() : r;
}

/// The fraction and exponent bits of a format, as the f128 runtime takes them.
std::pair<i64, i64> format_fields(const type* t) {
    switch (t->float_kind()) {
    case float_format::f16:
        return {10, 5};
    case float_format::bf16:
        return {7, 8};
    case float_format::f32:
        return {23, 8};
    case float_format::f64:
        return {52, 11};
    case float_format::f128:
        return {112, 15};
    }
    return {0, 0};
}

/// Whether a predicate holds for an order from alpine_rt_f128_cmp: 0 equal, 1 less, 2 greater,
/// 3 unordered.
bool predicate_holds(float_predicate p, u64 order) {
    bool eq = order == 0;
    bool lt = order == 1;
    bool gt = order == 2;
    bool un = order == 3;
    switch (p) {
    case float_predicate::oeq:
        return eq;
    case float_predicate::olt:
        return lt;
    case float_predicate::ogt:
        return gt;
    case float_predicate::ole:
        return eq || lt;
    case float_predicate::oge:
        return eq || gt;
    case float_predicate::one:
        return lt || gt;
    case float_predicate::ord:
        return !un;
    case float_predicate::ueq:
        return un || eq;
    case float_predicate::ult:
        return un || lt;
    case float_predicate::ugt:
        return un || gt;
    case float_predicate::ule:
        return !gt;
    case float_predicate::uge:
        return !lt;
    case float_predicate::une:
        return !eq;
    case float_predicate::uno:
        return un;
    }
    return false;
}

double to_double(const type* t, const apint& bits) {
    return decode_float(t->float_kind(), bits);
}

apint from_double(const type* t, double v) {
    if (is_f32(t)) {
        return {32, std::bit_cast<u32>(static_cast<float>(v))};
    }
    return encode_float(t->float_kind(), v);
}

/// Converts an unsigned integer of any width to a double from which the nearest value of a
/// format narrower than double rounds correctly: exact up to 52 bits, and otherwise the top 52
/// bits and a sticky bit for the rest, so the second rounding cannot go the wrong way.
double unsigned_to_narrow_float(const apint& v) {
    u32 bits = v.active_bits();
    if (bits <= 52) {
        return static_cast<double>(v.low_u64());
    }
    u32 shift = bits - 52;
    u64 top = v.lshr(shift).low_u64();
    if (v.count_trailing_zeros() < shift) {
        top |= 1;
    }
    return std::ldexp(static_cast<double>(top), static_cast<int>(shift));
}

/// Converts an unsigned integer of any width to the nearest double or float.
double unsigned_to_float(const apint& v, bool to_f32) {
    u32 bits = v.active_bits();
    if (bits <= 64) {
        return to_f32 ? static_cast<double>(static_cast<float>(v.low_u64()))
                      : static_cast<double>(v.low_u64());
    }
    // Keep the top 64 bits and fold the rest into a sticky bit, which rounds correctly.
    u32 shift = bits - 64;
    u64 top = v.lshr(shift).low_u64();
    if (v.count_trailing_zeros() < shift) {
        top |= 1;
    }
    double base = to_f32 ? static_cast<double>(static_cast<float>(top)) : static_cast<double>(top);
    return std::ldexp(base, static_cast<int>(shift));
}

/// Converts a finite double, truncated toward zero, to an integer of the given width.
/// Returns nothing if it does not fit.
std::optional<apint> float_to_int(double d, u32 width, bool is_signed) {
    if (!std::isfinite(d)) {
        return std::nullopt;
    }
    double t = std::trunc(d);
    if (is_signed) {
        double limit = std::ldexp(1.0, static_cast<int>(width) - 1);
        if (t < -limit || t >= limit) {
            return std::nullopt;
        }
    } else {
        double limit = std::ldexp(1.0, static_cast<int>(width));
        if (t < 0 || t >= limit) {
            return std::nullopt;
        }
    }
    bool negative = t < 0;
    double magnitude = std::fabs(t);
    apint result(width + 1, 0);
    if (magnitude < 18446744073709551616.0) {
        result = apint(width + 1, static_cast<u64>(magnitude));
    } else {
        int exponent = 0;
        double fraction = std::frexp(magnitude, &exponent); // magnitude = fraction * 2^exponent
        auto mantissa = static_cast<u64>(std::ldexp(fraction, 53));
        result = apint(width + 1, mantissa).shl(static_cast<u32>(exponent - 53));
    }
    if (negative) {
        result = result.neg();
    }
    return result.trunc(width);
}

bool compare_float(float_predicate p, double a, double b) {
    bool unordered = std::isnan(a) || std::isnan(b);
    switch (p) {
    case float_predicate::oeq:
        return !unordered && a == b;
    case float_predicate::one:
        return !unordered && a != b;
    case float_predicate::olt:
        return !unordered && a < b;
    case float_predicate::ole:
        return !unordered && a <= b;
    case float_predicate::ogt:
        return !unordered && a > b;
    case float_predicate::oge:
        return !unordered && a >= b;
    case float_predicate::ord:
        return !unordered;
    case float_predicate::ueq:
        return unordered || a == b;
    case float_predicate::une:
        return unordered || a != b;
    case float_predicate::ult:
        return unordered || a < b;
    case float_predicate::ule:
        return unordered || a <= b;
    case float_predicate::ugt:
        return unordered || a > b;
    case float_predicate::uge:
        return unordered || a >= b;
    case float_predicate::uno:
        return unordered;
    }
    return false;
}

bool compare_int(int_predicate p, const apint& a, const apint& b) {
    switch (p) {
    case int_predicate::eq:
        return a.eq(b);
    case int_predicate::ne:
        return !a.eq(b);
    case int_predicate::ult:
        return a.ult(b);
    case int_predicate::ule:
        return a.ule(b);
    case int_predicate::ugt:
        return a.ugt(b);
    case int_predicate::uge:
        return a.uge(b);
    case int_predicate::slt:
        return a.slt(b);
    case int_predicate::sle:
        return a.sle(b);
    case int_predicate::sgt:
        return a.sgt(b);
    case int_predicate::sge:
        return a.sge(b);
    }
    return false;
}

/// Width in bits of a runtime value of type t.
u32 value_bits(const type* t, u32 pointer_bits) {
    if (t->is_pointer()) {
        return pointer_bits;
    }
    if (t->is_void()) {
        return 1;
    }
    return t->scalar_bits();
}

/// A poison value of a scalar or vector type: a vector is poison in every lane.
rt_value poison_of(const type* t, u32 pointer_bits) {
    if (!t->is_vector()) {
        return rt_value::poisoned(value_bits(t, pointer_bits));
    }
    rt_value r = rt_value::of(apint::zero(1));
    r.lanes.assign(t->count(), rt_value::poisoned(value_bits(t->element(), pointer_bits)));
    return r;
}

/// The lane an index selects, or nothing when the index is poison or not below count.
std::optional<usize> index_in_range(const rt_value& index, usize count) {
    if (index.poison || index.bits.active_bits() > 63 || index.bits.low_u64() >= count) {
        return std::nullopt;
    }
    return static_cast<usize>(index.bits.low_u64());
}

} // namespace

interpreter::interpreter(const module& m, interpreter_options options)
    : module_(m), options_(options) {
    const data_layout& layout = m.layout();
    for (const function* f : m.functions()) {
        u64 address = allocate(1, 16, true, false);
        memory_.at(address)->fn = f;
        addresses_.emplace(f, address);
        functions_by_address_.emplace(address, f);
    }
    for (const global_variable* g : m.globals()) {
        u64 size = std::max<u64>(layout.alloc_size(g->value_type()), 1);
        u64 align = std::max(g->align(), layout.alignment(g->value_type()));
        u64 address = allocate(size, align, false, false);
        addresses_.emplace(g, address);
    }
    // Initializers may refer to any global's address, so they run after every global exists.
    for (const global_variable* g : m.globals()) {
        allocation& a = *memory_.at(addresses_.at(g));
        const initializer& init = g->init();
        switch (init.which) {
        case initializer::kind::none:
            break; // Declarations stay poisoned: reading them is an error the caller can see.
        case initializer::kind::zero:
            std::fill(a.poison.begin(), a.poison.end(), 0);
            break;
        case initializer::kind::bytes:
            for (usize i = 0; i < init.bytes.size() && i < a.bytes.size(); ++i) {
                a.bytes[i] = static_cast<u8>(init.bytes[i]);
                a.poison[i] = 0;
            }
            for (const pointer_fixup& p : init.pointers) {
                u64 target = addresses_.at(p.target) + static_cast<u64>(p.addend);
                write_bytes(a, p.offset, apint(layout.pointer_bits(), target),
                            layout.pointer_bytes(), false);
            }
            break;
        case initializer::kind::constant: {
            frame empty;
            auto v = evaluate(empty, init.constant);
            if (v) {
                write_bytes(a, 0, v->bits, layout.store_size(g->value_type()), v->poison);
            }
            break;
        }
        }
        a.read_only = g->is_const();
    }
}

interpreter::~interpreter() = default;

} // namespace alpine::lil

namespace alpine::codegen {
extern const std::string_view float_runtime_text;
} // namespace alpine::codegen

namespace alpine::lil {

std::expected<apint, std::string> interpreter::call_f128(std::string_view name,
                                                         std::vector<rt_value> args) {
    if (f128_ == nullptr) {
        auto rt = std::make_unique<f128_runtime>();
        diagnostic_engine diags(&rt->sources);
        u32 file =
            rt->sources.add_buffer("alpine-rt-float.lil", std::string(codegen::float_runtime_text));
        rt->m = parse(rt->ctx, rt->sources, file, diags);
        if (rt->m == nullptr) {
            return fail("the float runtime does not parse:\n" + diags.render());
        }
        rt->run = std::make_unique<interpreter>(*rt->m);
        f128_ = std::move(rt);
    }
    const function* f = f128_->m->find_function("alpine_rt_f128_" + std::string(name));
    if (f == nullptr) {
        return fail("the float runtime has no alpine_rt_f128_" + std::string(name));
    }
    auto r = f128_->run->call(*f, args);
    if (!r) {
        return std::unexpected(r.error());
    }
    return r->bits;
}

std::expected<rt_value, std::string> interpreter::compute_f128(const instruction& i, const type* t,
                                                               const type* from,
                                                               const std::vector<rt_value>& ops) {
    auto wide = [](const apint& v) { return rt_value::of(v.zext_or_trunc(128)); };
    auto i64_value = [](i64 v) { return rt_value::of(apint(64, static_cast<u64>(v))); };
    auto flagged = [&](const apint& r) {
        bool nan = is_f128_nan(r);
        for (const rt_value& v : ops) {
            nan = nan || is_f128_nan(v.bits);
        }
        if (i.has_flag(flag::nnan) && nan) {
            return rt_value::poisoned(128);
        }
        return rt_value::of(r);
    };
    switch (i.op()) {
    case opcode::fadd:
    case opcode::fsub:
    case opcode::fmul:
    case opcode::fdiv:
    case opcode::frem: {
        std::string_view name = i.op() == opcode::fadd   ? "add"
                                : i.op() == opcode::fsub ? "sub"
                                : i.op() == opcode::fmul ? "mul"
                                : i.op() == opcode::fdiv ? "div"
                                                         : "rem";
        auto r = call_f128(name, {ops[0], ops[1]});
        if (!r) {
            return std::unexpected(r.error());
        }
        return flagged(*r);
    }
    case opcode::fneg:
        return rt_value::of(ops[0].bits.bit_xor(apint(128, 1).shl(127)));
    case opcode::fcmp: {
        auto r = call_f128("cmp", {ops[0], ops[1]});
        if (!r) {
            return std::unexpected(r.error());
        }
        return rt_value::of(apint(1, predicate_holds(i.float_pred(), r->low_u64()) ? 1 : 0));
    }
    case opcode::fpext: {
        auto [fraction, exponent] = format_fields(from);
        auto r = call_f128("extend", {wide(ops[0].bits), i64_value(fraction), i64_value(exponent)});
        if (!r) {
            return std::unexpected(r.error());
        }
        return rt_value::of(*r);
    }
    case opcode::fptrunc: {
        auto [fraction, exponent] = format_fields(t);
        auto r = call_f128("truncate", {ops[0], i64_value(fraction), i64_value(exponent)});
        if (!r) {
            return std::unexpected(r.error());
        }
        return rt_value::of(r->trunc(t->scalar_bits()));
    }
    case opcode::sitofp:
    case opcode::uitofp: {
        bool is_signed = i.op() == opcode::sitofp;
        if (from->integer_width() > 128) {
            return rt_value::of(integer_to_f128(ops[0].bits, is_signed));
        }
        const apint& v = ops[0].bits;
        apint x = v.width() == 128 ? v : is_signed ? v.sext(128) : v.zext(128);
        auto r = call_f128("from_int", {rt_value::of(x), rt_value::of(apint(1, is_signed))});
        if (!r) {
            return std::unexpected(r.error());
        }
        return rt_value::of(*r);
    }
    case opcode::fptosi:
    case opcode::fptoui: {
        u32 to_bits = t->integer_width();
        bool is_signed = i.op() == opcode::fptosi;
        if (to_bits > 128) {
            auto r = f128_to_integer(ops[0].bits, to_bits, is_signed);
            return r ? rt_value::of(*r) : rt_value::poisoned(to_bits);
        }
        // Out of range or NaN is poison, as for every other format; the runtime saturates.
        const apint& x = ops[0].bits;
        if (is_f128_nan(x)) {
            return rt_value::poisoned(to_bits);
        }
        bool negative = x.lshr(127).low_u64() != 0;
        i64 e = static_cast<i64>(x.lshr(112).low_u64() & 0x7fff) - 16383;
        auto low = call_f128("to_int", {ops[0], rt_value::of(apint(1, is_signed))});
        if (!low) {
            return std::unexpected(low.error());
        }
        apint r = low->trunc(to_bits);
        i64 n = to_bits;
        bool in_range = e < 0;
        if (!in_range && !is_signed) {
            in_range = !negative && e < n;
        } else if (!in_range) {
            in_range = e < n - 1;
            if (e == n - 1 && negative) {
                // Only -2^(n-1) itself: no integer bits below the leading one.
                u32 integer_fraction_bits = static_cast<u32>(std::min<i64>(e, 112));
                apint fraction = x.shl(16).lshr(16);
                in_range = fraction.lshr(112 - integer_fraction_bits).is_zero();
            }
        }
        if (!in_range) {
            return rt_value::poisoned(to_bits);
        }
        return rt_value::of(r);
    }
    default:
        break;
    }
    return fail("the interpreter does not support " + std::string(opcode_name(i.op())) + " on " +
                from->to_string() + " yet");
}

void interpreter::register_external(std::string_view name, external_function fn) {
    externals_[std::string(name)] = std::move(fn);
}

u64 interpreter::address_of(const global_value& g) const {
    return addresses_.at(&g);
}

u64 interpreter::allocate(u64 size, u64 align, bool read_only, bool stack) {
    align = std::max<u64>(align, 16);
    u64 base = align_up(next_address_, align);
    // Leave a gap so a one-past-the-end pointer never lands inside the next allocation.
    next_address_ = base + std::max<u64>(size, 1) + 16;
    auto a = std::make_unique<allocation>();
    a->base = base;
    a->bytes.assign(size, 0);
    a->poison.assign(size, 1);
    a->read_only = read_only;
    a->stack = stack;
    memory_used_ += size;
    memory_.emplace(base, std::move(a));
    return base;
}

std::expected<interpreter::allocation*, std::string> interpreter::find(u64 address, u64 size,
                                                                       bool for_write) {
    auto it = memory_.upper_bound(address);
    if (it == memory_.begin()) {
        return fail("access to unallocated address " + std::to_string(address));
    }
    --it;
    allocation& a = *it->second;
    if (a.fn != nullptr) {
        return fail("access to the memory of function '@" + std::string(a.fn->name()) + "'");
    }
    if (address + size > a.base + a.bytes.size() || address + size < address) {
        return fail("out-of-bounds access of " + std::to_string(size) + " bytes at offset " +
                    std::to_string(address - a.base) + " of a " + std::to_string(a.bytes.size()) +
                    "-byte allocation");
    }
    if (!a.live) {
        return fail("use of stack memory after its function returned");
    }
    if (for_write && a.read_only) {
        return fail("write to constant memory");
    }
    return &a;
}

std::expected<std::vector<u8>, std::string> interpreter::read_memory(u64 address, u64 size) const {
    auto it = memory_.upper_bound(address);
    if (it == memory_.begin()) {
        return fail("unallocated address");
    }
    --it;
    const allocation& a = *it->second;
    if (address + size > a.base + a.bytes.size() || !a.live || a.fn != nullptr) {
        return fail("address range is not inside one live allocation");
    }
    auto begin = a.bytes.begin() + static_cast<std::ptrdiff_t>(address - a.base);
    return std::vector<u8>(begin, begin + static_cast<std::ptrdiff_t>(size));
}

void interpreter::write_bytes(allocation& a, u64 offset, const apint& bits, u64 size, bool poison) {
    for (u64 i = 0; i < size; ++i) {
        u32 shift = static_cast<u32>(i * 8);
        u8 byte = shift < bits.width() ? static_cast<u8>(bits.lshr(shift).low_u64()) : 0;
        a.bytes[offset + i] = byte;
        a.poison[offset + i] = poison ? 1 : 0;
    }
}

std::expected<rt_value, std::string> interpreter::load(const type* t, u64 address, u64 align) {
    const data_layout& layout = module_.layout();
    if (t->is_aggregate()) {
        u64 size = layout.alloc_size(t);
        u64 required = align != 0 ? align : layout.alignment(t);
        if (address % required != 0) {
            return fail("misaligned load of " + t->to_string() + " at an address not aligned to " +
                        std::to_string(required));
        }
        if (size * 8 > apint::max_width) {
            return fail("the interpreter does not support aggregate values of " +
                        std::to_string(size) + " bytes");
        }
        auto a = find(address, size, false);
        if (!a) {
            return std::unexpected(a.error());
        }
        u64 offset = address - (*a)->base;
        std::vector<u64> words((size + 7) / 8, 0);
        rt_value v;
        v.byte_poison.resize(size);
        for (u64 i = 0; i < size; ++i) {
            words[i / 8] |= u64{(*a)->bytes[offset + i]} << (8 * (i % 8));
            v.byte_poison[i] = (*a)->poison[offset + i];
        }
        v.bits = size == 0 ? apint::zero(1) : apint::from_words(static_cast<u32>(size * 8), words);
        return v;
    }
    if (t->is_vector()) {
        // The whole vector must be aligned; its lanes follow each other in memory.
        u64 required = align != 0 ? align : layout.alignment(t);
        if (address % required != 0) {
            return fail("misaligned load of " + t->to_string() + " at an address not aligned to " +
                        std::to_string(required));
        }
        if (t->element()->is_bool()) {
            // One bit a lane, from the low bit of the first byte; a poison byte makes its
            // lanes poison.
            const type* byte = module_.types().i8();
            rt_value v = rt_value::of(apint::zero(1));
            for (u64 n = 0; n < t->count(); ++n) {
                auto b = load(byte, address + n / 8, 1);
                if (!b) {
                    return b;
                }
                bool bit = ((b->bits.low_u64() >> (n % 8)) & 1) != 0;
                v.lanes.push_back(b->poison ? rt_value::poisoned(1)
                                            : rt_value::of(apint(1, bit ? 1 : 0)));
            }
            return v;
        }
        u64 stride = layout.store_size(t->element());
        rt_value v = rt_value::of(apint::zero(1));
        for (u64 n = 0; n < t->count(); ++n) {
            auto lane = load(t->element(), address + n * stride, 1);
            if (!lane) {
                return lane;
            }
            v.lanes.push_back(std::move(*lane));
        }
        return v;
    }
    u64 size = layout.store_size(t);
    u64 required = align != 0 ? align : layout.alignment(t);
    if (address % required != 0) {
        return fail("misaligned load of " + t->to_string() + " at an address not aligned to " +
                    std::to_string(required));
    }
    auto a = find(address, size, false);
    if (!a) {
        return std::unexpected(a.error());
    }
    u64 offset = address - (*a)->base;
    u32 width = value_bits(t, layout.pointer_bits());
    apint bits(static_cast<u32>(size * 8), 0);
    bool poison = false;
    for (u64 i = 0; i < size; ++i) {
        bits =
            bits.bit_or(apint(bits.width(), (*a)->bytes[offset + i]).shl(static_cast<u32>(i * 8)));
        poison = poison || (*a)->poison[offset + i] != 0;
    }
    return rt_value{bits.trunc(width), poison, {}, {}};
}

std::expected<void, std::string> interpreter::store(const type* t, const rt_value& v, u64 address,
                                                    u64 align) {
    const data_layout& layout = module_.layout();
    if (t->is_aggregate()) {
        u64 size = layout.alloc_size(t);
        u64 required = align != 0 ? align : layout.alignment(t);
        if (address % required != 0) {
            return fail("misaligned store of " + t->to_string() + " at an address not aligned to " +
                        std::to_string(required));
        }
        auto a = find(address, size, true);
        if (!a) {
            return std::unexpected(a.error());
        }
        u64 offset = address - (*a)->base;
        for (u64 i = 0; i < size; ++i) {
            u32 shift = static_cast<u32>(i * 8);
            (*a)->bytes[offset + i] =
                shift < v.bits.width() ? static_cast<u8>(v.bits.lshr(shift).low_u64()) : 0;
            (*a)->poison[offset + i] = v.poison || (i < v.byte_poison.size() && v.byte_poison[i]);
        }
        return {};
    }
    if (t->is_vector()) {
        u64 required = align != 0 ? align : layout.alignment(t);
        if (address % required != 0) {
            return fail("misaligned store of " + t->to_string() + " at an address not aligned to " +
                        std::to_string(required));
        }
        if (t->element()->is_bool()) {
            // One bit a lane; a poison lane makes its byte poison, and the bits past the last
            // lane are zero.
            if (auto a = find(address, layout.store_size(t), true); !a) {
                return std::unexpected(a.error());
            }
            const type* byte = module_.types().i8();
            for (u64 first = 0; first < t->count(); first += 8) {
                u64 bits = 0;
                bool poison = false;
                for (u64 n = first; n < std::min<u64>(first + 8, t->count()); ++n) {
                    poison = poison || v.lanes[n].poison;
                    bits |= (v.lanes[n].bits.is_zero() ? u64{0} : u64{1}) << (n - first);
                }
                rt_value b = poison ? rt_value::poisoned(8) : rt_value::of(apint(8, bits));
                if (auto r = store(byte, b, address + first / 8, 1); !r) {
                    return r;
                }
            }
            return {};
        }
        // Check the whole range first, so a failing store writes nothing.
        if (auto a = find(address, layout.store_size(t), true); !a) {
            return std::unexpected(a.error());
        }
        u64 stride = layout.store_size(t->element());
        for (u64 n = 0; n < t->count(); ++n) {
            if (auto r = store(t->element(), v.lanes[n], address + n * stride, 1); !r) {
                return r;
            }
        }
        return {};
    }
    u64 size = layout.store_size(t);
    u64 required = align != 0 ? align : layout.alignment(t);
    if (address % required != 0) {
        return fail("misaligned store of " + t->to_string() + " at an address not aligned to " +
                    std::to_string(required));
    }
    auto a = find(address, size, true);
    if (!a) {
        return std::unexpected(a.error());
    }
    write_bytes(**a, address - (*a)->base, v.bits, size, v.poison);
    return {};
}

std::expected<rt_value, std::string> interpreter::call(const function& f,
                                                       std::span<const rt_value> args) {
    if (args.size() != f.args().size()) {
        return fail("'@" + std::string(f.name()) + "' takes " + std::to_string(f.args().size()) +
                    " arguments, but " + std::to_string(args.size()) + " were given");
    }
    return run(f, args, 0);
}

std::expected<rt_value, std::string> interpreter::start_varargs(frame& fr, const rt_value& list) {
    if (list.poison) {
        return fail("va_start on a poison address");
    }
    if (!fr.fn->signature()->is_variadic()) {
        return fail("va_start outside a variadic function");
    }
    // Integers and pointers fill the integer slots of the register save area (six on x86-64,
    // eight on AArch64, 8 bytes each), floats its eight 16-byte float slots; the rest go to the
    // overflow (stack) area in order, 8 bytes each. On AArch64 the float slots come right after
    // the integer ones, as if the save area were one block.
    bool aarch64 = module_.target().arch == arch::aarch64;
    u64 gp_limit = aarch64 ? 64 : 48;
    struct place {
        bool overflow;
        u64 offset;
    };
    std::vector<place> places;
    u64 gp = 0;
    u64 fp = gp_limit;
    u64 overflow = 0;
    for (const type* t : fr.vararg_types) {
        bool is_float = t->is_float() && (t->scalar_bits() == 32 || t->scalar_bits() == 64);
        bool is_int = t->is_pointer() || (t->is_integer() && t->integer_width() <= 64);
        if (!is_float && !is_int) {
            return fail("va_start: variadic arguments of type " + t->to_string() +
                        " are not supported");
        }
        if (is_int && gp < gp_limit) {
            places.push_back({false, gp});
            gp += 8;
        } else if (is_float && fp < gp_limit + 128) {
            places.push_back({false, fp});
            fp += 16;
        } else {
            places.push_back({true, overflow});
            overflow += 8;
        }
    }
    u64 save = allocate(gp_limit + 128, 16, false, true);
    u64 rest = allocate(std::max<u64>(overflow, 8), 16, false, true);
    fr.stack_allocations.push_back(save);
    fr.stack_allocations.push_back(rest);
    for (usize n = 0; n < places.size(); ++n) {
        u64 address = (places[n].overflow ? rest : save) + places[n].offset;
        auto a = find(address, 8, true);
        if (!a) {
            return std::unexpected(a.error());
        }
        const rt_value& v = fr.varargs[n];
        write_bytes(**a, address - (*a)->base, v.bits, 8, v.poison);
    }
    u64 at = list.bits.low_u64();
    auto a = find(at, aarch64 ? 32 : 24, true);
    if (!a) {
        return std::unexpected(a.error());
    }
    u64 offset = at - (*a)->base;
    if (aarch64) {
        // { void* stack; void* gr_top; void* vr_top; i32 gr_offs; i32 vr_offs; }
        write_bytes(**a, offset, apint(64, rest), 8, false);
        write_bytes(**a, offset + 8, apint(64, save + 64), 8, false);
        write_bytes(**a, offset + 16, apint(64, save + 64 + 128), 8, false);
        write_bytes(**a, offset + 24, apint(32, static_cast<u64>(-64) & 0xffffffff), 4, false);
        write_bytes(**a, offset + 28, apint(32, static_cast<u64>(-128) & 0xffffffff), 4, false);
        return rt_value::of(apint::zero(1));
    }
    write_bytes(**a, offset, apint(32, 0), 4, false);      // the first integer slot
    write_bytes(**a, offset + 4, apint(32, 48), 4, false); // the first float slot
    write_bytes(**a, offset + 8, apint(64, rest), 8, false);
    write_bytes(**a, offset + 16, apint(64, save), 8, false);
    return rt_value::of(apint::zero(1));
}

std::expected<rt_value, std::string> interpreter::evaluate(frame& fr, const value* v) {
    u32 pointer_bits = module_.layout().pointer_bits();
    switch (v->kind()) {
    case value_kind::constant_int:
        return rt_value::of(static_cast<const constant_int*>(v)->get());
    case value_kind::constant_float:
        return rt_value::of(static_cast<const constant_float*>(v)->bits());
    case value_kind::constant_null:
        return rt_value::of(apint::zero(pointer_bits));
    case value_kind::constant_vector: {
        const auto* c = static_cast<const constant_vector*>(v);
        rt_value r = rt_value::of(apint::zero(1));
        for (const value* lane : c->elements()) {
            auto x = evaluate(fr, lane);
            if (!x) {
                return x;
            }
            r.lanes.push_back(std::move(*x));
        }
        return r;
    }
    case value_kind::constant_poison:
        if (v->ty()->is_vector()) {
            return poison_of(v->ty(), pointer_bits);
        }
        if (v->ty()->is_aggregate()) {
            rt_value r = rt_value::poisoned(1);
            r.byte_poison.assign(module_.layout().alloc_size(v->ty()), 1);
            return r;
        }
        return rt_value::poisoned(value_bits(v->ty(), pointer_bits));
    case value_kind::global_variable:
    case value_kind::function:
        return rt_value::of(
            apint(pointer_bits, addresses_.at(static_cast<const global_value*>(v))));
    case value_kind::argument:
    case value_kind::block_param:
    case value_kind::instruction: {
        auto it = fr.values.find(v);
        if (it == fr.values.end()) {
            return fail("use of '%" + std::string(v->name()) + "' before it has a value");
        }
        return it->second;
    }
    }
    return fail("unknown value");
}

std::expected<rt_value, std::string> interpreter::run(const function& f,
                                                      std::span<const rt_value> args, u32 depth,
                                                      const type* call_signature) {
    if (depth >= options_.max_call_depth) {
        return fail("call depth limit of " + std::to_string(options_.max_call_depth) + " reached");
    }
    if (f.is_declaration()) {
        auto it = externals_.find(std::string(f.name()));
        if (it == externals_.end()) {
            return fail("call to external function '@" + std::string(f.name()) +
                        "', which has no implementation registered");
        }
        return it->second(*this, args);
    }

    frame fr;
    fr.fn = &f;
    for (usize i = 0; i < args.size(); ++i) {
        if (i < f.args().size()) {
            fr.values[f.arg(i)] = args[i];
        } else {
            fr.varargs.push_back(args[i]);
            fr.vararg_types.push_back(call_signature->params()[i]);
        }
    }
    auto release = [&] {
        for (u64 address : fr.stack_allocations) {
            memory_.at(address)->live = false;
        }
    };

    const basic_block* block = f.entry();
    const instruction* i = block->instructions().front();
    while (true) {
        if (++steps_ > options_.max_steps) {
            release();
            return fail("step limit of " + std::to_string(options_.max_steps) + " reached");
        }
        if (!i->is_terminator()) {
            auto v = execute(fr, *i, depth);
            if (!v) {
                release();
                return std::unexpected(v.error());
            }
            if (!i->ty()->is_void()) {
                fr.values[i] = std::move(*v);
            }
            i = i->next_node();
            continue;
        }

        // Terminators: pick the successor, then pass block arguments as a parallel copy.
        usize chosen = 0;
        switch (i->op()) {
        case opcode::ret: {
            rt_value out = rt_value::of(apint::zero(1));
            if (i->operand_count() == 1) {
                auto v = evaluate(fr, i->operand(0));
                if (!v) {
                    release();
                    return v;
                }
                out = std::move(*v);
            }
            release();
            return out;
        }
        case opcode::jmp:
            chosen = 0;
            break;
        case opcode::br: {
            auto condition = evaluate(fr, i->operand(0));
            if (!condition) {
                release();
                return condition;
            }
            if (condition->poison) {
                release();
                return fail("branch on a poison condition");
            }
            chosen = condition->bits.is_zero() ? 1 : 0;
            break;
        }
        case opcode::switch_: {
            auto v = evaluate(fr, i->operand(0));
            if (!v) {
                release();
                return v;
            }
            if (v->poison) {
                release();
                return fail("switch on a poison value");
            }
            chosen = 0;
            for (usize c = 0; c < i->case_count(); ++c) {
                if (i->case_value(c)->get() == v->bits) {
                    chosen = c + 1;
                    break;
                }
            }
            break;
        }
        case opcode::unreachable:
            release();
            return fail("reached 'unreachable' in '@" + std::string(f.name()) + "'");
        case opcode::trap:
            release();
            return fail("trap in '@" + std::string(f.name()) + "'");
        default:
            ALPINE_UNREACHABLE("unknown terminator");
        }
        const basic_block* next = i->target(chosen);
        std::vector<rt_value> incoming;
        for (const use& arg : i->target_args(chosen)) {
            auto v = evaluate(fr, arg.get());
            if (!v) {
                release();
                return v;
            }
            incoming.push_back(std::move(*v));
        }
        for (usize p = 0; p < incoming.size(); ++p) {
            fr.values[next->param(p)] = std::move(incoming[p]);
        }
        block = next;
        i = block->instructions().front();
    }
}

std::expected<rt_value, std::string> interpreter::compute(const instruction& i, const type* t,
                                                          const type* from,
                                                          const std::vector<rt_value>& ops) {
    u32 pointer_bits = module_.layout().pointer_bits();
    auto any_poison = [&] {
        for (const rt_value& v : ops) {
            if (v.poison) {
                return true;
            }
        }
        return false;
    };
    switch (category(i.op())) {
    case opcode_category::int_binary: {
        const apint& a = ops[0].bits;
        const apint& b = ops[1].bits;
        u32 width = a.width();
        bool divides = i.op() == opcode::udiv || i.op() == opcode::sdiv || i.op() == opcode::urem ||
                       i.op() == opcode::srem;
        if (divides && !ops[1].poison && b.is_zero()) {
            return fail("division by zero");
        }
        if (divides && ops[1].poison) {
            return fail("division by a poison value");
        }
        if ((i.op() == opcode::sdiv || i.op() == opcode::srem) && !ops[0].poison &&
            a.is_signed_min() && b.is_all_ones()) {
            return fail("signed division overflow");
        }
        if (any_poison()) {
            return rt_value::poisoned(width);
        }
        bool nsw = i.has_flag(flag::nsw);
        bool nuw = i.has_flag(flag::nuw);
        bool exact = i.has_flag(flag::exact);
        switch (i.op()) {
        case opcode::add:
            if ((nsw && a.add_overflows_signed(b)) || (nuw && a.add_overflows_unsigned(b))) {
                return rt_value::poisoned(width);
            }
            return rt_value::of(a.add(b));
        case opcode::sub:
            if ((nsw && a.sub_overflows_signed(b)) || (nuw && a.sub_overflows_unsigned(b))) {
                return rt_value::poisoned(width);
            }
            return rt_value::of(a.sub(b));
        case opcode::mul:
            if ((nsw && a.mul_overflows_signed(b)) || (nuw && a.mul_overflows_unsigned(b))) {
                return rt_value::poisoned(width);
            }
            return rt_value::of(a.mul(b));
        case opcode::udiv:
            if (exact && !a.urem(b).is_zero()) {
                return rt_value::poisoned(width);
            }
            return rt_value::of(a.udiv(b));
        case opcode::sdiv:
            if (exact && !a.srem(b).is_zero()) {
                return rt_value::poisoned(width);
            }
            return rt_value::of(a.sdiv(b));
        case opcode::urem:
            return rt_value::of(a.urem(b));
        case opcode::srem:
            return rt_value::of(a.srem(b));
        case opcode::shl:
        case opcode::lshr:
        case opcode::ashr: {
            if (!b.ult(apint(width, width)) || (width > 32 && b.active_bits() > 32)) {
                return rt_value::poisoned(width); // shifting by the width or more is poison
            }
            auto amount = static_cast<u32>(b.low_u64());
            if (i.op() == opcode::shl) {
                if ((nsw && a.shl_overflows_signed(amount)) ||
                    (nuw && a.shl_overflows_unsigned(amount))) {
                    return rt_value::poisoned(width);
                }
                return rt_value::of(a.shl(amount));
            }
            if (exact && a.count_trailing_zeros() < amount) {
                return rt_value::poisoned(width);
            }
            return rt_value::of(i.op() == opcode::lshr ? a.lshr(amount) : a.ashr(amount));
        }
        case opcode::and_:
            return rt_value::of(a.bit_and(b));
        case opcode::or_:
            return rt_value::of(a.bit_or(b));
        case opcode::xor_:
            return rt_value::of(a.bit_xor(b));
        default:
            ALPINE_UNREACHABLE("not an integer binary opcode");
        }
    }
    case opcode_category::float_binary:
    case opcode_category::float_unary: {
        if (is_f128(t) && !any_poison()) {
            return compute_f128(i, t, from, ops);
        }
        if (!is_supported_float(t)) {
            return fail("the interpreter does not support " + t->to_string() + " arithmetic yet");
        }
        if (any_poison()) {
            return rt_value::poisoned(t->scalar_bits());
        }
        double a = to_double(t, ops[0].bits);
        double b = ops.size() > 1 ? to_double(t, ops[1].bits) : 0.0;
        double r = 0;
        bool f32 = is_f32(t);
        switch (i.op()) {
        case opcode::fadd:
            r = f32 ? static_cast<double>(static_cast<float>(a) + static_cast<float>(b)) : a + b;
            break;
        case opcode::fsub:
            r = f32 ? static_cast<double>(static_cast<float>(a) - static_cast<float>(b)) : a - b;
            break;
        case opcode::fmul:
            r = f32 ? static_cast<double>(static_cast<float>(a) * static_cast<float>(b)) : a * b;
            break;
        case opcode::fdiv:
            r = f32 ? static_cast<double>(static_cast<float>(a) / static_cast<float>(b)) : a / b;
            break;
        case opcode::frem:
            r = f32 ? static_cast<double>(std::fmod(static_cast<float>(a), static_cast<float>(b)))
                    : std::fmod(a, b);
            break;
        case opcode::fneg:
            if (t->scalar_bits() == 16) {
                // Only the sign changes, even for a NaN.
                return rt_value::of(ops[0].bits.bit_xor(apint(16, 0x8000)));
            }
            r = -a;
            break;
        default:
            ALPINE_UNREACHABLE("not a float opcode");
        }
        bool has_nan = std::isnan(a) || std::isnan(b) || std::isnan(r);
        bool has_inf = std::isinf(a) || std::isinf(b) || std::isinf(r);
        if ((i.has_flag(flag::nnan) && has_nan) || (i.has_flag(flag::ninf) && has_inf)) {
            return rt_value::poisoned(t->scalar_bits());
        }
        return rt_value::of(from_double(t, r));
    }
    case opcode_category::int_compare:
        if (any_poison()) {
            return rt_value::poisoned(1);
        }
        return rt_value::of(apint(1, compare_int(i.int_pred(), ops[0].bits, ops[1].bits) ? 1 : 0));
    case opcode_category::float_compare: {
        const type* operand = from;
        if (is_f128(operand) && !any_poison()) {
            return compute_f128(i, t, from, ops);
        }
        if (!is_supported_float(operand)) {
            return fail("the interpreter does not support comparing " + operand->to_string() +
                        " yet");
        }
        if (any_poison()) {
            return rt_value::poisoned(1);
        }
        bool r = compare_float(i.float_pred(), to_double(operand, ops[0].bits),
                               to_double(operand, ops[1].bits));
        return rt_value::of(apint(1, r ? 1 : 0));
    }
    case opcode_category::cast: {
        u32 to_bits = value_bits(t, pointer_bits);
        if (any_poison()) {
            return rt_value::poisoned(to_bits);
        }
        const apint& v = ops[0].bits;
        if (i.op() != opcode::bitcast && (is_f128(t) || is_f128(from))) {
            return compute_f128(i, t, from, ops);
        }
        switch (i.op()) {
        case opcode::trunc:
            return rt_value::of(v.trunc(to_bits));
        case opcode::zext:
            return rt_value::of(v.zext(to_bits));
        case opcode::sext:
            return rt_value::of(v.sext(to_bits));
        case opcode::ptrtoint:
        case opcode::inttoptr:
            return rt_value::of(v.zext_or_trunc(to_bits));
        case opcode::bitcast:
            return rt_value::of(v);
        case opcode::fptrunc:
        case opcode::fpext:
            if (!is_supported_float(from) || !is_supported_float(t)) {
                return fail("the interpreter does not support converting " + from->to_string() +
                            " to " + t->to_string() + " yet");
            }
            return rt_value::of(from_double(t, to_double(from, v)));
        case opcode::fptoui:
        case opcode::fptosi: {
            if (!is_supported_float(from)) {
                return fail("the interpreter does not support converting " + from->to_string() +
                            " yet");
            }
            auto r = float_to_int(to_double(from, v), to_bits, i.op() == opcode::fptosi);
            return r ? rt_value::of(*r) : rt_value::poisoned(to_bits);
        }
        case opcode::uitofp:
        case opcode::sitofp: {
            if (!is_supported_float(t)) {
                return fail("the interpreter does not support converting to " + t->to_string() +
                            " yet");
            }
            bool negative = i.op() == opcode::sitofp && v.is_negative();
            apint absolute = negative ? v.neg().zext(v.width() + 1) : v;
            bool narrow =
                t->float_kind() == float_format::f16 || t->float_kind() == float_format::bf16;
            double magnitude = narrow ? unsigned_to_narrow_float(absolute)
                                      : unsigned_to_float(absolute, is_f32(t));
            return rt_value::of(from_double(t, negative ? -magnitude : magnitude));
        }
        default:
            ALPINE_UNREACHABLE("not a cast");
        }
    }
    case opcode_category::select:
        if (ops[0].poison) {
            return rt_value::poisoned(value_bits(t, pointer_bits));
        }
        return ops[0].bits.is_zero() ? ops[2] : ops[1];
    case opcode_category::freeze:
        if (ops[0].poison) {
            return rt_value::of(apint::zero(ops[0].bits.width()));
        }
        return ops[0];
    default:
        ALPINE_UNREACHABLE("not an element-wise opcode");
    }
}

std::expected<rt_value, std::string> interpreter::compute_lanes(const instruction& i,
                                                                const std::vector<rt_value>& ops) {
    const type* t = i.ty();
    const type* from = i.operand(0)->ty();
    bool lanes = t->is_vector() || from->is_vector();
    if (!lanes) {
        return compute(i, t, from, ops);
    }
    u32 pointer_bits = module_.layout().pointer_bits();
    if (i.op() == opcode::bitcast) {
        // The same bits, lane 0 lowest, split into the result's lanes; poison anywhere makes
        // the whole result poison.
        const rt_value& v = ops[0];
        apint bits = v.bits;
        bool poison = v.poison;
        if (from->is_vector()) {
            u32 w = value_bits(from->element(), pointer_bits);
            bits = apint::zero(static_cast<u32>(w * from->count()));
            for (usize n = 0; n < from->count(); ++n) {
                poison = poison || v.lanes[n].poison;
                bits = bits.bit_or(v.lanes[n].bits.zext(bits.width()).shl(static_cast<u32>(w * n)));
            }
        }
        if (poison) {
            return poison_of(t, pointer_bits);
        }
        if (!t->is_vector()) {
            return rt_value::of(bits);
        }
        u32 w = value_bits(t->element(), pointer_bits);
        rt_value r = rt_value::of(apint::zero(1));
        for (usize n = 0; n < t->count(); ++n) {
            r.lanes.push_back(rt_value::of(bits.lshr(static_cast<u32>(w * n)).trunc(w)));
        }
        return r;
    }
    // A select with one i1 condition picks a whole vector.
    if (i.op() == opcode::select && !from->is_vector()) {
        if (ops[0].poison) {
            return poison_of(t, pointer_bits);
        }
        return ops[0].bits.is_zero() ? ops[2] : ops[1];
    }
    usize count = t->is_vector() ? t->count() : from->count();
    const type* lane_t = t->is_vector() ? t->element() : t;
    const type* lane_from = from->is_vector() ? from->element() : from;
    rt_value result;
    result.bits = apint::zero(1);
    for (usize n = 0; n < count; ++n) {
        std::vector<rt_value> lane_ops;
        for (const rt_value& v : ops) {
            lane_ops.push_back(v.lanes.empty() ? v : v.lanes[n]);
        }
        auto r = compute(i, lane_t, lane_from, lane_ops);
        if (!r) {
            return r;
        }
        result.lanes.push_back(std::move(*r));
    }
    return result;
}

std::expected<rt_value, std::string> interpreter::execute_vector(const instruction& i,
                                                                 const std::vector<rt_value>& ops) {
    u32 pointer_bits = module_.layout().pointer_bits();
    const type* vt = i.operand(0)->ty();
    usize count = vt->count();
    switch (i.op()) {
    case opcode::extractelement: {
        auto n = index_in_range(ops[1], count);
        if (!n) {
            return poison_of(i.ty(), pointer_bits);
        }
        return ops[0].lanes[*n];
    }
    case opcode::insertelement: {
        auto n = index_in_range(ops[2], count);
        if (!n) {
            return poison_of(i.ty(), pointer_bits);
        }
        rt_value r = ops[0];
        r.lanes[*n] = ops[1];
        return r;
    }
    case opcode::shufflevector: {
        const type* rt = i.ty();
        rt_value r;
        r.bits = apint::zero(1);
        const rt_value& mask = ops[2];
        for (usize n = 0; n < rt->count(); ++n) {
            const rt_value& m = mask.lanes[n];
            if (m.poison) {
                r.lanes.push_back(poison_of(rt->element(), pointer_bits));
                continue;
            }
            usize pick = static_cast<usize>(m.bits.low_u64());
            r.lanes.push_back(pick < count ? ops[0].lanes[pick] : ops[1].lanes[pick - count]);
        }
        return r;
    }
    default:
        ALPINE_UNREACHABLE("not a vector opcode");
    }
}

std::expected<rt_value, std::string> interpreter::execute(frame& fr, const instruction& i,
                                                          u32 depth) {
    const data_layout& layout = module_.layout();
    u32 pointer_bits = layout.pointer_bits();
    const type* t = i.ty();

    std::vector<rt_value> ops;
    if (i.op() != opcode::call) {
        for (usize n = 0; n < i.operand_count(); ++n) {
            auto v = evaluate(fr, i.operand(n));
            if (!v) {
                return v;
            }
            ops.push_back(std::move(*v));
        }
    }
    auto any_poison = [&] {
        for (const rt_value& v : ops) {
            if (v.poison) {
                return true;
            }
        }
        return false;
    };

    switch (category(i.op())) {
    case opcode_category::int_binary:
    case opcode_category::float_binary:
    case opcode_category::float_unary:
    case opcode_category::int_compare:
    case opcode_category::float_compare:
    case opcode_category::cast:
    case opcode_category::select:
    case opcode_category::freeze:
        return compute_lanes(i, ops);
    case opcode_category::vector:
        return execute_vector(i, ops);
    case opcode_category::memory:
        switch (i.op()) {
        case opcode::alloca: {
            u64 size = layout.alloc_size(i.aux_type());
            u64 align = std::max(i.align(), layout.alignment(i.aux_type()));
            if (memory_used_ + size > options_.max_memory) {
                return fail("memory limit reached");
            }
            u64 address = allocate(size, align, false, true);
            fr.stack_allocations.push_back(address);
            return rt_value::of(apint(pointer_bits, address));
        }
        case opcode::load:
            if (ops[0].poison) {
                return fail("load from a poison address");
            }
            return load(t, ops[0].bits.low_u64(), i.align());
        case opcode::store: {
            if (ops[1].poison) {
                return fail("store to a poison address");
            }
            auto stored = store(i.aux_type(), ops[0], ops[1].bits.low_u64(), i.align());
            if (!stored) {
                return std::unexpected(stored.error());
            }
            return rt_value::of(apint::zero(1));
        }
        case opcode::ptradd: {
            if (any_poison()) {
                return rt_value::poisoned(pointer_bits);
            }
            apint sum = ops[0].bits.add(ops[1].bits);
            if (i.has_flag(flag::inbounds)) {
                u64 base = ops[0].bits.low_u64();
                auto it = memory_.upper_bound(base);
                bool in_bounds = false;
                if (it != memory_.begin()) {
                    --it;
                    const allocation& a = *it->second;
                    u64 end = a.base + a.bytes.size();
                    u64 result = sum.low_u64();
                    bool overflowed = ops[0].bits.add_overflows_signed(ops[1].bits) &&
                                      ops[0].bits.add_overflows_unsigned(ops[1].bits);
                    in_bounds = base >= a.base && base <= end && result >= a.base &&
                                result <= end && !overflowed;
                }
                if (!in_bounds) {
                    return rt_value::poisoned(pointer_bits);
                }
            }
            return rt_value::of(sum);
        }
        default:
            ALPINE_UNREACHABLE("not a memory opcode");
        }
    case opcode_category::call: {
        auto callee = evaluate(fr, i.callee());
        if (!callee) {
            return callee;
        }
        if (callee->poison) {
            return fail("call through a poison pointer");
        }
        auto target = functions_by_address_.find(callee->bits.low_u64());
        if (target == functions_by_address_.end()) {
            return fail("call through a pointer that is not a function");
        }
        std::vector<rt_value> args;
        for (usize a = 0; a < i.call_arg_count(); ++a) {
            auto v = evaluate(fr, i.call_arg(a));
            if (!v) {
                return v;
            }
            args.push_back(std::move(*v));
        }
        const function* f = target->second;
        if (f->is_declaration() && f->name() == va_start_name) {
            return start_varargs(fr, args.at(0));
        }
        if (f->is_declaration() && f->name() == cpu_at_least_name) {
            return rt_value::of(apint(1, module_.cpu().level >= args.at(0).bits.low_u64()));
        }
        if (f->is_declaration() && f->name() == cpuid_name) {
            auto regs = host_cpuid(static_cast<u32>(args.at(0).bits.low_u64()),
                                   static_cast<u32>(args.at(1).bits.low_u64()));
            return rt_value::of(apint(32, regs[args.at(2).bits.low_u64() & 3]));
        }
        if (f->is_declaration() && f->name() == aarch64_id_reg_name) {
            return rt_value::of(apint(64, host_aarch64_id_reg(args.at(0).bits.low_u64())));
        }
        if (f->is_declaration() && f->name() == xgetbv_name) {
            if ((host_cpuid(1, 0)[2] & (u32{1} << 27)) == 0) {
                return fail("xgetbv on a CPU without OSXSAVE");
            }
            return rt_value::of(
                apint(64, host_xgetbv(static_cast<u32>(args.at(0).bits.low_u64()))));
        }
        const type* sig = f->signature();
        const type* site = i.aux_type();
        bool matches = sig == site;
        if (!matches && sig->is_variadic() && site->return_type() == sig->return_type() &&
            site->params().size() >= sig->params().size()) {
            matches =
                std::equal(sig->params().begin(), sig->params().end(), site->params().begin());
        }
        if (!f->is_declaration() && !matches) {
            return fail("indirect call to '@" + std::string(f->name()) +
                        "' with a mismatched signature");
        }
        return run(*f, args, depth + 1, site);
    }
    case opcode_category::terminator:
        break;
    }
    ALPINE_UNREACHABLE("unhandled instruction");
}

} // namespace alpine::lil
