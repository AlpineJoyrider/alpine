// Instruction selection for AArch64: LIL to MIR with virtual registers.
//
// Values live in 64-bit virtual registers: general-purpose ones for integers and pointers,
// and the floating-point class for f16, bf16, f32 and f64. Legal vectors (128 bits; see
// is_legal_vector) live in 16-byte virtual registers of the vector class, and are passed
// and returned in v registers. As in the x86-64 backend, the bits of a
// register above a value's width are undefined, and instructions that care (division, right
// shifts, comparisons, extensions) extend first. Integers of 65 to 128 bits live in two
// registers, the low and the high 64 bits. Structs and arrays are the address of a read-only
// stack copy.
//
// Calls follow the AAPCS64 as Linux uses it: integers in x0 to x7 and floats in v0 to v7,
// counted separately; 128-bit integers in an even-numbered pair of registers; homogeneous
// float aggregates of up to four members in consecutive v registers; other aggregates of up
// to 16 bytes in one or two x registers, and larger ones by reference to a copy. Arguments
// that do not fit go on the stack in 8-byte slots (16-byte aligned for 16-byte aligned
// types). Results come back in x0 and x1, or v0 to v3; larger ones go to memory whose
// address the caller passes in x8.

#include "alpine/aarch64/aarch64.hpp"
#include "alpine/aarch64/codegen.hpp"
#include "alpine/aarch64/encoder.hpp"
#include "alpine/lil/dominators.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <span>
#include <unordered_map>

namespace alpine::aarch64 {

namespace {

using mir::operand;
using mir::reg;

std::unexpected<std::string> fail(std::string message) {
    return std::unexpected(std::move(message));
}

operand use(reg r, u8 size = 8) {
    return operand::use_reg(r, size);
}
operand def(reg r, u8 size = 8) {
    return operand::def_reg(r, size);
}
operand use_def(reg r, u8 size = 8) {
    return operand::use_def_reg(r, size);
}
operand imm(i64 v) {
    return operand::immediate(v, 8);
}
operand mem(reg base, i32 disp, u8 size) {
    mir::memory m;
    m.base = base;
    m.disp = disp;
    return operand::mem_ref(m, size);
}

/// Bits of a scalar LIL value as held in a 64-bit register.
u32 value_width(const lil::type* t) {
    if (t->is_float()) {
        return t->scalar_bits();
    }
    return t->is_pointer() ? 64 : t->integer_width();
}

/// f16, bf16, f32 and f64 live in floating-point registers; f128 lives in q registers. A 16-bit
/// float sits in the low half of the register with zeros above it (as h-register writes and
/// 32-bit fmov leave it), and is computed with in single precision.
bool is_hw_float(const lil::type* t) {
    return t->is_float() && t->float_kind() != float_format::f128;
}

bool is_f128(const lil::type* t) {
    return t->is_float() && t->float_kind() == float_format::f128;
}

/// Values held whole in a q register: 128-bit vectors and f128 (which only moves here: its
/// arithmetic is already calls to the float runtime).
bool is_q(const lil::type* t) {
    return t->is_vector() || is_f128(t);
}

/// f16 or bf16.
bool is_half(const lil::type* t) {
    return t->is_float() &&
           (t->float_kind() == float_format::f16 || t->float_kind() == float_format::bf16);
}

bool is_bf16(const lil::type* t) {
    return t->is_float() && t->float_kind() == float_format::bf16;
}

/// Integers of 65 to 128 bits live in two 64-bit registers: the low and the high half.
bool is_wide(const lil::type* t) {
    return t->is_integer() && t->integer_width() > 64 && t->integer_width() <= 128;
}

/// The size of a float value in bytes.
u8 float_size(const lil::type* t) {
    return static_cast<u8>(t->scalar_bits() / 8);
}

/// The bytes of the register a scalar or vector value moves in: 16 for a vector, a float's
/// size, else 8.
u8 register_size(const lil::type* t) {
    return is_q(t) ? 16 : is_hw_float(t) ? float_size(t) : 8;
}

/// Leaves the backend can pass: integers, pointers and floats. An aggregate with an integer
/// wider than 128 bits is over 16 bytes, so it always travels in memory.
bool supported_leaves(const lil::type* t) {
    if (t->is_struct() || t->is_union()) {
        return std::ranges::all_of(t->fields(), supported_leaves);
    }
    if (t->is_array()) {
        return supported_leaves(t->element());
    }
    return t->is_pointer() || t->is_integer() || t->is_float();
}

u64 round_up(u64 value, u64 align) {
    return (value + align - 1) / align * align;
}

/// The members of a homogeneous floating-point aggregate (HFA): an aggregate whose scalars
/// are all f32 or all f64, at least one and at most four of them. Returns the member size in
/// bytes (4 or 8) and count, or nothing for any other type.
struct hfa_shape {
    u8 member = 0;
    u32 count = 0;
};

/// Collects the scalars of t at their offsets; false when one is not a float or misaligned.
bool float_leaves(const lil::type* t, u64 offset, const lil::data_layout& layout,
                  std::vector<std::pair<u64, u8>>& out) {
    if (offset % std::max<u64>(layout.alignment(t), 1) != 0) {
        return false;
    }
    if (t->is_struct() || t->is_union()) {
        std::vector<u64> offsets = layout.field_offsets(t);
        for (usize n = 0; n < t->fields().size(); ++n) {
            if (!float_leaves(t->fields()[n], offset + offsets[n], layout, out)) {
                return false;
            }
        }
        return true;
    }
    if (t->is_array()) {
        u64 stride = layout.alloc_size(t->element());
        for (u64 n = 0; n < t->count(); ++n) {
            if (!float_leaves(t->element(), offset + n * stride, layout, out) || out.size() > 8) {
                return false;
            }
        }
        return true;
    }
    if (!t->is_float()) {
        return false;
    }
    out.emplace_back(offset, float_size(t));
    return true;
}

std::optional<hfa_shape> hfa(const lil::type* t, const lil::data_layout& layout) {
    if (!t->is_aggregate()) {
        return std::nullopt;
    }
    std::vector<std::pair<u64, u8>> leaves;
    if (!float_leaves(t, 0, layout, leaves) || leaves.empty()) {
        return std::nullopt;
    }
    u8 member = leaves.front().second;
    u64 size = layout.alloc_size(t);
    if (size % member != 0 || size / member > 4 || size / member == 0) {
        return std::nullopt;
    }
    // Every member slot holds a float of the one size (a union's members may overlap).
    std::vector<bool> covered(size / member, false);
    for (const auto& [offset, bytes] : leaves) {
        if (bytes != member || offset % member != 0) {
            return std::nullopt;
        }
        covered[offset / member] = true;
    }
    if (!std::ranges::all_of(covered, [](bool b) { return b; })) {
        return std::nullopt;
    }
    return hfa_shape{member, static_cast<u32>(size / member)};
}

/// Where one argument or result travels.
struct placement {
    enum class kind : u8 {
        registers, ///< In regs; for aggregates, part n holds bytes at offsets[n].
        stack,     ///< At stack_offset in the argument area, stack_size bytes.
        indirect,  ///< A copy's address, itself placed in regs[0] or on the stack.
    };
    kind how = kind::registers;
    std::vector<reg> regs;
    std::vector<u32> offsets;
    std::vector<u8> sizes;
    u64 stack_offset = 0;
    u64 stack_size = 0;
    bool address_on_stack = false; ///< indirect: the address is in the stack argument area.
};

/// The AAPCS64 argument assignment, shared by callers and callees.
class argument_assigner {
public:
    explicit argument_assigner(const lil::data_layout& layout) : layout_(layout) {}

    placement place(const lil::type* t) {
        placement p;
        if (is_wide(t)) {
            ngrn_ += ngrn_ % 2; // an even-numbered pair
            if (ngrn_ + 2 <= 8) {
                add_gpr(p, 0, 8);
                add_gpr(p, 8, 8);
                return p;
            }
            ngrn_ = 8;
            return on_stack(p, 16, 16);
        }
        if (is_hw_float(t)) {
            if (nsrn_ < 8) {
                p.regs.push_back(float_argument_registers[nsrn_++]);
                p.offsets.push_back(0);
                p.sizes.push_back(float_size(t));
                return p;
            }
            return on_stack(p, 8, 8);
        }
        if (is_q(t)) { // a 128-bit short vector or an f128: one q register
            if (nsrn_ < 8) {
                p.regs.push_back(float_argument_registers[nsrn_++]);
                p.offsets.push_back(0);
                p.sizes.push_back(16);
                return p;
            }
            return on_stack(p, 16, 16);
        }
        if (!t->is_aggregate()) {
            if (ngrn_ < 8) {
                add_gpr(p, 0, 8);
                return p;
            }
            return on_stack(p, 8, 8);
        }
        u64 size = layout_.alloc_size(t);
        u64 align = layout_.alignment(t);
        if (auto h = hfa(t, layout_)) {
            if (nsrn_ + h->count <= 8) {
                for (u32 n = 0; n < h->count; ++n) {
                    p.regs.push_back(float_argument_registers[nsrn_++]);
                    p.offsets.push_back(n * h->member);
                    p.sizes.push_back(h->member);
                }
                return p;
            }
            nsrn_ = 8;
            return on_stack(p, round_up(size, 8), std::max<u64>(align, 8));
        }
        if (size > 16) {
            p.how = placement::kind::indirect;
            if (ngrn_ < 8) {
                p.regs.push_back(argument_registers[ngrn_++]);
            } else {
                p.address_on_stack = true;
                p.stack_offset = take_stack(8, 8);
                p.stack_size = 8;
            }
            return p;
        }
        u64 words = std::max<u64>((size + 7) / 8, 1);
        if (align == 16) {
            ngrn_ += ngrn_ % 2;
        }
        if (ngrn_ + words <= 8) {
            for (u64 n = 0; n < words; ++n) {
                add_gpr(p, static_cast<u32>(8 * n), 8);
            }
            return p;
        }
        ngrn_ = 8;
        return on_stack(p, words * 8, std::max<u64>(align, 8));
    }

    [[nodiscard]] usize ngrn() const { return ngrn_; }
    [[nodiscard]] usize nsrn() const { return nsrn_; }
    [[nodiscard]] u64 stack_bytes() const { return nsaa_; }

private:
    void add_gpr(placement& p, u32 offset, u8 size) {
        p.regs.push_back(argument_registers[ngrn_++]);
        p.offsets.push_back(offset);
        p.sizes.push_back(size);
    }
    u64 take_stack(u64 size, u64 align) {
        nsaa_ = round_up(nsaa_, std::min<u64>(align, 16));
        u64 at = nsaa_;
        nsaa_ += round_up(size, 8);
        return at;
    }
    placement on_stack(placement& p, u64 size, u64 align) {
        p.how = placement::kind::stack;
        p.stack_offset = take_stack(size, align);
        p.stack_size = size;
        return p;
    }

    const lil::data_layout& layout_;
    usize ngrn_ = 0;
    usize nsrn_ = 0;
    u64 nsaa_ = 0;
};

/// Where a result comes back: registers (as a placement), or memory through x8.
placement place_result(const lil::type* t, const lil::data_layout& layout) {
    argument_assigner a(layout);
    placement p = a.place(t);
    if (p.how != placement::kind::registers) {
        // Larger results (and none other) go to memory the caller provides.
        p = {};
        p.how = placement::kind::indirect;
        p.regs.push_back(indirect_result);
    }
    return p;
}

class selector {
public:
    selector(const lil::module& m, mir::module& out, const compile_options& options)
        : module_(m), out_(out), options_(options) {}

    std::expected<void, std::string> run() {
        for (const lil::function* f : module_.functions()) {
            if (f->is_declaration()) {
                continue;
            }
            if (auto r = select_function(*f); !r) {
                return fail("in function '@" + std::string(f->name()) + "': " + r.error());
            }
        }
        for (const lil::global_variable* g : module_.globals()) {
            select_global(*g);
        }
        return {};
    }

private:
    // ---- Helpers ---------------------------------------------------------------------------

    void emit(mir::instr i) { fn_->blocks()[block_].instrs.push_back(std::move(i)); }
    reg fresh() { return fn_->new_vreg(8); }
    reg fresh_fpr() { return fn_->new_vreg(8, fpr_class); }
    reg fresh_vector() { return fn_->new_vreg(16, vec_class); }
    reg fresh_for(const lil::type* t) {
        return is_q(t) ? fresh_vector() : is_hw_float(t) ? fresh_fpr() : fresh();
    }
    /// A register for one part of a value passed in phys, of size bytes.
    reg fresh_part(reg phys, u8 size) {
        return !is_fpr(phys) ? fresh() : size == 16 ? fresh_vector() : fresh_fpr();
    }
    [[nodiscard]] bool fpr_reg(reg r) const { return holds_fpr(*fn_, r); }
    [[nodiscard]] bool vector_reg(reg r) const { return holds_vector(*fn_, r); }

    /// Copies src to dst; between register classes the bits move with fmov. Vectors move
    /// whole, whatever size says.
    void move(reg dst, reg src, u8 size = 8) {
        if (vector_reg(dst) || vector_reg(src)) {
            size = 16;
        }
        emit(make(op::mov, {def(dst, size), use(src, size)}));
    }
    reg copy(reg src) {
        reg r = vector_reg(src) ? fresh_vector() : fpr_reg(src) ? fresh_fpr() : fresh();
        move(r, src);
        return r;
    }
    reg constant(u64 bits) {
        reg r = fresh();
        emit(make(op::mov, {def(r), imm(static_cast<i64>(bits))}));
        return r;
    }

    std::expected<void, std::string> check_type(const lil::type* t) {
        if (t->is_pointer() || (t->is_integer() && t->integer_width() <= 128) || t->is_float() ||
            is_legal_vector(t) || (t->is_aggregate() && supported_leaves(t))) {
            return {};
        }
        return fail("the AArch64 backend does not support " + t->to_string() + " values yet");
    }

    /// A register holding v. Constants and globals are materialized into a new register.
    std::expected<reg, std::string> value_reg(const lil::value* v) {
        switch (v->kind()) {
        case lil::value_kind::constant_int: {
            if (auto r = check_type(v->ty()); !r) {
                return std::unexpected(r.error());
            }
            return constant(static_cast<const lil::constant_int*>(v)->get().low_u64());
        }
        case lil::value_kind::constant_null:
        case lil::value_kind::constant_poison: {
            if (auto r = check_type(v->ty()); !r) {
                return std::unexpected(r.error());
            }
            if (v->ty()->is_aggregate()) {
                return aggregate_slot(v->ty()); // poison: any bytes will do
            }
            if (is_q(v->ty())) {
                return vector_constant(std::array<u8, 16>{}); // poison: any bits will do
            }
            reg r = constant(0);
            if (is_hw_float(v->ty())) {
                reg f = fresh_fpr();
                move(f, r);
                return f;
            }
            return r;
        }
        case lil::value_kind::constant_vector:
            return vector_constant(vector_bytes(static_cast<const lil::constant_vector*>(v)));
        case lil::value_kind::global_variable:
        case lil::value_kind::function: {
            reg r = fresh();
            mir::memory m;
            m.symbol = static_cast<i32>(out_.symbol(v->name()));
            // Declarations, and exported variables a program may replace, through the GOT.
            if (v->kind() == lil::value_kind::function) {
                m.got = static_cast<const lil::function*>(v)->is_declaration();
            } else {
                const auto* g = static_cast<const lil::global_variable*>(v);
                m.got = g->is_declaration() || g->linkage() == lil::linkage::external;
            }
            emit(make(op::addr, {def(r), operand::mem_ref(m, 8)}));
            return r;
        }
        case lil::value_kind::constant_float: {
            if (auto r = check_type(v->ty()); !r) {
                return std::unexpected(r.error());
            }
            const apint& value = static_cast<const lil::constant_float*>(v)->bits();
            if (is_f128(v->ty())) {
                std::array<u8, 16> bytes{};
                for (u32 n = 0; n < 16; ++n) {
                    bytes[n] = static_cast<u8>(value.lshr(8 * n).low_u64());
                }
                return vector_constant(bytes);
            }
            u8 size = float_size(v->ty());
            reg bits = constant(value.low_u64());
            reg r = fresh_fpr();
            move(r, bits, size);
            return r;
        }
        default: {
            auto it = values_.find(v);
            if (it == values_.end()) {
                return fail("value used before it was selected");
            }
            return it->second;
        }
        }
    }

    /// The low width bits of src, zero- or sign-extended to 64 bits.
    reg extend(reg src, u32 width, bool sign) {
        if (width >= 64) {
            return src;
        }
        reg r = fresh();
        emit(make(sign ? op::sbfx : op::ubfx, {def(r), use(src), imm(0), imm(width)}));
        return r;
    }

    /// A memory operand for size bytes at base + offset, adding the offset into a register
    /// first when no load or store reaches it.
    operand at(reg base, i64 offset, u8 size) {
        if (memory_offset(offset, size)) {
            return mem(base, static_cast<i32>(offset), size);
        }
        reg address = fresh();
        add_offset(address, base, offset);
        return mem(address, 0, size);
    }

    /// dst = base + offset.
    void add_offset(reg dst, reg base, i64 offset) {
        if (arithmetic_immediate(offset) || arithmetic_immediate(-offset)) {
            emit(make(op::add, {def(dst), use(base), imm(offset)}));
            return;
        }
        reg k = constant(static_cast<u64>(offset));
        emit(make(op::add, {def(dst), use(base), use(k)}));
    }

    /// A new block, named after the current one.
    u32 new_block(const std::string& suffix) {
        return fn_->add_block(fn_->blocks()[block_].name + "." + suffix);
    }

    /// The function's block that traps, made on first use.
    u32 trap_block() {
        if (trap_ < 0) {
            u32 saved = block_;
            trap_ = static_cast<i32>(fn_->add_block(fn_->name() + ".trap"));
            block_ = static_cast<u32>(trap_);
            emit(make(op::brk, {imm(1000)}));
            block_ = saved;
        }
        return static_cast<u32>(trap_);
    }

    /// Continues in a new block when cond holds for the flags, else jumps to other.
    void branch(cond c, u32 taken, u32 other) {
        emit(make_cond(op::bcc, c, {operand::block_ref(taken)}));
        emit(make(op::b, {operand::block_ref(other)}));
    }

    // Aggregate values are the address of a stack copy that nothing writes to after it is made,
    // rounded up to whole eightbytes so that the ABI code can move eightbytes freely.

    reg aggregate_slot(const lil::type* t) {
        const lil::data_layout& layout = module_.layout();
        i32 frame = fn_->add_frame_object(std::max<u64>(round_up(layout.alloc_size(t), 8), 8),
                                          std::max<u64>(layout.alignment(t), 8));
        mir::memory m;
        m.frame = frame;
        reg r = fresh();
        emit(make(op::addr, {def(r), operand::mem_ref(m, 8)}));
        return r;
    }

    /// Copies size bytes from src + source_offset to dst + destination_offset.
    void copy_bytes(reg dst, i64 destination_offset, reg src, i64 source_offset, u64 size) {
        for (u64 done = 0; done < size;) {
            u64 chunk = std::min<u64>(size - done, 8);
            auto off = static_cast<i64>(done);
            reg v = load_bytes(src, source_offset + off, chunk);
            store_bytes(dst, destination_offset + off, chunk, v);
            done += chunk;
        }
    }

    /// Loads size bytes (1 to 8) at base + offset, zero-extended to 64 bits.
    reg load_bytes(reg base, i64 offset, u64 size) {
        reg r = fresh();
        if (size == 1 || size == 2 || size == 4 || size == 8) {
            auto s = static_cast<u8>(size);
            emit(make(op::ldr, {def(r, s), at(base, offset, s)}));
            return r;
        }
        // 3, 5, 6 or 7 bytes: the largest power of two first, then the rest above it.
        u64 first = size > 4 ? 4 : 2;
        reg low = load_bytes(base, offset, first);
        reg rest = load_bytes(base, offset + static_cast<i64>(first), size - first);
        reg shifted = fresh();
        emit(make(op::lsl, {def(shifted), use(rest), imm(static_cast<i64>(8 * first))}));
        emit(make(op::orr, {def(r), use(low), use(shifted)}));
        return r;
    }

    /// Stores the low size bytes (1 to 8) of v at base + offset.
    void store_bytes(reg base, i64 offset, u64 size, reg v) {
        if (size == 1 || size == 2 || size == 4 || size == 8) {
            auto s = static_cast<u8>(size);
            emit(make(op::str, {use(v, s), at(base, offset, s)}));
            return;
        }
        u64 first = size > 4 ? 4 : 2;
        store_bytes(base, offset, first, v);
        reg rest = fresh();
        emit(make(op::lsr, {def(rest), use(v), imm(static_cast<i64>(8 * first))}));
        store_bytes(base, offset + static_cast<i64>(first), size - first, rest);
    }

    // ---- Vectors (Advanced SIMD) -------------------------------------------------------------
    //
    // A legal vector lives in a q register (a 16-byte virtual register of the vector class).
    // A vector of N i1 lanes is a mask: N lanes of 128/N bits, all ones for true, which is
    // what the compares produce. Lanes are numbered from the low end, as in memory.
    // legalize_vectors has already split what has no instruction here into lanes.

    static bool involves_vector(const lil::instruction& i) {
        if (is_q(i.ty())) {
            return true;
        }
        for (usize n = 0; n < i.operand_count(); ++n) {
            if (is_q(i.operand(n)->ty())) {
                return true;
            }
        }
        return false;
    }

    /// The bytes of a constant vector; poison lanes are zero.
    static std::array<u8, 16> vector_bytes(const lil::constant_vector* c) {
        u32 w = lane_bits(c->ty());
        bool mask = c->ty()->element()->is_bool();
        std::array<u8, 16> bytes{};
        usize at = 0;
        for (const lil::value* lane : c->elements()) {
            u64 bits = 0;
            if (lane->kind() == lil::value_kind::constant_int) {
                const apint& v = static_cast<const lil::constant_int*>(lane)->get();
                bits = mask ? (v.is_zero() ? 0 : ~u64{0}) : v.zext_or_trunc(64).low_u64();
            } else if (lane->kind() == lil::value_kind::constant_float) {
                bits = static_cast<const lil::constant_float*>(lane)->bits().low_u64();
            }
            for (u32 n = 0; n < w / 8 && at < bytes.size(); ++n) {
                bytes[at++] = static_cast<u8>(bits >> (8 * n));
            }
        }
        return bytes;
    }

    /// A vector register holding 16 constant bytes: movi for zero, else the low 64 bits in
    /// both halves (dup), and the high ones inserted when they differ.
    reg vector_constant(const std::array<u8, 16>& bytes) {
        reg r = fresh_vector();
        u64 low = 0;
        u64 high = 0;
        for (usize n = 0; n < 8; ++n) {
            low |= u64{bytes[n]} << (8 * n);
            high |= u64{bytes[n + 8]} << (8 * n);
        }
        if (low == 0 && high == 0) {
            emit(make(op::vmovi0, {def(r, 16)}));
            return r;
        }
        emit(make_lanes(op::vdup, 8, {def(r, 16), use(constant(low))}));
        if (high != low) {
            emit(make_lanes(op::vins, 8, {use_def(r, 16), use(constant(high)), imm(1)}));
        }
        return r;
    }

    /// A vector with every lane of lane_bytes bytes equal to the low bits of x.
    reg splat(reg x, u32 lane_bytes) {
        reg r = fresh_vector();
        emit(make_lanes(op::vdup, lane_bytes, {def(r, 16), use(x, lane_bytes == 8 ? 8 : 4)}));
        return r;
    }

    reg lanes2(op o, u32 lane_bytes, reg a) {
        reg r = fresh_vector();
        emit(make_lanes(o, lane_bytes, {def(r, 16), use(a, 16)}));
        return r;
    }
    reg lanes3(op o, u32 lane_bytes, reg a, reg b) {
        reg r = fresh_vector();
        emit(make_lanes(o, lane_bytes, {def(r, 16), use(a, 16), use(b, 16)}));
        return r;
    }
    reg lanes_shift(op o, u32 lane_bytes, reg a, u32 amount) {
        reg r = fresh_vector();
        emit(make_lanes(o, lane_bytes, {def(r, 16), use(a, 16), imm(amount)}));
        return r;
    }
    reg vector_not(reg a) { return lanes2(op::vnot, 1, a); }
    reg vector_or(reg a, reg b) { return lanes3(op::vorr, 1, a, b); }

    /// The lanes of a where mask is set, else of b: bsl, which reads three registers, or
    /// without register allocation (whose stack slots go through two scratch registers)
    /// b ^ ((a ^ b) & mask).
    reg blend(reg mask, reg a, reg b) {
        if (!options_.optimize) {
            reg differ = lanes3(op::veor, 1, a, b);
            return lanes3(op::veor, 1, b, lanes3(op::vand, 1, differ, mask));
        }
        reg r = copy(mask);
        emit(make_lanes(op::vbsl, 1, {use_def(r, 16), use(a, 16), use(b, 16)}));
        return r;
    }

    /// The amount of a shift by the same constant in every lane, if it is below the lane width.
    static std::optional<u32> splat_amount(const lil::value* v, u32 width) {
        if (v->kind() != lil::value_kind::constant_vector) {
            return std::nullopt;
        }
        const auto* c = static_cast<const lil::constant_vector*>(v);
        const lil::value* first = c->element(0);
        if (first->kind() != lil::value_kind::constant_int ||
            !std::ranges::all_of(c->elements(), [&](const lil::value* e) { return e == first; })) {
            return std::nullopt;
        }
        const apint& k = static_cast<const lil::constant_int*>(first)->get();
        if (!k.ult(apint(k.width(), width))) {
            return std::nullopt;
        }
        return static_cast<u32>(k.low_u64());
    }

    std::expected<void, std::string> select_vector(const lil::instruction& i) {
        std::vector<reg> ops;
        for (usize n = 0; n < i.operand_count(); ++n) {
            const lil::value* v = i.operand(n);
            // Lane indexes and shuffle masks are read where they are used, and a poison
            // operand of a shuffle or an insert needs no register.
            bool skip = (i.op() == lil::opcode::extractelement && n == 1) ||
                        (i.op() == lil::opcode::insertelement && (n == 2 || n == 0)) ||
                        (i.op() == lil::opcode::shufflevector &&
                         (n == 2 || v->kind() == lil::value_kind::constant_poison));
            if (skip) {
                ops.push_back(mir::no_reg);
                continue;
            }
            auto r = value_reg(v);
            if (!r) {
                return std::unexpected(r.error());
            }
            ops.push_back(*r);
        }
        const lil::type* t = i.ty();
        switch (lil::category(i.op())) {
        case lil::opcode_category::int_binary: {
            u32 b = lane_bits(t) / 8;
            switch (i.op()) {
            case lil::opcode::add:
                values_[&i] = lanes3(op::vadd, b, ops[0], ops[1]);
                return {};
            case lil::opcode::sub:
                values_[&i] = lanes3(op::vsub, b, ops[0], ops[1]);
                return {};
            case lil::opcode::mul:
                values_[&i] = lanes3(op::vmul, b, ops[0], ops[1]);
                return {};
            case lil::opcode::and_:
                values_[&i] = lanes3(op::vand, 1, ops[0], ops[1]);
                return {};
            case lil::opcode::or_:
                values_[&i] = lanes3(op::vorr, 1, ops[0], ops[1]);
                return {};
            case lil::opcode::xor_:
                values_[&i] = lanes3(op::veor, 1, ops[0], ops[1]);
                return {};
            case lil::opcode::shl:
            case lil::opcode::lshr:
            case lil::opcode::ashr: {
                bool left = i.op() == lil::opcode::shl;
                bool arithmetic = i.op() == lil::opcode::ashr;
                if (auto k = splat_amount(i.operand(1), 8 * b)) {
                    values_[&i] =
                        *k == 0 ? copy(ops[0])
                        : left  ? lanes_shift(op::vshl, b, ops[0], *k)
                                : lanes_shift(arithmetic ? op::vsshr : op::vushr, b, ops[0], *k);
                    return {};
                }
                // ushl and sshl shift each lane by the signed low byte of the other's lane:
                // right for a negative amount. Amounts past the width give poison anyway.
                reg amount = left ? ops[1] : lanes2(op::vneg, b, ops[1]);
                values_[&i] = lanes3(arithmetic ? op::vsshl : op::vushl, b, ops[0], amount);
                return {};
            }
            default:
                break;
            }
            break;
        }
        case lil::opcode_category::float_binary: {
            u32 b = lane_bits(t) / 8;
            op o = i.op() == lil::opcode::fadd   ? op::vfadd
                   : i.op() == lil::opcode::fsub ? op::vfsub
                   : i.op() == lil::opcode::fmul ? op::vfmul
                                                 : op::vfdiv;
            values_[&i] = lanes3(o, b, ops[0], ops[1]);
            return {};
        }
        case lil::opcode_category::float_unary:
            values_[&i] = lanes2(op::vfneg, lane_bits(t) / 8, ops[0]);
            return {};
        case lil::opcode_category::int_compare:
            values_[&i] =
                vector_icmp(i.int_pred(), lane_bits(i.operand(0)->ty()) / 8, ops[0], ops[1]);
            return {};
        case lil::opcode_category::float_compare:
            values_[&i] =
                vector_fcmp(i.float_pred(), lane_bits(i.operand(0)->ty()) / 8, ops[0], ops[1]);
            return {};
        case lil::opcode_category::cast:
            return select_vector_cast(i, ops[0]);
        case lil::opcode_category::select: {
            reg mask = ops[0];
            if (!i.operand(0)->ty()->is_vector()) {
                // Every lane from one side: bit 0 of the condition, spread over all bits.
                reg all = fresh();
                emit(make(op::sbfx, {def(all), use(ops[0]), imm(0), imm(1)}));
                mask = splat(all, 8);
            }
            values_[&i] = blend(mask, ops[1], ops[2]);
            return {};
        }
        case lil::opcode_category::freeze:
            values_[&i] = copy(ops[0]);
            return {};
        case lil::opcode_category::vector:
            if (i.op() == lil::opcode::extractelement) {
                return select_extract(i, ops[0]);
            }
            if (i.op() == lil::opcode::insertelement) {
                return select_insert(i, ops[1]);
            }
            return select_shuffle(i, ops[0], ops[1]);
        default:
            break;
        }
        return fail("the AArch64 backend does not support '" +
                    std::string(lil::opcode_name(i.op())) + "' on " + t->to_string() + " here");
    }

    reg vector_icmp(lil::int_predicate p, u32 b, reg x, reg y) {
        using ip = lil::int_predicate;
        switch (p) {
        case ip::eq:
            return lanes3(op::vcmeq, b, x, y);
        case ip::ne:
            return vector_not(lanes3(op::vcmeq, b, x, y));
        case ip::sgt:
            return lanes3(op::vcmgt, b, x, y);
        case ip::sge:
            return lanes3(op::vcmge, b, x, y);
        case ip::slt:
            return lanes3(op::vcmgt, b, y, x);
        case ip::sle:
            return lanes3(op::vcmge, b, y, x);
        case ip::ugt:
            return lanes3(op::vcmhi, b, x, y);
        case ip::uge:
            return lanes3(op::vcmhs, b, x, y);
        case ip::ult:
            return lanes3(op::vcmhi, b, y, x);
        default: // ule
            return lanes3(op::vcmhs, b, y, x);
        }
    }

    /// fcmeq, fcmgt and fcmge are false for NaNs: the ordered predicates directly, and the
    /// unordered ones as the inverse of the opposite ordered one.
    reg vector_fcmp(lil::float_predicate p, u32 b, reg x, reg y) {
        using fp = lil::float_predicate;
        switch (p) {
        case fp::oeq:
            return lanes3(op::vfcmeq, b, x, y);
        case fp::ogt:
            return lanes3(op::vfcmgt, b, x, y);
        case fp::oge:
            return lanes3(op::vfcmge, b, x, y);
        case fp::olt:
            return lanes3(op::vfcmgt, b, y, x);
        case fp::ole:
            return lanes3(op::vfcmge, b, y, x);
        case fp::one:
            return vector_or(lanes3(op::vfcmgt, b, x, y), lanes3(op::vfcmgt, b, y, x));
        case fp::ord:
            return vector_or(lanes3(op::vfcmge, b, x, y), lanes3(op::vfcmgt, b, y, x));
        case fp::ueq:
            return vector_not(vector_fcmp(fp::one, b, x, y));
        case fp::une:
            return vector_not(vector_fcmp(fp::oeq, b, x, y));
        case fp::ugt:
            return vector_not(vector_fcmp(fp::ole, b, x, y));
        case fp::uge:
            return vector_not(vector_fcmp(fp::olt, b, x, y));
        case fp::ult:
            return vector_not(vector_fcmp(fp::oge, b, x, y));
        case fp::ule:
            return vector_not(vector_fcmp(fp::ogt, b, x, y));
        default: // uno
            return vector_not(vector_fcmp(fp::ord, b, x, y));
        }
    }

    std::expected<void, std::string> select_vector_cast(const lil::instruction& i, reg v) {
        const lil::type* from = i.operand(0)->ty();
        const lil::type* to = i.ty();
        if (i.op() == lil::opcode::bitcast && is_q(from) && is_q(to)) {
            values_[&i] = copy(v); // the same 128 bits
            return {};
        }
        if (!from->is_vector() || !to->is_vector()) {
            return select_vector_bitcast(i, v);
        }
        u32 b = lane_bits(to) / 8;
        switch (i.op()) {
        case lil::opcode::bitcast:
        case lil::opcode::sext: // a mask lane is already all ones or zeros
            values_[&i] = copy(v);
            return {};
        case lil::opcode::sitofp:
            values_[&i] = lanes2(op::vscvtf, b, v);
            return {};
        case lil::opcode::uitofp:
            values_[&i] = lanes2(op::vucvtf, b, v);
            return {};
        case lil::opcode::fptosi:
            values_[&i] = lanes2(op::vfcvtzs, b, v);
            return {};
        case lil::opcode::fptoui:
            values_[&i] = lanes2(op::vfcvtzu, b, v);
            return {};
        case lil::opcode::zext:
            values_[&i] = lanes_shift(op::vushr, b, v, 8 * b - 1);
            return {};
        case lil::opcode::trunc: {
            // The low bit of each lane, spread over the lane.
            reg up = lanes_shift(op::vshl, b, v, 8 * b - 1);
            values_[&i] = lanes_shift(op::vsshr, b, up, 8 * b - 1);
            return {};
        }
        default:
            return fail("the AArch64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' from " + from->to_string() +
                        " to " + to->to_string());
        }
    }

    /// A bitcast between a 128-bit vector or an f128 and an i128: the two halves move between
    /// the lanes and general-purpose registers.
    std::expected<void, std::string> select_vector_bitcast(const lil::instruction& i, reg v) {
        const lil::type* from = i.operand(0)->ty();
        const lil::type* to = i.ty();
        auto bits = [](const lil::type* t) {
            return is_f128(t) || (t->is_vector() && !t->element()->is_bool());
        };
        bool to_wide = bits(from) && is_wide(to) && to->integer_width() == 128;
        bool from_wide = bits(to) && is_wide(from) && from->integer_width() == 128;
        if (i.op() != lil::opcode::bitcast || (!to_wide && !from_wide)) {
            return fail("the AArch64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' from " + from->to_string() +
                        " to " + to->to_string());
        }
        if (to_wide) {
            reg low = fresh();
            reg high = fresh();
            emit(make_lanes(op::vumov, 8, {def(low), use(v, 16), imm(0)}));
            emit(make_lanes(op::vumov, 8, {def(high), use(v, 16), imm(1)}));
            values_[&i] = low;
            high_[&i] = high;
            return {};
        }
        auto w = wide(i.operand(0));
        if (!w) {
            return std::unexpected(w.error());
        }
        reg r = fresh_vector();
        emit(make_lanes(op::vdup, 8, {def(r, 16), use((*w)[0])}));
        emit(make_lanes(op::vins, 8, {use_def(r, 16), use((*w)[1]), imm(1)}));
        values_[&i] = r;
        return {};
    }

    /// A 16-byte stack slot and a register holding its address.
    reg vector_slot() {
        i32 frame = fn_->add_frame_object(16, 16);
        mir::memory m;
        m.frame = frame;
        reg r = fresh();
        emit(make(op::addr, {def(r), operand::mem_ref(m, 8)}));
        return r;
    }

    /// The lane of a constant index, or nothing for a variable one. An index past the end
    /// gives poison, so any lane will do: the index wraps.
    static std::optional<u64> constant_lane(const lil::value* index, usize count) {
        if (index->kind() == lil::value_kind::constant_int) {
            return static_cast<const lil::constant_int*>(index)->get().low_u64() & (count - 1);
        }
        if (index->kind() == lil::value_kind::constant_poison) {
            return 0;
        }
        return std::nullopt;
    }

    /// The address of lane index (wrapped into range) of a vector stored at base.
    std::expected<reg, std::string> lane_address(reg base, const lil::value* index, usize count,
                                                 u32 lane_bytes) {
        auto k = value_reg(index);
        if (!k) {
            return k;
        }
        reg wrapped = fresh();
        emit(make(op::and_, {def(wrapped), use(*k), imm(static_cast<i64>(count - 1))}));
        reg offset = wrapped;
        if (lane_bytes > 1) {
            offset = fresh();
            emit(make(op::lsl, {def(offset), use(wrapped),
                                imm(std::countr_zero(static_cast<u32>(lane_bytes)))}));
        }
        reg address = fresh();
        emit(make(op::add, {def(address), use(base), use(offset)}));
        return address;
    }

    std::expected<void, std::string> select_extract(const lil::instruction& i, reg v) {
        const lil::type* t = i.operand(0)->ty();
        u32 b = lane_bits(t) / 8;
        bool float_lane = t->element()->is_float();
        std::optional<u64> lane = constant_lane(i.operand(1), t->count());
        if (lane) {
            reg r = float_lane ? fresh_fpr() : fresh();
            op o = float_lane ? op::vdupel : op::vumov;
            u8 size = float_lane || b == 8 ? static_cast<u8>(b) : 4;
            emit(make_lanes(o, b, {def(r, size), use(v, 16), imm(static_cast<i64>(*lane))}));
            values_[&i] = r;
            return {};
        }
        // Through memory: the vector to a slot, then the lane back.
        reg slot = vector_slot();
        emit(make(op::str, {use(v, 16), mem(slot, 0, 16)}));
        auto address = lane_address(slot, i.operand(1), t->count(), b);
        if (!address) {
            return std::unexpected(address.error());
        }
        if (float_lane) {
            reg r = fresh_fpr();
            emit(make(op::ldr, {def(r, static_cast<u8>(b)), mem(*address, 0, static_cast<u8>(b))}));
            values_[&i] = r;
        } else {
            values_[&i] = load_bytes(*address, 0, b);
        }
        return {};
    }

    std::expected<void, std::string> select_insert(const lil::instruction& i, reg x) {
        const lil::type* t = i.ty();
        u32 b = lane_bits(t) / 8;
        bool float_lane = t->element()->is_float();
        if (t->element()->is_bool()) {
            // An i1 becomes a whole mask lane: bit 0, spread over all bits.
            reg all = fresh();
            emit(make(op::sbfx, {def(all), use(x), imm(0), imm(1)}));
            x = all;
        }
        std::optional<u64> lane = constant_lane(i.operand(2), t->count());
        bool into_poison = i.operand(0)->kind() == lil::value_kind::constant_poison;
        if (into_poison && lane) {
            // The other lanes may hold anything: the value in every lane (a splat's start), or,
            // for a float, its whole register.
            if (float_lane) {
                reg r = fresh_vector();
                move(r, x, 16);
                if (*lane != 0) {
                    emit(make_lanes(
                        op::vinsel, b,
                        {use_def(r, 16), use(r, 16), imm(static_cast<i64>(*lane)), imm(0)}));
                }
                values_[&i] = r;
            } else {
                values_[&i] = splat(x, b);
            }
            return {};
        }
        auto base = value_reg(i.operand(0));
        if (!base) {
            return std::unexpected(base.error());
        }
        if (lane) {
            reg r = copy(*base);
            if (float_lane) {
                emit(
                    make_lanes(op::vinsel, b,
                               {use_def(r, 16), use(x, 16), imm(static_cast<i64>(*lane)), imm(0)}));
            } else {
                emit(make_lanes(
                    op::vins, b,
                    {use_def(r, 16), use(x, b == 8 ? 8 : 4), imm(static_cast<i64>(*lane))}));
            }
            values_[&i] = r;
            return {};
        }
        reg slot = vector_slot();
        emit(make(op::str, {use(*base, 16), mem(slot, 0, 16)}));
        auto address = lane_address(slot, i.operand(2), t->count(), b);
        if (!address) {
            return std::unexpected(address.error());
        }
        if (float_lane) {
            emit(make(op::str, {use(x, static_cast<u8>(b)), mem(*address, 0, static_cast<u8>(b))}));
        } else {
            store_bytes(*address, 0, b, x);
        }
        reg r = fresh_vector();
        emit(make(op::ldr, {def(r, 16), mem(slot, 0, 16)}));
        values_[&i] = r;
        return {};
    }

    /// One ins per lane that does not already sit in place, into a copy of the operand that
    /// has the most lanes in place.
    std::expected<void, std::string> select_shuffle(const lil::instruction& i, reg a, reg b) {
        const lil::type* t = i.ty();
        auto count = static_cast<i64>(t->count());
        if (static_cast<i64>(i.operand(0)->ty()->count()) != count) {
            return fail("the AArch64 backend does not support shuffles that change the lane "
                        "count of " +
                        t->to_string());
        }
        u32 bytes = lane_bits(t) / 8;
        const lil::value* m = i.operand(2);
        std::vector<i64> mask;
        for (i64 n = 0; n < count; ++n) {
            const lil::value* lane =
                m->kind() == lil::value_kind::constant_vector
                    ? static_cast<const lil::constant_vector*>(m)->element(static_cast<usize>(n))
                    : m;
            mask.push_back(
                lane->kind() == lil::value_kind::constant_int
                    ? static_cast<i64>(static_cast<const lil::constant_int*>(lane)->get().low_u64())
                    : -1);
        }
        i64 in_place_a = 0;
        i64 in_place_b = 0;
        for (i64 n = 0; n < count; ++n) {
            in_place_a += mask[static_cast<usize>(n)] == n ? 1 : 0;
            in_place_b += mask[static_cast<usize>(n)] == n + count ? 1 : 0;
        }
        // The same lane everywhere, as in a splat: one dup.
        i64 first = -1;
        bool same = true;
        for (i64 k : mask) {
            first = first < 0 ? k : first;
            same = same && (k < 0 || k == first);
        }
        if (same && first >= 0 && (first < count ? a : b) != mir::no_reg) {
            // An integer inserted into a poison vector is in every lane already.
            const lil::value* source = i.operand(first < count ? 0 : 1);
            if (source->kind() == lil::value_kind::instruction) {
                const auto* insert = static_cast<const lil::instruction*>(source);
                if (insert->op() == lil::opcode::insertelement &&
                    insert->operand(0)->kind() == lil::value_kind::constant_poison &&
                    !t->element()->is_float() &&
                    constant_lane(insert->operand(2), t->count()) ==
                        static_cast<u64>(first % count)) {
                    values_[&i] = copy(first < count ? a : b);
                    return {};
                }
            }
            reg r = fresh_vector();
            emit(make_lanes(op::vduplane, bytes,
                            {def(r, 16), use(first < count ? a : b, 16), imm(first % count)}));
            values_[&i] = r;
            return {};
        }
        bool from_b = in_place_b > in_place_a && b != mir::no_reg;
        reg start = from_b ? b : a;
        reg r = start == mir::no_reg ? vector_constant(std::array<u8, 16>{}) : copy(start);
        for (i64 n = 0; n < count; ++n) {
            i64 k = mask[static_cast<usize>(n)];
            if (k < 0 || k == n + (from_b ? count : 0)) {
                continue; // poison, or in place already
            }
            reg source = k < count ? a : b;
            if (source == mir::no_reg) {
                continue; // a lane of a poison operand: anything will do
            }
            emit(make_lanes(op::vinsel, bytes,
                            {use_def(r, 16), use(source, 16), imm(n), imm(k % count)}));
        }
        values_[&i] = r;
        return {};
    }

    // ---- Functions -------------------------------------------------------------------------

    std::expected<void, std::string> select_function(const lil::function& f) {
        out_.functions.push_back(std::make_unique<mir::function>(std::string(f.name())));
        fn_ = out_.functions.back().get();
        fn_->set_global(f.linkage() == lil::linkage::external);
        values_.clear();
        high_.clear();
        blocks_.clear();
        fused_branch_ = nullptr;
        trap_ = -1;

        for (const lil::basic_block& b : f.blocks()) {
            blocks_[&b] = fn_->add_block(b.name().empty() ? "bb" + std::to_string(blocks_.size())
                                                          : std::string(b.name()));
            for (const lil::block_param* p : b.params()) {
                if (auto r = check_type(p->ty()); !r) {
                    return r;
                }
                values_[p] = fresh_for(p->ty());
                if (is_wide(p->ty())) {
                    high_[p] = fresh();
                }
            }
        }

        block_ = blocks_.at(f.entry());
        const lil::data_layout& layout = module_.layout();
        va_gr_area_ = -1;
        va_vr_area_ = -1;
        if (f.signature()->is_variadic()) {
            save_argument_registers();
        }
        result_address_ = mir::no_reg;
        const lil::type* result = f.return_type();
        if (result->is_aggregate()) {
            if (auto r = check_type(result); !r) {
                return r;
            }
            if (place_result(result, layout).how == placement::kind::indirect) {
                result_address_ = copy(indirect_result);
            }
        }
        // Arguments arrive in registers, then in the caller's argument area above the saved
        // frame pointer and link register.
        argument_assigner assigner(layout);
        for (usize i = 0; i < f.args().size(); ++i) {
            const lil::argument* a = f.arg(i);
            const lil::type* t = a->ty();
            if (auto r = check_type(t); !r) {
                return r;
            }
            placement p = assigner.place(t);
            auto incoming = [&](u64 offset) { return static_cast<i64>(16 + offset); };
            if (t->is_aggregate()) {
                values_[a] = receive_aggregate(t, p, incoming(p.stack_offset));
                continue;
            }
            if (is_wide(t)) {
                reg lo = fresh();
                reg hi = fresh();
                if (p.how == placement::kind::registers) {
                    move(lo, p.regs[0]);
                    move(hi, p.regs[1]);
                } else {
                    emit(make(op::ldr, {def(lo), at(fp, incoming(p.stack_offset), 8)}));
                    emit(make(op::ldr, {def(hi), at(fp, incoming(p.stack_offset) + 8, 8)}));
                }
                values_[a] = lo;
                high_[a] = hi;
                continue;
            }
            reg v = fresh_for(t);
            u8 size = register_size(t);
            if (p.how == placement::kind::registers) {
                move(v, p.regs[0], size);
            } else {
                emit(make(op::ldr, {def(v, size), at(fp, incoming(p.stack_offset), size)}));
            }
            values_[a] = v;
        }
        // Where va_start finds the variadic arguments: after the named ones.
        va_named_gr_ = assigner.ngrn();
        va_named_vr_ = assigner.nsrn();
        va_named_stack_ = assigner.stack_bytes();

        // Blocks are selected in reverse post-order, so that each value is selected before its
        // uses; unreachable blocks follow in layout order. The machine blocks keep the layout
        // order.
        lil::dominator_tree dom(f);
        std::vector<const lil::basic_block*> order(dom.reverse_post_order().begin(),
                                                   dom.reverse_post_order().end());
        for (const lil::basic_block& b : f.blocks()) {
            if (!dom.reachable(&b)) {
                order.push_back(&b);
            }
        }
        for (const lil::basic_block* b : order) {
            block_ = blocks_.at(b);
            for (const lil::instruction& i : b->instructions()) {
                if (auto r = select(i); !r) {
                    return r;
                }
            }
        }
        return {};
    }

    /// An aggregate parameter: copied from its registers to a slot, or the address of its
    /// bytes on the stack or of the caller's copy.
    reg receive_aggregate(const lil::type* t, const placement& p, i64 stack_address) {
        switch (p.how) {
        case placement::kind::registers: {
            reg r = aggregate_slot(t);
            for (usize n = 0; n < p.regs.size(); ++n) {
                u8 size = p.sizes[n];
                reg part = fresh_part(p.regs[n], size);
                move(part, p.regs[n], size);
                emit(make(op::str, {use(part, size), at(r, p.offsets[n], size)}));
            }
            return r;
        }
        case placement::kind::stack: {
            reg r = fresh();
            add_offset(r, fp, stack_address);
            return r;
        }
        case placement::kind::indirect: {
            if (!p.address_on_stack) {
                return copy(p.regs[0]);
            }
            reg r = fresh();
            emit(make(op::ldr, {def(r), at(fp, stack_address, 8)}));
            return r;
        }
        }
        return mir::no_reg;
    }

    std::expected<void, std::string> select(const lil::instruction& i) {
        if (!i.ty()->is_void() && i.op() != lil::opcode::icmp && i.op() != lil::opcode::fcmp) {
            if (auto r = check_type(i.ty()); !r) {
                return r;
            }
        }
        if (involves_vector(i)) {
            switch (lil::category(i.op())) {
            case lil::opcode_category::memory:
            case lil::opcode_category::call:
            case lil::opcode_category::terminator:
                break; // whole vectors move like scalars
            default:
                return select_vector(i);
            }
        }
        if (involves_wide(i)) {
            return select_wide(i);
        }
        switch (lil::category(i.op())) {
        case lil::opcode_category::int_binary:
            return select_binary(i);
        case lil::opcode_category::int_compare:
            return select_compare(i);
        case lil::opcode_category::float_binary:
            return select_float_binary(i);
        case lil::opcode_category::float_unary: {
            auto a = value_reg(i.operand(0));
            if (!a) {
                return std::unexpected(a.error());
            }
            reg r = fresh_fpr();
            u8 size = float_size(i.ty());
            if (is_half(i.ty())) {
                // Only the sign bit changes, even for a NaN.
                reg w = fresh();
                emit(make(op::mov, {def(w, 4), use(*a, 4)}));
                emit(make(op::eor, {def(w, 4), use(w, 4), imm(0x8000)}));
                emit(make(op::mov, {def(r, 4), use(w, 4)}));
            } else {
                emit(make(op::fneg, {def(r, size), use(*a, size)}));
            }
            values_[&i] = r;
            return {};
        }
        case lil::opcode_category::float_compare:
            return select_float_compare(i);
        case lil::opcode_category::cast:
            return select_cast(i);
        case lil::opcode_category::select: {
            auto c = value_reg(i.operand(0));
            auto a = value_reg(i.operand(1));
            auto b = value_reg(i.operand(2));
            if (!c || !a || !b) {
                return fail(!c ? c.error() : !a ? a.error() : b.error());
            }
            emit(make(op::tst, {use(*c), imm(1)}));
            if (i.ty()->is_aggregate()) {
                reg r = fresh();
                emit(make_cond(op::csel, cond::ne, {def(r), use(*a), use(*b)}));
                values_[&i] = r;
            } else if (is_hw_float(i.ty())) {
                u8 size = std::max<u8>(float_size(i.ty()), 4); // halves move as singles
                reg r = fresh_fpr();
                emit(make_cond(op::fcsel, cond::ne, {def(r, size), use(*a, size), use(*b, size)}));
                values_[&i] = r;
            } else {
                reg r = fresh();
                emit(make_cond(op::csel, cond::ne, {def(r), use(*a), use(*b)}));
                values_[&i] = r;
            }
            return {};
        }
        case lil::opcode_category::freeze: {
            auto v = value_reg(i.operand(0));
            if (!v) {
                return std::unexpected(v.error());
            }
            values_[&i] = copy(*v);
            return {};
        }
        case lil::opcode_category::memory:
            return select_memory(i);
        case lil::opcode_category::call:
            return select_call(i);
        case lil::opcode_category::terminator:
            return select_terminator(i);
        default:
            return fail("the AArch64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' yet");
        }
    }

    /// A constant integer operand, sign-extended from its width (which keeps the low bits that
    /// matter), if it fits 64 bits.
    static std::optional<i64> constant_of(const lil::value* v) {
        if (v->kind() != lil::value_kind::constant_int) {
            return std::nullopt;
        }
        const apint& bits = static_cast<const lil::constant_int*>(v)->get();
        if (bits.width() > 64) {
            return std::nullopt;
        }
        return bits.sext_or_trunc(64).low_i64();
    }

    /// The compare that a br in the same block tests, when it can set the flags for the branch
    /// directly: the compare comes right before the br and has no other use.
    static bool fuses_into_branch(const lil::instruction& cmp) {
        const lil::basic_block* b = cmp.parent();
        const lil::instruction* term = b->terminator();
        if (term == nullptr || term->op() != lil::opcode::br || term->operand(0) != &cmp ||
            cmp.first_use()->next_use() != nullptr) {
            return false;
        }
        auto it = b->instructions().end();
        --it;
        --it;
        return &*it == &cmp;
    }

    std::expected<void, std::string> select_binary(const lil::instruction& i) {
        auto a = value_reg(i.operand(0));
        if (!a) {
            return std::unexpected(a.error());
        }
        u32 width = value_width(i.ty());
        std::optional<i64> k = constant_of(i.operand(1));
        reg r = fresh();
        switch (i.op()) {
        case lil::opcode::add:
        case lil::opcode::sub: {
            op o = i.op() == lil::opcode::add ? op::add : op::sub;
            if (k && (arithmetic_immediate(*k) || arithmetic_immediate(-*k))) {
                emit(make(o, {def(r), use(*a), imm(*k)}));
                break;
            }
            auto b = value_reg(i.operand(1));
            if (!b) {
                return std::unexpected(b.error());
            }
            emit(make(o, {def(r), use(*a), use(*b)}));
            break;
        }
        case lil::opcode::and_:
        case lil::opcode::or_:
        case lil::opcode::xor_: {
            op o = i.op() == lil::opcode::and_  ? op::and_
                   : i.op() == lil::opcode::or_ ? op::orr
                                                : op::eor;
            if (k && logical_immediate(static_cast<u64>(*k), 64)) {
                emit(make(o, {def(r), use(*a), imm(*k)}));
                break;
            }
            auto b = value_reg(i.operand(1));
            if (!b) {
                return std::unexpected(b.error());
            }
            emit(make(o, {def(r), use(*a), use(*b)}));
            break;
        }
        case lil::opcode::mul: {
            auto b = value_reg(i.operand(1));
            if (!b) {
                return std::unexpected(b.error());
            }
            emit(make(op::mul, {def(r), use(*a), use(*b)}));
            break;
        }
        case lil::opcode::shl:
        case lil::opcode::lshr:
        case lil::opcode::ashr: {
            op o = i.op() == lil::opcode::shl    ? op::lsl
                   : i.op() == lil::opcode::lshr ? op::lsr
                                                 : op::asr;
            reg source = *a;
            if (i.op() != lil::opcode::shl) {
                source = extend(*a, width, i.op() == lil::opcode::ashr);
            }
            // Amounts of the width or more give poison; any result will do.
            if (k && *k >= 0 && *k < 64) {
                emit(make(o, {def(r), use(source), imm(*k)}));
                break;
            }
            auto b = value_reg(i.operand(1));
            if (!b) {
                return std::unexpected(b.error());
            }
            emit(make(o, {def(r), use(source), use(*b)}));
            break;
        }
        case lil::opcode::udiv:
        case lil::opcode::urem:
        case lil::opcode::sdiv:
        case lil::opcode::srem: {
            auto b = value_reg(i.operand(1));
            if (!b) {
                return std::unexpected(b.error());
            }
            bool sign = i.op() == lil::opcode::sdiv || i.op() == lil::opcode::srem;
            reg x = extend(*a, width, sign);
            reg y = extend(*b, width, sign);
            // AArch64 division does not trap; LIL's division by zero and signed overflow
            // (the minimum divided by -1) do. A constant divisor needs fewer checks.
            const apint* divisor = i.operand(1)->kind() == lil::value_kind::constant_int
                                       ? &static_cast<const lil::constant_int*>(i.operand(1))->get()
                                       : nullptr;
            if (divisor == nullptr || divisor->is_zero()) {
                u32 ok = new_block("nonzero");
                emit(make(op::cbz, {use(y), operand::block_ref(trap_block())}));
                emit(make(op::b, {operand::block_ref(ok)}));
                block_ = ok;
            }
            if (sign && (divisor == nullptr || divisor->is_all_ones())) {
                u32 check = new_block("minimum");
                u32 ok = new_block("divide");
                emit(make(op::cmn, {use(y), imm(1)}));
                branch(cond::eq, check, ok);
                block_ = check;
                reg minimum = constant(~u64{0} << (width - 1));
                emit(make(op::cmp, {use(x), use(minimum)}));
                branch(cond::eq, trap_block(), ok);
                block_ = ok;
            }
            reg q = fresh();
            emit(make(sign ? op::sdiv : op::udiv, {def(q), use(x), use(y)}));
            if (i.op() == lil::opcode::udiv || i.op() == lil::opcode::sdiv) {
                values_[&i] = q;
                return {};
            }
            reg product = fresh();
            emit(make(op::mul, {def(product), use(q), use(y)}));
            emit(make(op::sub, {def(r), use(x), use(product)}));
            break;
        }
        default:
            return fail("unsupported integer operation");
        }
        values_[&i] = r;
        return {};
    }

    static cond condition(lil::int_predicate p) {
        switch (p) {
        case lil::int_predicate::eq:
            return cond::eq;
        case lil::int_predicate::ne:
            return cond::ne;
        case lil::int_predicate::ult:
            return cond::lo;
        case lil::int_predicate::ule:
            return cond::ls;
        case lil::int_predicate::ugt:
            return cond::hi;
        case lil::int_predicate::uge:
            return cond::hs;
        case lil::int_predicate::slt:
            return cond::lt;
        case lil::int_predicate::sle:
            return cond::le;
        case lil::int_predicate::sgt:
            return cond::gt;
        case lil::int_predicate::sge:
            return cond::ge;
        }
        return cond::eq;
    }

    /// Sets the flags for a branch fused into the compare, or the result register.
    void finish_compare(const lil::instruction& i, cond c) {
        if (fuses_into_branch(i)) {
            fused_branch_ = i.parent()->terminator();
            fused_condition_ = c;
            return;
        }
        reg r = fresh();
        emit(make_cond(op::cset, c, {def(r)}));
        values_[&i] = r;
    }

    std::expected<void, std::string> select_compare(const lil::instruction& i) {
        const lil::type* t = i.operand(0)->ty();
        if (auto r = check_type(t); !r) {
            return r;
        }
        lil::int_predicate p = i.int_pred();
        bool sign = p == lil::int_predicate::slt || p == lil::int_predicate::sle ||
                    p == lil::int_predicate::sgt || p == lil::int_predicate::sge;
        u32 width = value_width(t);
        auto a = value_reg(i.operand(0));
        if (!a) {
            return std::unexpected(a.error());
        }
        reg x = extend(*a, width, sign);
        // A constant compares as an immediate: its value extended the way x was.
        std::optional<i64> k;
        if (i.operand(1)->kind() == lil::value_kind::constant_int) {
            const apint& c = static_cast<const lil::constant_int*>(i.operand(1))->get();
            i64 ext = (sign ? c.sext_or_trunc(64) : c.zext_or_trunc(64)).low_i64();
            if (ext > -4096 && ext < 4096) {
                k = ext;
            }
        }
        if (k) {
            emit(make(op::cmp, {use(x), imm(*k)}));
        } else {
            auto b = value_reg(i.operand(1));
            if (!b) {
                return std::unexpected(b.error());
            }
            reg y = extend(*b, width, sign);
            emit(make(op::cmp, {use(x), use(y)}));
        }
        finish_compare(i, condition(p));
        return {};
    }

    std::expected<void, std::string> select_float_binary(const lil::instruction& i) {
        if (i.op() == lil::opcode::frem) {
            // codegen::lower_float_operations turns frem into calls first.
            return fail("the AArch64 backend does not support 'frem' yet");
        }
        auto a = value_reg(i.operand(0));
        auto b = value_reg(i.operand(1));
        if (!a || !b) {
            return fail(!a ? a.error() : b.error());
        }
        op o = i.op() == lil::opcode::fadd   ? op::fadd
               : i.op() == lil::opcode::fsub ? op::fsub
               : i.op() == lil::opcode::fmul ? op::fmul
                                             : op::fdiv;
        const lil::type* t = i.ty();
        if (is_half(t)) {
            // In single precision, then rounded once: single has more than twice the
            // precision of either half format plus two bits, so the result is the correctly
            // rounded one.
            reg x = widen_half(*a, t);
            reg y = widen_half(*b, t);
            reg wide = fresh_fpr();
            emit(make(o, {def(wide, 4), use(x, 4), use(y, 4)}));
            values_[&i] = narrow_single(wide, t);
            return {};
        }
        u8 size = float_size(t);
        reg r = fresh_fpr();
        emit(make(o, {def(r, size), use(*a, size), use(*b, size)}));
        values_[&i] = r;
        return {};
    }

    /// fcmp sets the flags; each predicate is one condition, or two (one and ueq) combined.
    std::expected<void, std::string> select_float_compare(const lil::instruction& i) {
        const lil::type* t = i.operand(0)->ty();
        if (auto r = check_type(t); !r) {
            return r;
        }
        auto a = value_reg(i.operand(0));
        auto b = value_reg(i.operand(1));
        if (!a || !b) {
            return fail(!a ? a.error() : b.error());
        }
        u8 size = float_size(t);
        if (is_half(t)) {
            // Widening is exact, so the comparison is the same.
            a = widen_half(*a, t);
            b = widen_half(*b, t);
            size = 4;
        }
        emit(make(op::fcmp, {use(*a, size), use(*b, size)}));
        using fp = lil::float_predicate;
        fp p = i.float_pred();
        if (p == fp::one || p == fp::ueq) {
            reg first = fresh();
            reg second = fresh();
            emit(make_cond(op::cset, p == fp::one ? cond::mi : cond::eq, {def(first)}));
            emit(make_cond(op::cset, p == fp::one ? cond::gt : cond::vs, {def(second)}));
            reg r = fresh();
            emit(make(op::orr, {def(r), use(first), use(second)}));
            values_[&i] = r;
            return {};
        }
        cond c = cond::eq;
        switch (p) {
        case fp::oeq:
            c = cond::eq;
            break;
        case fp::une:
            c = cond::ne;
            break;
        case fp::olt:
            c = cond::mi;
            break;
        case fp::ole:
            c = cond::ls;
            break;
        case fp::ogt:
            c = cond::gt;
            break;
        case fp::oge:
            c = cond::ge;
            break;
        case fp::ult:
            c = cond::lt;
            break;
        case fp::ule:
            c = cond::le;
            break;
        case fp::ugt:
            c = cond::hi;
            break;
        case fp::uge:
            c = cond::hs;
            break;
        case fp::ord:
            c = cond::vc;
            break;
        case fp::uno:
            c = cond::vs;
            break;
        default:
            break;
        }
        finish_compare(i, c);
        return {};
    }

    /// A half (f16 or bf16, of type t) widened to single precision, which is exact.
    reg widen_half(reg h, const lil::type* t) {
        reg r = fresh_fpr();
        if (is_bf16(t)) {
            // bf16 is the top half of a single.
            reg w = fresh();
            emit(make(op::mov, {def(w, 4), use(h, 4)}));
            emit(make(op::lsl, {def(w, 4), use(w, 4), imm(16)}));
            emit(make(op::mov, {def(r, 4), use(w, 4)}));
        } else {
            emit(make(op::fcvt, {def(r, 4), use(h, 2)}));
        }
        return r;
    }

    /// A single rounded to the half type t, to nearest with ties to even.
    reg narrow_single(reg s, const lil::type* t) {
        reg r = fresh_fpr();
        if (!is_bf16(t)) {
            emit(make(op::fcvt, {def(r, 2), use(s, 4)}));
            return r;
        }
        // bf16: add 0x7fff plus the lowest kept bit, then keep the top 16 bits. A NaN keeps
        // its top bits and becomes quiet instead.
        reg w = fresh();
        emit(make(op::mov, {def(w, 4), use(s, 4)}));
        reg lsb = fresh();
        emit(make(op::ubfx, {def(lsb, 4), use(w, 4), imm(16), imm(1)}));
        reg bias = constant(0x7fff);
        reg sum = fresh();
        emit(make(op::add, {def(sum, 4), use(w, 4), use(lsb, 4)}));
        emit(make(op::add, {def(sum, 4), use(sum, 4), use(bias, 4)}));
        reg rounded = fresh();
        emit(make(op::lsr, {def(rounded, 4), use(sum, 4), imm(16)}));
        reg top = fresh();
        emit(make(op::lsr, {def(top, 4), use(w, 4), imm(16)}));
        reg quiet = fresh();
        emit(make(op::orr, {def(quiet, 4), use(top, 4), imm(0x40)}));
        emit(make(op::fcmp, {use(s, 4), use(s, 4)}));
        reg bits = fresh();
        emit(make_cond(op::csel, cond::vs, {def(bits, 4), use(quiet, 4), use(rounded, 4)}));
        emit(make(op::mov, {def(r, 4), use(bits, 4)}));
        return r;
    }

    /// A float of type from converted to type to (fpext or fptrunc), rounded once.
    reg convert_float(reg v, const lil::type* from, const lil::type* to) {
        u8 from_size = float_size(from);
        u8 to_size = float_size(to);
        if (is_bf16(from)) {
            reg s = widen_half(v, from);
            if (to_size == 4) {
                return s;
            }
            reg r = fresh_fpr();
            emit(make(op::fcvt, {def(r, to_size), use(s, 4)}));
            return r;
        }
        if (is_bf16(to)) {
            reg s = v;
            if (from_size == 8) {
                // Rounding to odd keeps the second rounding from going the wrong way.
                s = fresh_fpr();
                emit(make(op::fcvtxn, {def(s, 4), use(v, 8)}));
            } else if (from_size == 2) {
                s = widen_half(v, from);
            }
            return narrow_single(s, to);
        }
        // f16, f32 and f64 convert directly.
        reg r = fresh_fpr();
        emit(make(op::fcvt, {def(r, to_size), use(v, from_size)}));
        return r;
    }

    /// A 64-bit integer (sign says how to read it) as a single from which rounding to a half
    /// is correct: exact up to 24 significant bits, and otherwise the top 24 bits with the
    /// lowest one set when any bit below them is (a sticky bit), scaled back by a power of 2.
    reg int_to_single_sticky(reg x, bool sign) {
        reg magnitude = x;
        reg negative = mir::no_reg;
        if (sign) {
            negative = fresh();
            emit(make(op::cmp, {use(x), imm(0)}));
            emit(make_cond(op::cset, cond::lt, {def(negative)}));
            reg flipped = fresh();
            emit(make(op::neg, {def(flipped), use(x)}));
            magnitude = select_if(cond::lt, flipped, x);
        }
        // shift = max(0, 40 - clz): the bits below the top 24.
        reg zeros = fresh();
        emit(make(op::clz, {def(zeros), use(magnitude)}));
        reg forty = constant(40);
        reg diff = fresh();
        emit(make(op::subs, {def(diff), use(forty), use(zeros)}));
        reg shift = select_if(cond::gt, diff, constant(0));
        reg kept = fresh();
        emit(make(op::lsr, {def(kept), use(magnitude), use(shift)}));
        reg one = constant(1);
        reg mask = fresh();
        emit(make(op::lsl, {def(mask), use(one), use(shift)}));
        emit(make(op::sub, {def(mask), use(mask), imm(1)}));
        reg rest = fresh();
        emit(make(op::and_, {def(rest), use(magnitude), use(mask)}));
        emit(make(op::cmp, {use(rest), imm(0)}));
        reg sticky = fresh();
        emit(make_cond(op::cset, cond::ne, {def(sticky)}));
        emit(make(op::orr, {def(kept), use(kept), use(sticky)}));
        reg value = fresh_fpr();
        emit(make(op::ucvtf, {def(value, 4), use(kept)}));
        // Times 2^shift: a single with exponent field 127 + shift.
        reg exponent = fresh();
        emit(make(op::add, {def(exponent), use(shift), imm(127)}));
        emit(make(op::lsl, {def(exponent, 4), use(exponent, 4), imm(23)}));
        reg scale = fresh_fpr();
        emit(make(op::mov, {def(scale, 4), use(exponent, 4)}));
        reg r = fresh_fpr();
        emit(make(op::fmul, {def(r, 4), use(value, 4), use(scale, 4)}));
        if (sign) {
            reg negated = fresh_fpr();
            emit(make(op::fneg, {def(negated, 4), use(r, 4)}));
            emit(make(op::cmp, {use(negative), imm(0)}));
            reg out = fresh_fpr();
            emit(make_cond(op::fcsel, cond::ne, {def(out, 4), use(negated, 4), use(r, 4)}));
            return out;
        }
        return r;
    }

    std::expected<void, std::string> select_cast(const lil::instruction& i) {
        const lil::type* from = i.operand(0)->ty();
        const lil::type* to = i.ty();
        if (auto r = check_type(from); !r) {
            return r;
        }
        auto v = value_reg(i.operand(0));
        if (!v) {
            return std::unexpected(v.error());
        }
        switch (i.op()) {
        case lil::opcode::trunc:
        case lil::opcode::ptrtoint:
            values_[&i] = copy(*v);
            return {};
        case lil::opcode::bitcast: {
            // Between floats and integers the bits change register class.
            reg r = fresh_for(to);
            u32 width = value_width(to);
            reg src = *v;
            if (width == 16 && is_hw_float(to) && !is_hw_float(from)) {
                src = extend(src, 16, false); // zeros above the half
            }
            u8 size = width <= 32 && (is_hw_float(to) || is_hw_float(from)) ? 4 : 8;
            move(r, src, size);
            values_[&i] = r;
            return {};
        }
        case lil::opcode::zext:
        case lil::opcode::inttoptr:
            values_[&i] = copy(extend(*v, value_width(from), false));
            return {};
        case lil::opcode::sext:
            values_[&i] = copy(extend(*v, value_width(from), true));
            return {};
        case lil::opcode::fpext:
        case lil::opcode::fptrunc:
            values_[&i] = convert_float(*v, from, to);
            return {};
        case lil::opcode::sitofp:
        case lil::opcode::uitofp: {
            bool sign = i.op() == lil::opcode::sitofp;
            reg x = extend(*v, value_width(from), sign);
            if (is_half(to)) {
                values_[&i] = narrow_single(int_to_single_sticky(x, sign), to);
                return {};
            }
            reg r = fresh_fpr();
            emit(make(sign ? op::scvtf : op::ucvtf, {def(r, float_size(to)), use(x)}));
            values_[&i] = r;
            return {};
        }
        case lil::opcode::fptosi:
        case lil::opcode::fptoui: {
            // In-range results fit the 64-bit conversion; others are poison.
            reg f = *v;
            u8 size = float_size(from);
            if (is_half(from)) {
                f = widen_half(f, from);
                size = 4;
            }
            reg r = fresh();
            emit(make(i.op() == lil::opcode::fptosi ? op::fcvtzs : op::fcvtzu,
                      {def(r), use(f, size)}));
            values_[&i] = r;
            return {};
        }
        default:
            return fail("the AArch64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' yet");
        }
    }

    std::expected<void, std::string> select_memory(const lil::instruction& i) {
        const lil::data_layout& layout = module_.layout();
        switch (i.op()) {
        case lil::opcode::alloca: {
            u64 align = std::max(i.align(), layout.alignment(i.aux_type()));
            i32 frame =
                fn_->add_frame_object(std::max<u64>(layout.alloc_size(i.aux_type()), 1), align);
            mir::memory m;
            m.frame = frame;
            reg r = fresh();
            emit(make(op::addr, {def(r), operand::mem_ref(m, 8)}));
            values_[&i] = r;
            return {};
        }
        case lil::opcode::load: {
            auto p = value_reg(i.operand(0));
            if (!p) {
                return std::unexpected(p.error());
            }
            if (i.ty()->is_aggregate()) {
                reg r = aggregate_slot(i.ty());
                copy_bytes(r, 0, *p, 0, layout.alloc_size(i.ty()));
                values_[&i] = r;
                return {};
            }
            if (is_q(i.ty())) {
                reg r = fresh_vector();
                emit(make(op::ldr, {def(r, 16), at(*p, 0, 16)}));
                values_[&i] = r;
                return {};
            }
            auto size = static_cast<u8>(layout.store_size(i.ty()));
            if (is_hw_float(i.ty())) {
                reg r = fresh_fpr();
                emit(make(op::ldr, {def(r, size), at(*p, 0, size)}));
                values_[&i] = r;
                return {};
            }
            values_[&i] = load_bytes(*p, 0, size);
            return {};
        }
        case lil::opcode::store: {
            const lil::type* t = i.operand(0)->ty();
            if (auto r = check_type(t); !r) {
                return r;
            }
            auto v = value_reg(i.operand(0));
            auto p = value_reg(i.operand(1));
            if (!v || !p) {
                return fail(!v ? v.error() : p.error());
            }
            if (t->is_aggregate()) {
                copy_bytes(*p, 0, *v, 0, layout.alloc_size(t));
                return {};
            }
            if (is_q(t)) {
                emit(make(op::str, {use(*v, 16), at(*p, 0, 16)}));
                return {};
            }
            auto size = static_cast<u8>(layout.store_size(t));
            if (is_hw_float(t)) {
                emit(make(op::str, {use(*v, size), at(*p, 0, size)}));
                return {};
            }
            // Memory gets the value zero-extended to whole bytes.
            reg x = *v;
            if (value_width(t) < 8u * size) {
                x = extend(*v, value_width(t), false);
            }
            store_bytes(*p, 0, size, x);
            return {};
        }
        case lil::opcode::ptradd: {
            auto p = value_reg(i.operand(0));
            if (!p) {
                return std::unexpected(p.error());
            }
            reg r = fresh();
            if (auto k = constant_of(i.operand(1))) {
                add_offset(r, *p, *k);
                values_[&i] = r;
                return {};
            }
            auto offset = value_reg(i.operand(1));
            if (!offset) {
                return std::unexpected(offset.error());
            }
            emit(make(op::add, {def(r), use(*p), use(*offset)}));
            values_[&i] = r;
            return {};
        }
        default:
            return fail("unsupported memory operation");
        }
    }

    // ---- Variadic functions ------------------------------------------------------------------

    /// The register save areas of a variadic function: x0 to x7 (64 bytes) and q0 to q7 (128
    /// bytes), stored on entry for va_start and the va_arg code to read.
    void save_argument_registers() {
        va_gr_area_ = fn_->add_frame_object(64, 16);
        va_vr_area_ = fn_->add_frame_object(128, 16);
        for (usize n = 0; n < 8; ++n) {
            mir::memory m;
            m.frame = va_gr_area_;
            m.disp = static_cast<i32>(8 * n);
            emit(make(op::str, {use(argument_registers[n]), operand::mem_ref(m, 8)}));
        }
        for (usize n = 0; n < 8; ++n) {
            mir::memory m;
            m.frame = va_vr_area_;
            m.disp = static_cast<i32>(16 * n);
            emit(make(op::str, {use(float_argument_registers[n], 16), operand::mem_ref(m, 16)}));
        }
    }

    /// va_start: fills the AAPCS64 va_list { void* stack; void* gr_top; void* vr_top;
    /// i32 gr_offs; i32 vr_offs; } at the argument's address.
    std::expected<void, std::string> select_va_start(const lil::instruction& i) {
        if (va_gr_area_ < 0) {
            return fail("va_start outside a variadic function");
        }
        auto list = value_reg(i.call_arg(0));
        if (!list) {
            return std::unexpected(list.error());
        }
        reg stack = fresh();
        add_offset(stack, fp, static_cast<i64>(16 + va_named_stack_));
        emit(make(op::str, {use(stack), mem(*list, 0, 8)}));
        mir::memory gr;
        gr.frame = va_gr_area_;
        gr.disp = 64;
        reg gr_top = fresh();
        emit(make(op::addr, {def(gr_top), operand::mem_ref(gr, 8)}));
        emit(make(op::str, {use(gr_top), mem(*list, 8, 8)}));
        mir::memory vr;
        vr.frame = va_vr_area_;
        vr.disp = 128;
        reg vr_top = fresh();
        emit(make(op::addr, {def(vr_top), operand::mem_ref(vr, 8)}));
        emit(make(op::str, {use(vr_top), mem(*list, 16, 8)}));
        reg gr_offs = constant(static_cast<u64>(-8 * static_cast<i64>(8 - va_named_gr_)));
        emit(make(op::str, {use(gr_offs, 4), mem(*list, 24, 4)}));
        reg vr_offs = constant(static_cast<u64>(-16 * static_cast<i64>(8 - va_named_vr_)));
        emit(make(op::str, {use(vr_offs, 4), mem(*list, 28, 4)}));
        return {};
    }

    // ---- Calls -------------------------------------------------------------------------------

    /// The registers a call may change: every caller-saved one. Of v8 to v15 only the low
    /// 64 bits survive, which is all the backend keeps in them.
    static std::vector<reg> call_clobbers() {
        std::vector<reg> r;
        for (u8 n = 0; n <= 18; ++n) {
            r.push_back(x(n));
        }
        r.push_back(lr);
        for (u8 n = 0; n < 32; ++n) {
            if (n < 8 || n > 15) {
                r.push_back(v(n));
            }
        }
        return r;
    }

    std::expected<void, std::string> select_call(const lil::instruction& i) {
        if (i.callee()->kind() == lil::value_kind::function) {
            std::string_view name = i.callee()->name();
            if (name == lil::va_start_name) {
                return select_va_start(i);
            }
            if (name == lil::cpuid_name || name == lil::xgetbv_name) {
                return fail("the AArch64 backend does not support x86 CPU identification");
            }
            if (name == lil::aarch64_id_reg_name) {
                static constexpr i64 registers[] = {id_aa64isar0_el1, id_aa64isar1_el1,
                                                    id_aa64pfr0_el1};
                u64 which = static_cast<const lil::constant_int*>(i.call_arg(0))->get().low_u64();
                reg r = fresh();
                emit(make(op::mrs, {def(r), imm(registers[which])}));
                values_[&i] = r;
                return {};
            }
            if (name == lil::cpu_at_least_name) {
                // x86-64 microarchitecture levels: none of them describes an AArch64 CPU.
                values_[&i] = constant(0);
                return {};
            }
        }
        const lil::data_layout& layout = module_.layout();
        struct argument {
            const lil::type* type;
            reg value;
            reg high; ///< The high half of a wide integer, or none.
            placement where;
        };
        std::vector<argument> args;
        argument_assigner assigner(layout);
        for (usize a = 0; a < i.call_arg_count(); ++a) {
            const lil::type* t = i.call_arg(a)->ty();
            if (auto r = check_type(t); !r) {
                return r;
            }
            argument arg{t, mir::no_reg, mir::no_reg, {}};
            if (is_wide(t)) {
                auto w = wide(i.call_arg(a));
                if (!w) {
                    return std::unexpected(w.error());
                }
                arg.value = (*w)[0];
                arg.high = (*w)[1];
            } else {
                auto v = value_reg(i.call_arg(a));
                if (!v) {
                    return std::unexpected(v.error());
                }
                arg.value = *v;
            }
            arg.where = assigner.place(t);
            args.push_back(arg);
        }
        std::optional<reg> target;
        const lil::value* callee = i.callee();
        if (callee->kind() != lil::value_kind::function) {
            auto v = value_reg(callee);
            if (!v) {
                return std::unexpected(v.error());
            }
            target = *v;
        }
        mir::instr call = target ? make(op::blr, {use(*target)})
                                 : make(op::bl, {operand::symbol_ref(out_.symbol(callee->name()))});

        // Memory first: stack arguments, and the copies that aggregates passed by reference
        // point to. Then the registers, which nothing may change before the call.
        std::vector<std::pair<reg, reg>> register_moves; // (physical, value)
        std::vector<std::pair<reg, u8>> register_sizes;
        auto to_register = [&](reg phys, reg value, u8 size) {
            register_moves.emplace_back(phys, value);
            register_sizes.emplace_back(phys, size);
        };
        for (const argument& a : args) {
            const placement& p = a.where;
            auto stack_at = [&](u64 offset) { return static_cast<i64>(p.stack_offset + offset); };
            if (a.type->is_aggregate()) {
                u64 size = layout.alloc_size(a.type);
                switch (p.how) {
                case placement::kind::registers:
                    for (usize n = 0; n < p.regs.size(); ++n) {
                        u8 part_size = p.sizes[n];
                        reg part = fresh_part(p.regs[n], part_size);
                        emit(make(op::ldr,
                                  {def(part, part_size), at(a.value, p.offsets[n], part_size)}));
                        to_register(p.regs[n], part, part_size);
                    }
                    break;
                case placement::kind::stack:
                    copy_bytes(sp, stack_at(0), a.value, 0, round_up(size, 8));
                    break;
                case placement::kind::indirect: {
                    reg c = aggregate_slot(a.type);
                    copy_bytes(c, 0, a.value, 0, size);
                    if (p.address_on_stack) {
                        emit(make(op::str, {use(c), at(sp, stack_at(0), 8)}));
                    } else {
                        to_register(p.regs[0], c, 8);
                    }
                    break;
                }
                }
                continue;
            }
            if (a.high != mir::no_reg) {
                if (p.how == placement::kind::registers) {
                    to_register(p.regs[0], a.value, 8);
                    to_register(p.regs[1], a.high, 8);
                } else {
                    emit(make(op::str, {use(a.value), at(sp, stack_at(0), 8)}));
                    emit(make(op::str, {use(a.high), at(sp, stack_at(8), 8)}));
                }
                continue;
            }
            u8 size = register_size(a.type);
            if (p.how == placement::kind::registers) {
                to_register(p.regs[0], a.value, size);
            } else {
                emit(make(op::str, {use(a.value, size), at(sp, stack_at(0), size)}));
            }
        }
        fn_->reserve_outgoing_args(round_up(assigner.stack_bytes(), 16));
        reg result_address = mir::no_reg;
        placement result_place;
        if (!i.ty()->is_void()) {
            result_place = place_result(i.ty(), layout);
            if (i.ty()->is_aggregate()) {
                result_address = aggregate_slot(i.ty());
                if (result_place.how == placement::kind::indirect) {
                    to_register(indirect_result, result_address, 8);
                }
            }
        }
        for (usize n = 0; n < register_moves.size(); ++n) {
            auto [phys, value] = register_moves[n];
            move(phys, value, register_sizes[n].second);
            call.implicit_uses.push_back(phys);
        }
        call.implicit_defs = call_clobbers();
        emit(std::move(call));
        if (i.ty()->is_void()) {
            return {};
        }
        if (result_address != mir::no_reg) {
            if (result_place.how == placement::kind::registers) {
                for (usize n = 0; n < result_place.regs.size(); ++n) {
                    u8 size = result_place.sizes[n];
                    reg part = fresh_part(result_place.regs[n], size);
                    move(part, result_place.regs[n], size);
                    emit(make(op::str, {use(part, size),
                                        at(result_address, result_place.offsets[n], size)}));
                }
            }
            values_[&i] = result_address;
        } else if (is_q(i.ty())) {
            reg r = fresh_vector();
            move(r, v(0), 16);
            values_[&i] = r;
        } else if (is_hw_float(i.ty())) {
            reg r = fresh_fpr();
            move(r, v(0), float_size(i.ty()));
            values_[&i] = r;
        } else if (is_wide(i.ty())) {
            values_[&i] = copy(x(0));
            high_[&i] = copy(x(1));
        } else {
            values_[&i] = copy(x(0));
        }
        return {};
    }

    // ---- Control flow ------------------------------------------------------------------------

    /// Emits the block argument copies for an edge and a jump to its destination.
    std::expected<void, std::string> edge(const lil::instruction& i, usize target) {
        const lil::basic_block* dest = i.target(target);
        std::vector<std::pair<reg, reg>> temporaries; // (destination, copy of the value)
        usize p = 0;
        for (const lil::use& arg : i.target_args(target)) {
            const lil::block_param* param = dest->param(p++);
            if (is_wide(param->ty())) {
                auto w = wide(arg.get());
                if (!w) {
                    return std::unexpected(w.error());
                }
                temporaries.emplace_back(values_.at(param), copy((*w)[0]));
                temporaries.emplace_back(high_.at(param), copy((*w)[1]));
                continue;
            }
            auto val = value_reg(arg.get());
            if (!val) {
                return std::unexpected(val.error());
            }
            temporaries.emplace_back(values_.at(param), copy(*val)); // parallel copy
        }
        for (const auto& [destination, value] : temporaries) {
            move(destination, value);
        }
        emit(make(op::b, {operand::block_ref(blocks_.at(dest))}));
        return {};
    }

    /// A block that performs one edge, for conditional branches that pass arguments.
    std::expected<u32, std::string> edge_block(const lil::instruction& i, usize target) {
        if (i.target_args(target).empty()) {
            return blocks_.at(i.target(target));
        }
        u32 saved = block_;
        block_ = fn_->add_block(fn_->blocks()[saved].name + ".to." +
                                fn_->blocks()[blocks_.at(i.target(target))].name);
        u32 created = block_;
        auto r = edge(i, target);
        block_ = saved;
        if (!r) {
            return std::unexpected(r.error());
        }
        return created;
    }

    std::expected<void, std::string> select_ret(const lil::instruction& i) {
        mir::instr ret = make(op::ret, {});
        if (i.operand_count() == 0) {
            emit(std::move(ret));
            return {};
        }
        const lil::type* t = i.operand(0)->ty();
        if (is_wide(t)) {
            auto w = wide(i.operand(0));
            if (!w) {
                return std::unexpected(w.error());
            }
            move(x(0), (*w)[0]);
            move(x(1), (*w)[1]);
            ret.implicit_uses = {x(0), x(1)};
            emit(std::move(ret));
            return {};
        }
        auto val = value_reg(i.operand(0));
        if (!val) {
            return std::unexpected(val.error());
        }
        if (t->is_aggregate()) {
            const lil::data_layout& layout = module_.layout();
            placement p = place_result(t, layout);
            if (p.how == placement::kind::indirect) {
                copy_bytes(result_address_, 0, *val, 0, layout.alloc_size(t));
            } else {
                for (usize n = 0; n < p.regs.size(); ++n) {
                    reg part = fresh_part(p.regs[n], p.sizes[n]);
                    emit(
                        make(op::ldr, {def(part, p.sizes[n]), at(*val, p.offsets[n], p.sizes[n])}));
                    move(p.regs[n], part, p.sizes[n]);
                    ret.implicit_uses.push_back(p.regs[n]);
                }
            }
        } else if (is_hw_float(t) || is_q(t)) {
            move(v(0), *val, register_size(t));
            ret.implicit_uses.push_back(v(0));
        } else {
            move(x(0), *val);
            ret.implicit_uses.push_back(x(0));
        }
        emit(std::move(ret));
        return {};
    }

    std::expected<void, std::string> select_terminator(const lil::instruction& i) {
        switch (i.op()) {
        case lil::opcode::ret:
            return select_ret(i);
        case lil::opcode::jmp:
            return edge(i, 0);
        case lil::opcode::br: {
            auto if_true = edge_block(i, 0);
            auto if_false = edge_block(i, 1);
            if (!if_true || !if_false) {
                return fail(!if_true ? if_true.error() : if_false.error());
            }
            cond c = cond::ne;
            if (fused_branch_ == &i) {
                c = fused_condition_; // the compare right before set the flags
                fused_branch_ = nullptr;
            } else {
                auto val = value_reg(i.operand(0));
                if (!val) {
                    return std::unexpected(val.error());
                }
                emit(make(op::tst, {use(*val), imm(1)}));
            }
            branch(c, *if_true, *if_false);
            return {};
        }
        case lil::opcode::switch_: {
            const lil::type* t = i.operand(0)->ty();
            if (auto r = check_type(t); !r) {
                return r;
            }
            std::vector<u32> targets;
            for (usize c = 0; c <= i.case_count(); ++c) {
                auto b = edge_block(i, c);
                if (!b) {
                    return std::unexpected(b.error());
                }
                targets.push_back(*b);
            }
            if (is_wide(t)) {
                auto w = wide(i.operand(0));
                if (!w) {
                    return std::unexpected(w.error());
                }
                pair value = extended(*w, t->integer_width(), false);
                for (usize c = 0; c < i.case_count(); ++c) {
                    apint k = i.case_value(c)->get().zext_or_trunc(128);
                    compare_equal(value, {constant(k.low_u64()), constant(k.lshr(64).low_u64())});
                    next_case(targets[c + 1]);
                }
            } else {
                auto val = value_reg(i.operand(0));
                if (!val) {
                    return std::unexpected(val.error());
                }
                reg value = extend(*val, value_width(t), false);
                for (usize c = 0; c < i.case_count(); ++c) {
                    auto k = static_cast<i64>(i.case_value(c)->get().zext_or_trunc(64).low_u64());
                    if (k >= 0 && k < 4096) {
                        emit(make(op::cmp, {use(value), imm(k)}));
                    } else {
                        emit(make(op::cmp, {use(value), use(constant(static_cast<u64>(k)))}));
                    }
                    next_case(targets[c + 1]);
                }
            }
            emit(make(op::b, {operand::block_ref(targets[0])}));
            return {};
        }
        case lil::opcode::unreachable:
        case lil::opcode::trap:
            emit(make(op::brk, {imm(1000)}));
            return {};
        default:
            return fail("unsupported terminator");
        }
    }

    /// After a compare of a switch: to the case's block when equal, else on to the next test.
    void next_case(u32 target) {
        u32 next = new_block("case");
        branch(cond::eq, target, next);
        block_ = next;
    }

    // ---- Wide integers ---------------------------------------------------------------------
    //
    // Integers of 65 to 128 bits live in two virtual registers, the low and the high 64 bits.
    // As with narrow values, the bits of the high half above the value's width are undefined.

    using pair = std::array<reg, 2>;

    static bool involves_wide(const lil::instruction& i) {
        lil::opcode_category c = lil::category(i.op());
        if (c == lil::opcode_category::call || c == lil::opcode_category::terminator) {
            return false;
        }
        if (!i.ty()->is_void() && is_wide(i.ty())) {
            return true;
        }
        for (usize n = 0; n < i.operand_count(); ++n) {
            if (is_wide(i.operand(n)->ty())) {
                return true;
            }
        }
        return false;
    }

    /// The two halves of a wide value. Constants are materialized into new registers.
    std::expected<pair, std::string> wide(const lil::value* val) {
        switch (val->kind()) {
        case lil::value_kind::constant_int: {
            apint k = static_cast<const lil::constant_int*>(val)->get().zext_or_trunc(128);
            return pair{constant(k.low_u64()), constant(k.lshr(64).low_u64())};
        }
        case lil::value_kind::constant_poison:
            return pair{constant(0), constant(0)};
        default: {
            auto lo = values_.find(val);
            auto hi = high_.find(val);
            if (lo == values_.end() || hi == high_.end()) {
                return fail("value used before it was selected");
            }
            return pair{lo->second, hi->second};
        }
        }
    }

    /// v with the high half zero- or sign-extended from the value's width.
    pair extended(pair val, u32 width, bool sign) {
        return {val[0], extend(val[1], width - 64, sign)};
    }

    void define(const lil::instruction& i, pair val) {
        values_[&i] = val[0];
        high_[&i] = val[1];
    }

    reg binary(op o, reg a, reg b) {
        reg r = fresh();
        emit(make(o, {def(r), use(a), use(b)}));
        return r;
    }
    reg shifted(op o, reg a, i64 amount) {
        reg r = fresh();
        emit(make(o, {def(r), use(a), imm(amount)}));
        return r;
    }
    reg select_if(cond c, reg a, reg b) {
        reg r = fresh();
        emit(make_cond(op::csel, c, {def(r), use(a), use(b)}));
        return r;
    }

    /// Sets Z when a and b are equal.
    void compare_equal(pair a, pair b) {
        reg any = binary(op::orr, binary(op::eor, a[0], b[0]), binary(op::eor, a[1], b[1]));
        emit(make(op::cmp, {use(any), imm(0)}));
    }

    /// (v ^ mask) - mask: negates v when mask is all ones, and leaves it when mask is zero.
    pair conditional_negate(pair val, reg mask) {
        reg lo = binary(op::eor, val[0], mask);
        reg hi = binary(op::eor, val[1], mask);
        reg rlo = fresh();
        reg rhi = fresh();
        emit(make(op::subs, {def(rlo), use(lo), use(mask)}));
        emit(make(op::sbc, {def(rhi), use(hi), use(mask)}));
        return {rlo, rhi};
    }

    std::expected<void, std::string> select_wide(const lil::instruction& i) {
        switch (lil::category(i.op())) {
        case lil::opcode_category::int_binary:
            return select_wide_binary(i);
        case lil::opcode_category::int_compare:
            return select_wide_compare(i);
        case lil::opcode_category::cast:
            return select_wide_cast(i);
        case lil::opcode_category::select: {
            auto c = value_reg(i.operand(0));
            auto a = wide(i.operand(1));
            auto b = wide(i.operand(2));
            if (!c || !a || !b) {
                return fail(!c ? c.error() : !a ? a.error() : b.error());
            }
            emit(make(op::tst, {use(*c), imm(1)}));
            define(i,
                   {select_if(cond::ne, (*a)[0], (*b)[0]), select_if(cond::ne, (*a)[1], (*b)[1])});
            return {};
        }
        case lil::opcode_category::freeze: {
            auto val = wide(i.operand(0));
            if (!val) {
                return std::unexpected(val.error());
            }
            define(i, {copy((*val)[0]), copy((*val)[1])});
            return {};
        }
        case lil::opcode_category::memory:
            return select_wide_memory(i);
        default:
            return fail("the AArch64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' on " + i.ty()->to_string() +
                        " values yet");
        }
    }

    std::expected<void, std::string> select_wide_binary(const lil::instruction& i) {
        auto a = wide(i.operand(0));
        auto b = wide(i.operand(1));
        if (!a || !b) {
            return fail(!a ? a.error() : b.error());
        }
        u32 width = i.ty()->integer_width();
        switch (i.op()) {
        case lil::opcode::add:
        case lil::opcode::sub: {
            bool add = i.op() == lil::opcode::add;
            reg lo = fresh();
            reg hi = fresh();
            emit(make(add ? op::adds : op::subs, {def(lo), use((*a)[0]), use((*b)[0])}));
            emit(make(add ? op::adc : op::sbc, {def(hi), use((*a)[1]), use((*b)[1])}));
            define(i, {lo, hi});
            return {};
        }
        case lil::opcode::and_:
        case lil::opcode::or_:
        case lil::opcode::xor_: {
            op o = i.op() == lil::opcode::and_  ? op::and_
                   : i.op() == lil::opcode::or_ ? op::orr
                                                : op::eor;
            define(i, {binary(o, (*a)[0], (*b)[0]), binary(o, (*a)[1], (*b)[1])});
            return {};
        }
        case lil::opcode::mul: {
            // lo(a) * lo(b) gives 128 bits; the cross products add to the high half.
            reg lo = binary(op::mul, (*a)[0], (*b)[0]);
            reg hi = binary(op::umulh, (*a)[0], (*b)[0]);
            hi = binary(op::add, hi, binary(op::mul, (*a)[0], (*b)[1]));
            hi = binary(op::add, hi, binary(op::mul, (*a)[1], (*b)[0]));
            define(i, {lo, hi});
            return {};
        }
        case lil::opcode::shl:
        case lil::opcode::lshr:
        case lil::opcode::ashr: {
            // Shift both halves by the amount mod 64, carrying bits across with (x >> 1) >>
            // (63 - n) (which is right for n = 0 too), then move one half into the other when
            // the amount is 64 or more. Amounts of the width or more are poison.
            bool left = i.op() == lil::opcode::shl;
            bool sign = i.op() == lil::opcode::ashr;
            pair val = left ? *a : extended(*a, width, sign);
            reg n = (*b)[0];
            reg inverse = fresh();
            emit(make(op::mvn, {def(inverse), use(n)})); // 63 - n, mod 64
            if (left) {
                reg lo = binary(op::lsl, val[0], n);
                reg carried = binary(op::lsr, shifted(op::lsr, val[0], 1), inverse);
                reg hi = binary(op::orr, binary(op::lsl, val[1], n), carried);
                emit(make(op::tst, {use(n), imm(64)}));
                define(i, {select_if(cond::ne, zr, lo), select_if(cond::ne, lo, hi)});
                return {};
            }
            op right = sign ? op::asr : op::lsr;
            reg hi = binary(right, val[1], n);
            reg carried = binary(op::lsl, shifted(op::lsl, val[1], 1), inverse);
            reg lo = binary(op::orr, binary(op::lsr, val[0], n), carried);
            reg fill = sign ? shifted(op::asr, val[1], 63) : zr;
            emit(make(op::tst, {use(n), imm(64)}));
            define(i, {select_if(cond::ne, hi, lo), select_if(cond::ne, fill, hi)});
            return {};
        }
        case lil::opcode::udiv:
        case lil::opcode::urem:
        case lil::opcode::sdiv:
        case lil::opcode::srem:
            return select_wide_division(i, *a, *b);
        default:
            return fail("unsupported integer operation");
        }
    }

    /// Division by shift and subtract, one quotient bit per step, as there is no 128-bit divide.
    std::expected<void, std::string> select_wide_division(const lil::instruction& i, pair a,
                                                          pair b) {
        u32 width = i.ty()->integer_width();
        bool sign = i.op() == lil::opcode::sdiv || i.op() == lil::opcode::srem;
        bool remainder = i.op() == lil::opcode::urem || i.op() == lil::opcode::srem;
        pair x = extended(a, width, sign);
        pair y = extended(b, width, sign);

        u32 checked = new_block("divide");
        reg any = binary(op::orr, y[0], y[1]);
        emit(make(op::cbz, {use(any), operand::block_ref(trap_block())}));
        if (sign) {
            // The minimum divided by -1 overflows, which LIL says traps.
            u32 minus_one = new_block("minus.one");
            emit(make(op::b, {operand::block_ref(minus_one)}));
            block_ = minus_one;
            reg ones = binary(op::and_, y[0], y[1]);
            u32 minimum = new_block("minimum");
            emit(make(op::cmn, {use(ones), imm(1)}));
            branch(cond::eq, minimum, checked);
            block_ = minimum;
            reg difference = binary(op::eor, constant(~u64{0} << (width - 65)), x[1]);
            reg rest = binary(op::orr, difference, x[0]);
            emit(make(op::cbz, {use(rest), operand::block_ref(trap_block())}));
        }
        emit(make(op::b, {operand::block_ref(checked)}));
        block_ = checked;

        reg x_sign = mir::no_reg;
        reg y_sign = mir::no_reg;
        if (sign) {
            x_sign = shifted(op::asr, x[1], 63);
            y_sign = shifted(op::asr, y[1], 63);
            x = conditional_negate(x, x_sign);
            y = conditional_negate(y, y_sign);
        }

        // The loop's state lives in registers that each step updates in place.
        pair q{copy(x[0]), copy(x[1])};
        pair r{constant(0), constant(0)};
        reg count = constant(128);
        u32 loop = new_block("step");
        u32 done = new_block("divided");
        emit(make(op::b, {operand::block_ref(loop)}));
        block_ = loop;
        // (r:q) <<= 1, keeping the bit that leaves r.
        auto doubled = [&](op o, reg value) {
            emit(make(o, {def(value), use(value), use(value)}));
        };
        doubled(op::adds, q[0]);
        doubled(op::adcs, q[1]);
        doubled(op::adcs, r[0]);
        doubled(op::adcs, r[1]);
        reg out = fresh();
        emit(make_cond(op::cset, cond::hs, {def(out)}));
        // Subtract y when it fits: when there is no borrow (carry set), or a bit left r.
        reg t0 = fresh();
        reg t1 = fresh();
        emit(make(op::subs, {def(t0), use(r[0]), use(y[0])}));
        emit(make(op::sbcs, {def(t1), use(r[1]), use(y[1])}));
        reg fits = fresh();
        emit(make_cond(op::cset, cond::hs, {def(fits)}));
        emit(make(op::orr, {def(fits), use(fits), use(out)}));
        emit(make(op::cmp, {use(fits), imm(0)}));
        emit(make_cond(op::csel, cond::ne, {def(r[0]), use(t0), use(r[0])}));
        emit(make_cond(op::csel, cond::ne, {def(r[1]), use(t1), use(r[1])}));
        emit(make(op::orr, {def(q[0]), use(q[0]), use(fits)}));
        emit(make(op::subs, {def(count), use(count), imm(1)}));
        branch(cond::ne, loop, done);
        block_ = done;

        pair result = remainder ? r : q;
        if (sign) {
            reg result_sign = remainder ? x_sign : binary(op::eor, x_sign, y_sign);
            result = conditional_negate(result, result_sign);
        } else {
            result = {copy(result[0]), copy(result[1])};
        }
        define(i, result);
        return {};
    }

    std::expected<void, std::string> select_wide_compare(const lil::instruction& i) {
        auto a = wide(i.operand(0));
        auto b = wide(i.operand(1));
        if (!a || !b) {
            return fail(!a ? a.error() : b.error());
        }
        using ip = lil::int_predicate;
        ip p = i.int_pred();
        bool sign = p == ip::slt || p == ip::sle || p == ip::sgt || p == ip::sge;
        u32 width = i.operand(0)->ty()->integer_width();
        pair x = extended(*a, width, sign);
        pair y = extended(*b, width, sign);
        if (p == ip::eq || p == ip::ne) {
            compare_equal(x, y);
            finish_compare(i, p == ip::eq ? cond::eq : cond::ne);
            return {};
        }
        // A 128-bit subtraction sets C, N and V as a 128-bit compare would. Greater and
        // less-or-equal swap the operands.
        if (p == ip::ugt || p == ip::ule || p == ip::sgt || p == ip::sle) {
            std::swap(x, y);
        }
        emit(make(op::cmp, {use(x[0]), use(y[0])}));
        reg ignored = fresh();
        emit(make(op::sbcs, {def(ignored), use(x[1]), use(y[1])}));
        bool less = p == ip::ult || p == ip::slt || p == ip::ugt || p == ip::sgt;
        cond c = sign ? (less ? cond::lt : cond::ge) : (less ? cond::lo : cond::hs);
        finish_compare(i, c);
        return {};
    }

    std::expected<void, std::string> select_wide_cast(const lil::instruction& i) {
        const lil::type* from = i.operand(0)->ty();
        const lil::type* to = i.ty();
        if (auto r = check_type(from); !r) {
            return r;
        }
        bool sign = i.op() == lil::opcode::sext;
        switch (i.op()) {
        case lil::opcode::trunc:
        case lil::opcode::zext:
        case lil::opcode::sext:
        case lil::opcode::bitcast:
        case lil::opcode::ptrtoint:
        case lil::opcode::inttoptr:
            break;
        default:
            return fail("the AArch64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' from " + from->to_string() +
                        " to " + to->to_string() + " yet");
        }
        if (is_wide(from)) {
            auto val = wide(i.operand(0));
            if (!val) {
                return std::unexpected(val.error());
            }
            if (!is_wide(to)) {
                values_[&i] = copy((*val)[0]); // trunc to 64 bits or fewer, or inttoptr
                return {};
            }
            pair r = i.op() == lil::opcode::zext || sign
                         ? extended(*val, from->integer_width(), sign)
                         : *val;
            define(i, {copy(r[0]), copy(r[1])});
            return {};
        }
        // Widening a value of 64 bits or fewer.
        auto val = value_reg(i.operand(0));
        if (!val) {
            return std::unexpected(val.error());
        }
        reg lo = copy(extend(*val, value_width(from), sign));
        reg hi = sign ? shifted(op::asr, lo, 63) : constant(0);
        define(i, {lo, hi});
        return {};
    }

    std::expected<void, std::string> select_wide_memory(const lil::instruction& i) {
        const lil::data_layout& layout = module_.layout();
        switch (i.op()) {
        case lil::opcode::load: {
            auto p = value_reg(i.operand(0));
            if (!p) {
                return std::unexpected(p.error());
            }
            u64 size = layout.store_size(i.ty());
            reg lo = load_bytes(*p, 0, 8);
            define(i, {lo, load_bytes(*p, 8, size - 8)});
            return {};
        }
        case lil::opcode::store: {
            auto val = wide(i.operand(0));
            auto p = value_reg(i.operand(1));
            if (!val || !p) {
                return fail(!val ? val.error() : p.error());
            }
            const lil::type* t = i.operand(0)->ty();
            u64 size = layout.store_size(t);
            // Memory gets the value zero-extended to whole bytes.
            pair r = extended(*val, t->integer_width(), false);
            store_bytes(*p, 0, 8, r[0]);
            store_bytes(*p, 8, size - 8, r[1]);
            return {};
        }
        default:
            return fail("the AArch64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' on " + i.ty()->to_string() +
                        " values yet");
        }
    }

    // ---- Data ------------------------------------------------------------------------------

    void select_global(const lil::global_variable& g) {
        if (g.is_declaration()) {
            out_.symbol(g.name());
            return;
        }
        const lil::data_layout& layout = module_.layout();
        mir::data_object d;
        d.name = std::string(g.name());
        d.global = g.linkage() == lil::linkage::external;
        d.align = std::max(g.align(), layout.alignment(g.value_type()));
        d.size = layout.alloc_size(g.value_type()) + g.padding();
        const lil::initializer& init = g.init();
        d.section = g.is_const() ? mir::data_object::kind::rodata : mir::data_object::kind::data;
        if (init.which == lil::initializer::kind::zero && !g.is_const()) {
            d.section = mir::data_object::kind::bss;
        } else {
            d.bytes.assign(d.size, 0);
        }
        if (init.which == lil::initializer::kind::bytes) {
            std::copy(init.bytes.begin(), init.bytes.end(), d.bytes.begin());
            for (const lil::pointer_fixup& p : init.pointers) {
                d.pointers.push_back({p.offset, out_.symbol(p.target->name()), p.addend});
            }
        } else if (init.which == lil::initializer::kind::constant) {
            const lil::value* c = init.constant;
            if (c->is_global()) {
                d.pointers.push_back({0, out_.symbol(c->name()), 0});
            } else if (c->kind() == lil::value_kind::constant_int ||
                       c->kind() == lil::value_kind::constant_float) {
                const apint& bits = c->kind() == lil::value_kind::constant_int
                                        ? static_cast<const lil::constant_int*>(c)->get()
                                        : static_cast<const lil::constant_float*>(c)->bits();
                u64 size = layout.store_size(c->ty());
                for (u64 n = 0; n < size; ++n) {
                    u32 shift = static_cast<u32>(n * 8);
                    d.bytes[n] =
                        shift < bits.width() ? static_cast<u8>(bits.lshr(shift).low_u64()) : 0;
                }
            }
        }
        if (d.section == mir::data_object::kind::rodata && !d.pointers.empty()) {
            d.section = mir::data_object::kind::relro;
        }
        out_.symbol(g.name());
        out_.data.push_back(std::move(d));
    }

    const lil::module& module_;
    mir::module& out_;
    const compile_options& options_;
    mir::function* fn_ = nullptr;
    u32 block_ = 0;
    i32 trap_ = -1; ///< The function's trapping block, or -1 before it is needed.
    std::unordered_map<const lil::value*, reg> values_; ///< The value, or a wide one's low half.
    std::unordered_map<const lil::value*, reg> high_;   ///< The high half of wide values.
    /// A br whose compare was fused into it: the compare set the flags, and the branch tests
    /// this condition.
    const lil::instruction* fused_branch_ = nullptr;
    cond fused_condition_ = cond::ne;
    reg result_address_ = mir::no_reg; ///< Where an aggregate result in memory goes.
    i32 va_gr_area_ = -1;              ///< The general-purpose register save area, or -1.
    i32 va_vr_area_ = -1;              ///< The floating-point register save area.
    usize va_named_gr_ = 0;            ///< General-purpose registers the named parameters use.
    usize va_named_vr_ = 0;            ///< Floating-point registers the named parameters use.
    u64 va_named_stack_ = 0;           ///< Stack bytes the named parameters use.
    std::unordered_map<const lil::basic_block*, u32> blocks_;
};

} // namespace

std::expected<mir::module, std::string> select_instructions(const lil::module& m,
                                                            const compile_options& options) {
    if (m.target().arch != arch::aarch64) {
        return fail("the AArch64 backend cannot compile for " + m.target().to_string());
    }
    mir::module out;
    selector s(m, out, options);
    if (auto r = s.run(); !r) {
        return std::unexpected(r.error());
    }
    for (const lil::function* f : m.functions()) {
        if (!lil::is_builtin_name(f->name())) { // built-ins have no symbol
            out.symbol(f->name());
        }
    }
    return out;
}

} // namespace alpine::aarch64
