#include "alpine/lil/dominators.hpp"
#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <unordered_map>

namespace alpine::x86 {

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
operand imm(i64 v, u8 size = 8) {
    return operand::immediate(v, size);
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
        return t->float_kind() == float_format::f32 ? 32 : 64;
    }
    return t->is_pointer() ? 64 : t->integer_width();
}

/// f16, bf16, f32 and f64 live in SSE registers, a half in the low 16 bits (as the SysV ABI
/// passes _Float16 and __bf16). Only f32 and f64 are computed with here: lower_float_operations
/// has turned half arithmetic into f32 arithmetic and calls.
bool is_sse_float(const lil::type* t) {
    return t->is_float() && t->float_kind() != float_format::f128;
}

bool is_f128(const lil::type* t) {
    return t->is_float() && t->float_kind() == float_format::f128;
}

/// Values held whole in an xmm (or ymm) register: legal vectors and f128 (which only moves
/// here: its arithmetic is already calls to the float runtime).
bool is_whole_xmm(const lil::type* t) {
    return t->is_vector() || is_f128(t);
}

bool is_half(const lil::type* t) {
    return t->is_float() &&
           (t->float_kind() == float_format::f16 || t->float_kind() == float_format::bf16);
}

/// Integers of 65 to 128 bits live in two 64-bit registers: the low and the high half.
bool is_wide(const lil::type* t) {
    return t->is_integer() && t->integer_width() > 64 && t->integer_width() <= 128;
}

/// The size of an SSE value's register move in bytes: 8 for f64, else 4 (a half moves with
/// the 16 bits above it, which nothing reads).
u8 float_size(const lil::type* t) {
    return t->float_kind() == float_format::f64 ? 8 : 4;
}

/// SysV x86-64 classes of one eightbyte of an aggregate. sseup is the upper half of the xmm
/// register the eightbyte before it (sse) starts, as for an f128.
enum class eightbyte : u8 { none, integer, sse, sseup };

/// How the SysV x86-64 C ABI passes an aggregate: in memory, or one register per eightbyte.
struct aggregate_class {
    bool memory = false;
    std::array<eightbyte, 2> parts{};
    u32 count = 0; ///< Eightbytes in registers.
};

/// Merges the class of a scalar at offset into the eightbytes it covers.
void classify(const lil::type* t, u64 offset, const lil::data_layout& layout, aggregate_class& c) {
    if (offset % std::max<u64>(layout.alignment(t), 1) != 0) {
        c.memory = true; // unaligned fields (packed structs) go in memory
        return;
    }
    if (t->is_struct() || t->is_union()) { // a union's members all start at offset 0
        std::vector<u64> offsets = layout.field_offsets(t);
        for (usize n = 0; n < t->fields().size(); ++n) {
            classify(t->fields()[n], offset + offsets[n], layout, c);
        }
        return;
    }
    if (t->is_array()) {
        u64 stride = layout.alloc_size(t->element());
        for (u64 n = 0; n < t->count() && !c.memory; ++n) {
            classify(t->element(), offset + n * stride, layout, c);
        }
        return;
    }
    if (is_f128(t)) {
        for (u64 part : {offset / 8, offset / 8 + 1}) {
            if (part < 2) {
                eightbyte& e = c.parts[part];
                eightbyte kind = part == offset / 8 ? eightbyte::sse : eightbyte::sseup;
                e = e == eightbyte::integer ? e : e == eightbyte::none ? kind : eightbyte::sse;
            }
        }
        return;
    }
    eightbyte kind = is_sse_float(t) ? eightbyte::sse : eightbyte::integer;
    u64 end = offset + layout.store_size(t);
    for (u64 part = offset / 8; part * 8 < end && part < 2; ++part) {
        eightbyte& e = c.parts[part];
        e = e == eightbyte::integer || kind == eightbyte::integer ? eightbyte::integer : kind;
    }
}

aggregate_class classify(const lil::type* t, const lil::data_layout& layout) {
    aggregate_class c;
    u64 size = layout.alloc_size(t);
    if (size > 16) {
        c.memory = true;
        return c;
    }
    classify(t, 0, layout, c);
    c.count = static_cast<u32>((size + 7) / 8);
    for (u32 n = 0; n < c.count; ++n) {
        if (c.parts[n] == eightbyte::none) {
            c.parts[n] = eightbyte::sse; // padding only: either works, GCC uses SSE
        }
        // An sseup not right after an sse becomes sse (as the psABI says).
        if (c.parts[n] == eightbyte::sseup && (n == 0 || c.parts[n - 1] != eightbyte::sse)) {
            c.parts[n] = eightbyte::sse;
        }
    }
    return c;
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

/// Whether eightbyte n of c starts a whole xmm register: an sse followed by its sseup.
bool whole_register(const aggregate_class& c, u32 n) {
    return n + 1 < c.count && c.parts[n] == eightbyte::sse && c.parts[n + 1] == eightbyte::sseup;
}

u64 round_up(u64 value, u64 align) {
    return (value + align - 1) / align * align;
}

class selector {
public:
    selector(const lil::module& m, mir::module& out, const compile_options& options)
        : module_(m), out_(out), options_(options), avx2_(m.cpu().avx2()) {}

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
            if (auto r = select_global(*g); !r) {
                return fail("in global '@" + std::string(g->name()) + "': " + r.error());
            }
        }
        return {};
    }

private:
    // ---- Helpers ---------------------------------------------------------------------------

    void emit(mir::instr i) { fn_->blocks()[block_].instrs.push_back(std::move(i)); }
    reg fresh() { return fn_->new_vreg(8); }
    /// A virtual register in the xmm class, for f32 and f64 values.
    reg fresh_xmm() { return fn_->new_vreg(8, xmm_class); }
    /// A virtual register holding a whole vector: 16 bytes in xmm, or 32 in ymm.
    reg fresh_vector(u8 bytes = 16) { return fn_->new_vreg(bytes, xmm_class); }
    /// A virtual register of the class that holds values of type t.
    reg fresh_for(const lil::type* t) {
        if (t->is_vector()) {
            return fresh_vector(vector_size(t));
        }
        if (is_f128(t)) {
            return fresh_vector();
        }
        return is_sse_float(t) ? fresh_xmm() : fresh();
    }
    [[nodiscard]] bool xmm_reg(reg r) const { return holds_xmm(*fn_, r); }
    /// Whether r is a virtual register that holds a whole vector.
    [[nodiscard]] bool vector_reg(reg r) const {
        return mir::is_virtual(r) && fn_->vreg_size(r) >= 16;
    }
    /// The bytes of a vector register: 16, or 32 for a ymm register.
    [[nodiscard]] u8 vsize(reg r) const { return fn_->vreg_size(r); }

    /// Copies src to dst: the whole register for vectors, through movq when either is an xmm
    /// register, else mov.
    void move(reg dst, reg src) {
        if (vector_reg(dst) || vector_reg(src)) {
            u8 size = vector_reg(dst) ? vsize(dst) : vsize(src);
            emit(make(op::movups, {def(dst, size), use(src, size)}));
            return;
        }
        emit(make(xmm_reg(dst) || xmm_reg(src) ? op::movq : op::mov, {def(dst), use(src)}));
    }

    /// The bits of a float register in a new general-purpose register.
    reg to_gpr(reg v) {
        reg r = fresh();
        emit(make(op::movq, {def(r), use(v)}));
        return r;
    }

    /// A general-purpose register's bits in a new xmm register.
    reg from_gpr(reg v) {
        reg r = fresh_xmm();
        emit(make(op::movq, {def(r), use(v)}));
        return r;
    }

    std::expected<void, std::string> check_type(const lil::type* t) {
        if (t->is_pointer() || (t->is_integer() && t->integer_width() <= 128) || t->is_float() ||
            (t->is_aggregate() && supported_leaves(t)) || is_legal_vector(t, avx2_)) {
            return {};
        }
        return fail("the O0 x86-64 backend does not support " + t->to_string() + " values yet");
    }

    /// A register holding v. Constants and globals are materialized into a new register.
    std::expected<reg, std::string> value_reg(const lil::value* v) {
        switch (v->kind()) {
        case lil::value_kind::constant_int: {
            if (auto r = check_type(v->ty()); !r) {
                return std::unexpected(r.error());
            }
            reg r = fresh();
            auto bits = static_cast<i64>(static_cast<const lil::constant_int*>(v)->get().low_u64());
            emit(make(op::mov, {def(r), imm(bits)}));
            return r;
        }
        case lil::value_kind::constant_vector: {
            if (auto r = check_type(v->ty()); !r) {
                return std::unexpected(r.error());
            }
            return vector_constant(vector_bytes(static_cast<const lil::constant_vector*>(v)));
        }
        case lil::value_kind::constant_null:
        case lil::value_kind::constant_poison: {
            if (auto r = check_type(v->ty()); !r) {
                return std::unexpected(r.error());
            }
            if (is_whole_xmm(v->ty())) {
                // poison: any bits will do
                u8 bytes = is_f128(v->ty()) ? 16 : vector_size(v->ty());
                return vector_constant(std::vector<u8>(bytes, 0));
            }
            if (v->ty()->is_aggregate()) {
                return aggregate_slot(v->ty()); // poison: any bytes will do
            }
            reg r = fresh();
            emit(make(op::mov, {def(r), imm(0)}));
            return is_sse_float(v->ty()) ? from_gpr(r) : r;
        }
        case lil::value_kind::global_variable:
        case lil::value_kind::function: {
            reg r = fresh();
            mir::memory m;
            m.symbol = static_cast<i32>(out_.symbol(v->name()));
            // Declarations may come from a shared library, and exported variables may be
            // replaced by a program's copy of them, so their addresses are loaded from the GOT.
            // The linker fills GOT entries itself when the symbols turn out to be local.
            if (v->kind() == lil::value_kind::function) {
                m.got = static_cast<const lil::function*>(v)->is_declaration();
            } else {
                const auto* g = static_cast<const lil::global_variable*>(v);
                m.got = g->is_declaration() || g->linkage() == lil::linkage::external;
            }
            emit(make(m.got ? op::mov : op::lea, {def(r), operand::mem_ref(m, 8)}));
            return r;
        }
        case lil::value_kind::constant_float: {
            if (auto r = check_type(v->ty()); !r) {
                return std::unexpected(r.error());
            }
            if (is_f128(v->ty())) {
                const apint& value = static_cast<const lil::constant_float*>(v)->bits();
                std::vector<u8> bytes(16);
                for (u32 n = 0; n < 16; ++n) {
                    bytes[n] = static_cast<u8>(value.lshr(8 * n).low_u64());
                }
                return vector_constant(bytes);
            }
            // Float constants come from a read-only pool, one entry per bit pattern.
            u8 size = float_size(v->ty());
            u64 bits = static_cast<const lil::constant_float*>(v)->bits().low_u64();
            mir::memory m;
            m.symbol = static_cast<i32>(constant_symbol(bits, size));
            reg r = fresh_xmm();
            emit(make(op::movq, {def(r, size), operand::mem_ref(m, size)}));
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

    reg copy(reg src) {
        reg r = vector_reg(src) ? fresh_vector(vsize(src)) : xmm_reg(src) ? fresh_xmm() : fresh();
        move(r, src);
        return r;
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
        emit(make(op::lea, {def(r), operand::mem_ref(m, 8)}));
        return r;
    }

    /// Copies size bytes from src + source_offset to dst + destination_offset.
    void copy_bytes(reg dst, i32 destination_offset, reg src, i32 source_offset, u64 size) {
        for (u64 done = 0; done < size;) {
            u64 chunk = std::min<u64>(size - done, 8);
            auto at = static_cast<i32>(done);
            reg v = load_bytes(src, source_offset + at, chunk);
            store_bytes(dst, destination_offset + at, chunk, v);
            done += chunk;
        }
    }

    /// The low width bits of src, zero- or sign-extended to 64 bits.
    /// A constant integer operand as a 32-bit immediate, sign-extended from its width (which
    /// keeps the low bits that matter), if it fits.
    static std::optional<i64> immediate_of(const lil::value* v) {
        if (v->kind() != lil::value_kind::constant_int) {
            return std::nullopt;
        }
        const apint& bits = static_cast<const lil::constant_int*>(v)->get();
        if (bits.width() > 64) {
            return std::nullopt;
        }
        i64 x = bits.sext_or_trunc(64).low_i64();
        if (x < INT32_MIN || x > INT32_MAX) {
            return std::nullopt;
        }
        return x;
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

    reg extend(reg src, u32 width, bool sign) {
        if (width >= 64) {
            return src;
        }
        reg r = fresh();
        if (width == 32 && !sign) {
            emit(make(op::mov, {def(r, 4), use(src, 4)}));
            return r;
        }
        if ((width == 8 || width == 16 || width == 32) && sign) {
            emit(make(op::movsx, {def(r), use(src, static_cast<u8>(width / 8))}));
            return r;
        }
        if ((width == 8 || width == 16) && !sign) {
            emit(make(op::movzx, {def(r), use(src, static_cast<u8>(width / 8))}));
            return r;
        }
        if (!sign && width < 32) {
            // Writing a 32-bit register clears the upper half: mov r32, src; and r32, mask.
            emit(make(op::mov, {def(r, 4), use(src, 4)}));
            emit(make(op::and_, {use_def(r, 4), imm((i64{1} << width) - 1, 4)}));
            return r;
        }
        emit(make(op::mov, {def(r), use(src)}));
        emit(make(op::shl, {use_def(r), imm(64 - width, 1)}));
        emit(make(sign ? op::sar : op::shr, {use_def(r), imm(64 - width, 1)}));
        return r;
    }

    /// Whether an aggregate of class c fits in the argument registers that remain.
    static bool fits(const aggregate_class& c, usize next_int, usize next_float) {
        if (c.memory) {
            return false;
        }
        usize ints = 0;
        usize floats = 0;
        for (u32 n = 0; n < c.count; ++n) {
            if (c.parts[n] != eightbyte::sseup) {
                (c.parts[n] == eightbyte::integer ? ints : floats) += 1;
            }
        }
        return next_int + ints <= std::size(argument_registers) &&
               next_float + floats <= std::size(float_argument_registers);
    }

    /// The stack slot index of an aggregate argument passed in memory.
    usize stack_slot(const lil::type* t, usize& next_stack) {
        const lil::data_layout& layout = module_.layout();
        if (layout.alignment(t) > 8) {
            next_stack += next_stack % 2;
        }
        usize slot = next_stack;
        next_stack += round_up(layout.alloc_size(t), 8) / 8;
        return slot;
    }

    /// An aggregate parameter, from registers or from the caller's stack area.
    reg receive_aggregate(const lil::type* t, usize& next_int, usize& next_float,
                          usize& next_stack) {
        aggregate_class c = classify(t, module_.layout());
        if (!fits(c, next_int, next_float)) {
            usize slot = stack_slot(t, next_stack);
            reg r = fresh();
            emit(make(op::lea, {def(r), mem(rbp, static_cast<i32>(16 + 8 * slot), 8)}));
            return r;
        }
        reg r = aggregate_slot(t);
        for (u32 n = 0; n < c.count; ++n) {
            if (whole_register(c, n)) {
                reg whole = fresh_vector();
                emit(make(op::movups,
                          {def(whole, 16),
                           operand::use_reg(float_argument_registers[next_float++], 16)}));
                emit(make(op::movups, {mem(r, static_cast<i32>(8 * n), 16), use(whole, 16)}));
                ++n;
                continue;
            }
            reg part = fresh();
            if (c.parts[n] == eightbyte::integer) {
                emit(make(op::mov, {def(part), use(argument_registers[next_int++])}));
            } else {
                emit(make(op::movq, {def(part),
                                     operand::use_reg(float_argument_registers[next_float++], 8)}));
            }
            emit(make(op::mov, {mem(r, static_cast<i32>(8 * n), 8), use(part)}));
        }
        return r;
    }

    /// Loads the eightbytes of the aggregate at address into the given registers in turn.
    void load_parts(const aggregate_class& c, reg address, std::span<const reg> ints,
                    std::span<const reg> floats, std::vector<reg>& used) {
        usize next_int = 0;
        usize next_float = 0;
        for (u32 n = 0; n < c.count; ++n) {
            if (whole_register(c, n)) {
                reg target = floats[next_float++];
                emit(make(op::movups, {operand::def_reg(target, 16),
                                       mem(address, static_cast<i32>(8 * n), 16)}));
                used.push_back(target);
                ++n;
                continue;
            }
            reg part = fresh();
            emit(make(op::mov, {def(part), mem(address, static_cast<i32>(8 * n), 8)}));
            if (c.parts[n] == eightbyte::integer) {
                reg target = ints[next_int++];
                emit(make(op::mov, {def(target), use(part)}));
                used.push_back(target);
            } else {
                reg target = floats[next_float++];
                emit(make(op::movq, {operand::def_reg(target, 8), use(part)}));
                used.push_back(target);
            }
        }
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

        // Arguments arrive in registers (integers and floats counted separately), then on the
        // stack above the return address and the saved rbp.
        block_ = blocks_.at(f.entry());
        usize next_int = 0;
        usize next_float = 0;
        usize next_stack = 0;
        result_address_ = mir::no_reg;
        va_save_area_ = -1;
        if (f.signature()->is_variadic()) {
            save_argument_registers();
        }
        const lil::type* result = f.return_type();
        if (result->is_aggregate()) {
            if (auto r = check_type(result); !r) {
                return r;
            }
            if (classify(result, module_.layout()).memory) {
                // The caller passes the result's address first and gets it back in rax.
                result_address_ = copy(argument_registers[next_int++]);
            }
        }
        for (usize i = 0; i < f.args().size(); ++i) {
            const lil::argument* a = f.arg(i);
            if (auto r = check_type(a->ty()); !r) {
                return r;
            }
            if (a->ty()->is_aggregate()) {
                values_[a] = receive_aggregate(a->ty(), next_int, next_float, next_stack);
                continue;
            }
            reg v = fresh_for(a->ty());
            if (is_wide(a->ty())) {
                reg hi = fresh();
                if (next_int + 2 <= std::size(argument_registers)) {
                    emit(make(op::mov, {def(v), use(argument_registers[next_int++])}));
                    emit(make(op::mov, {def(hi), use(argument_registers[next_int++])}));
                } else {
                    next_stack += next_stack % 2; // 16-byte aligned on the stack
                    emit(make(op::mov,
                              {def(v), mem(rbp, static_cast<i32>(16 + 8 * next_stack++), 8)}));
                    emit(make(op::mov,
                              {def(hi), mem(rbp, static_cast<i32>(16 + 8 * next_stack++), 8)}));
                }
                high_[a] = hi;
            } else if (is_whole_xmm(a->ty())) {
                // 16 or 32 bytes (ymm, with AVX2): one register, or the stack aligned to its
                // size.
                u8 bytes = is_f128(a->ty()) ? 16 : vector_size(a->ty());
                if (next_float >= std::size(float_argument_registers)) {
                    usize slots = bytes / 8;
                    next_stack = round_up(next_stack, slots);
                    emit(
                        make(op::movups, {def(v, bytes),
                                          mem(rbp, static_cast<i32>(16 + 8 * next_stack), bytes)}));
                    next_stack += slots;
                    values_[a] = v;
                    continue;
                }
                emit(make(op::movups,
                          {def(v, bytes),
                           operand::use_reg(float_argument_registers[next_float++], bytes)}));
            } else if (is_sse_float(a->ty()) && next_float < std::size(float_argument_registers)) {
                u8 size = float_size(a->ty());
                emit(make(op::movq,
                          {def(v, size),
                           operand::use_reg(float_argument_registers[next_float++], size)}));
            } else if (!a->ty()->is_float() && next_int < std::size(argument_registers)) {
                emit(make(op::mov, {def(v), use(argument_registers[next_int++])}));
            } else {
                emit(make(xmm_reg(v) ? op::movq : op::mov,
                          {def(v), mem(rbp, static_cast<i32>(16 + 8 * next_stack++), 8)}));
            }
            values_[a] = v;
        }
        // Where va_start finds the variadic arguments: after the named ones.
        va_named_int_ = next_int;
        va_named_float_ = next_float;
        va_named_stack_ = next_stack;

        // Blocks are selected in reverse post-order, so that each value is selected before its
        // uses even when a block comes before its dominator in the layout (as the inliner can
        // leave them); unreachable blocks follow in layout order. The machine blocks keep the
        // layout order.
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

    std::expected<void, std::string> select(const lil::instruction& i) {
        if (!i.ty()->is_void() && i.op() != lil::opcode::icmp && i.op() != lil::opcode::fcmp) {
            if (auto r = check_type(i.ty()); !r) {
                return r;
            }
        }
        if (involves_wide(i)) {
            return select_wide(i);
        }
        if (involves_vector(i)) {
            if (!selects_natively(i, avx2_)) {
                return fail("the x86-64 backend does not support '" +
                            std::string(lil::opcode_name(i.op())) + "' on these vector types yet");
            }
            switch (lil::category(i.op())) {
            case lil::opcode_category::memory:
            case lil::opcode_category::call:
            case lil::opcode_category::terminator:
                break; // whole vectors move like other values
            default:
                return select_vector(i);
            }
        }
        switch (lil::category(i.op())) {
        case lil::opcode_category::int_binary:
            return select_binary(i);
        case lil::opcode_category::int_compare:
            return select_compare(i);
        case lil::opcode_category::float_binary:
            return select_float_binary(i);
        case lil::opcode_category::float_unary:
            return select_fneg(i);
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
            // cmov works on general-purpose registers only: floats go through them.
            bool floats = is_sse_float(i.ty());
            reg r = floats ? to_gpr(*b) : copy(*b);
            reg x = floats ? to_gpr(*a) : *a;
            emit(make(op::test, {use(*c, 1), imm(1, 1)}));
            emit(make_cond(op::cmovcc, cond::ne, {use_def(r), use(x)}));
            values_[&i] = floats ? from_gpr(r) : r;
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
            return fail("the O0 x86-64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' yet");
        }
    }

    /// An `and` with a small non-negative constant whose only use is an equality compare with
    /// zero: the compare tests the bits directly, and the `and` itself is not selected.
    static bool folds_into_test(const lil::instruction& i) {
        if (i.op() != lil::opcode::and_ || !i.has_uses() || i.first_use()->next_use() != nullptr) {
            return false;
        }
        const lil::instruction* user = i.first_use()->user();
        if (user->op() != lil::opcode::icmp || user->operand(0) != &i ||
            user->parent() != i.parent() ||
            (user->int_pred() != lil::int_predicate::eq &&
             user->int_pred() != lil::int_predicate::ne)) {
            return false;
        }
        const lil::value* zero = user->operand(1);
        if (zero->kind() != lil::value_kind::constant_int ||
            !static_cast<const lil::constant_int*>(zero)->get().is_zero()) {
            return false;
        }
        return test_mask(i).has_value();
    }

    /// The constant mask of an `and`, when it is non-negative and below the sign bit of its
    /// width, so that testing it ignores the bits above the width.
    static std::optional<i64> test_mask(const lil::instruction& i) {
        if (i.operand(1)->kind() != lil::value_kind::constant_int) {
            return std::nullopt;
        }
        const apint& k = static_cast<const lil::constant_int*>(i.operand(1))->get();
        if (k.width() > 64 || k.is_negative() || !k.fits_u64() || k.low_u64() > INT32_MAX) {
            return std::nullopt;
        }
        return static_cast<i64>(k.low_u64());
    }

    /// v as an `and` instruction, or null.
    static const lil::instruction* dynamic_cast_and(const lil::value* v) {
        if (v->kind() != lil::value_kind::instruction) {
            return nullptr;
        }
        const auto* i = static_cast<const lil::instruction*>(v);
        return i->op() == lil::opcode::and_ ? i : nullptr;
    }

    /// Unsigned division and remainder by a constant that is not a power of two, as a
    /// multiplication by a "magic" reciprocal (Granlund and Montgomery): the high half of
    /// x * m, shifted. When m needs 65 bits, its top bit is added back in by an extra step.
    std::optional<std::expected<void, std::string>>
    select_unsigned_division_by_constant(const lil::instruction& i) {
        const apint& dk = static_cast<const lil::constant_int*>(i.operand(1))->get();
        if (!dk.fits_u64()) {
            return std::nullopt;
        }
        u64 d = dk.low_u64();
        if (d < 3 || (d & (d - 1)) == 0) {
            return std::nullopt; // 0 is undefined behavior, 1 and powers of two are shifts
        }
        auto a = value_reg(i.operand(0));
        if (!a) {
            return std::unexpected(a.error());
        }
        reg x = extend(*a, value_width(i.ty()), false);
        // 192-bit arithmetic holds every intermediate value below.
        constexpr u32 w = 192;
        apint dw(w, d);
        apint one = apint::one(w);
        // The smallest shift s with m = ceil(2^(64+s) / d) below 2^64 and an error
        // m * d - 2^(64+s) of at most 2^s: then x / d = (x * m) >> (64 + s) for every x.
        std::optional<std::pair<u64, u32>> simple;
        for (u32 shift = 0; shift < 64 && !simple; ++shift) {
            apint power = one.shl(64 + shift);
            apint m = power.add(dw).sub(one).udiv(dw);
            if (m.fits_u64() && m.mul(dw).sub(power).ule(one.shl(shift))) {
                simple = {{m.low_u64(), shift}};
            }
        }
        reg q = fresh();
        reg magic = fresh();
        if (simple) {
            emit(make(op::mov, {def(magic), imm(static_cast<i64>(simple->first))}));
            emit(make(op::mov, {def(rax), use(x)}));
            mir::instr m = make(op::mul, {use(magic)});
            m.implicit_uses = {rax};
            m.implicit_defs = {rax, rdx};
            emit(std::move(m));
            emit(make(op::mov, {def(q), use(rdx)}));
            if (simple->second > 0) {
                emit(make(op::shr, {use_def(q), imm(simple->second, 1)}));
            }
        } else {
            // l = ceil(log2 d); m = floor(2^64 * (2^l - d) / d) + 1; t = hi(x * m);
            // q = (t + ((x - t) >> 1)) >> (l - 1).
            u32 l = 64 - static_cast<u32>(std::countl_zero(d - 1));
            apint m = one.shl(l).sub(dw).shl(64).udiv(dw).add(one);
            emit(make(op::mov, {def(magic), imm(static_cast<i64>(m.low_u64()))}));
            emit(make(op::mov, {def(rax), use(x)}));
            mir::instr mu = make(op::mul, {use(magic)});
            mu.implicit_uses = {rax};
            mu.implicit_defs = {rax, rdx};
            emit(std::move(mu));
            reg t = fresh();
            emit(make(op::mov, {def(t), use(rdx)}));
            emit(make(op::mov, {def(q), use(x)}));
            emit(make(op::sub, {use_def(q), use(t)}));
            emit(make(op::shr, {use_def(q), imm(1, 1)}));
            emit(make(op::add, {use_def(q), use(t)}));
            if (l > 1) {
                emit(make(op::shr, {use_def(q), imm(l - 1, 1)}));
            }
        }
        if (i.op() == lil::opcode::udiv) {
            values_[&i] = q;
            return std::expected<void, std::string>{};
        }
        // x - q * d
        reg product = fresh();
        if (d <= INT32_MAX) {
            emit(make(op::imul, {def(product), use(q), imm(static_cast<i64>(d))}));
        } else {
            reg dr = fresh();
            emit(make(op::mov, {def(dr), imm(static_cast<i64>(d))}));
            emit(make(op::mov, {def(product), use(q)}));
            emit(make(op::imul, {use_def(product), use(dr)}));
        }
        reg r = copy(x);
        emit(make(op::sub, {use_def(r), use(product)}));
        values_[&i] = r;
        return std::expected<void, std::string>{};
    }

    std::expected<void, std::string> select_binary(const lil::instruction& i) {
        if (folds_into_test(i)) {
            return {}; // the compare selects it
        }
        // Multiplication by a constant: imul r, a, imm.
        if (i.op() == lil::opcode::mul) {
            if (auto k = immediate_of(i.operand(1))) {
                auto a = value_reg(i.operand(0));
                if (!a) {
                    return std::unexpected(a.error());
                }
                reg r = fresh();
                emit(make(op::imul, {def(r), use(*a), imm(*k)}));
                values_[&i] = r;
                return {};
            }
        }
        // Shifts by a constant amount (below the width; larger amounts give poison).
        if ((i.op() == lil::opcode::shl || i.op() == lil::opcode::lshr ||
             i.op() == lil::opcode::ashr) &&
            i.operand(1)->kind() == lil::value_kind::constant_int) {
            const apint& amount = static_cast<const lil::constant_int*>(i.operand(1))->get();
            u32 width = value_width(i.ty());
            if (amount.fits_u64() && amount.low_u64() < width) {
                auto a = value_reg(i.operand(0));
                if (!a) {
                    return std::unexpected(a.error());
                }
                reg source = *a;
                if (i.op() != lil::opcode::shl) {
                    source = extend(*a, width, i.op() == lil::opcode::ashr);
                }
                reg r = copy(source);
                op o = i.op() == lil::opcode::shl    ? op::shl
                       : i.op() == lil::opcode::lshr ? op::shr
                                                     : op::sar;
                emit(make(o, {use_def(r), imm(static_cast<i64>(amount.low_u64()), 1)}));
                values_[&i] = r;
                return {};
            }
        }
        if ((i.op() == lil::opcode::udiv || i.op() == lil::opcode::urem) &&
            i.operand(1)->kind() == lil::value_kind::constant_int && !options_.min_size) {
            // At Oz, `div` is smaller than the multiplication by a magic constant.
            if (auto r = select_unsigned_division_by_constant(i)) {
                return *r;
            }
        }
        // Arithmetic and logic with a constant right operand use an immediate.
        if (i.op() == lil::opcode::add || i.op() == lil::opcode::sub ||
            i.op() == lil::opcode::and_ || i.op() == lil::opcode::or_ ||
            i.op() == lil::opcode::xor_) {
            if (auto k = immediate_of(i.operand(1))) {
                auto a = value_reg(i.operand(0));
                if (!a) {
                    return std::unexpected(a.error());
                }
                op o = i.op() == lil::opcode::add    ? op::add
                       : i.op() == lil::opcode::sub  ? op::sub
                       : i.op() == lil::opcode::and_ ? op::and_
                       : i.op() == lil::opcode::or_  ? op::or_
                                                     : op::xor_;
                reg r = fresh();
                emit(make(op::mov, {def(r), use(*a)}));
                emit(make(o, {use_def(r), imm(*k)}));
                values_[&i] = r;
                return {};
            }
        }
        auto a = value_reg(i.operand(0));
        auto b = value_reg(i.operand(1));
        if (!a || !b) {
            return fail(!a ? a.error() : b.error());
        }
        u32 width = value_width(i.ty());
        reg r = fresh();
        switch (i.op()) {
        case lil::opcode::add:
        case lil::opcode::sub:
        case lil::opcode::and_:
        case lil::opcode::or_:
        case lil::opcode::xor_:
        case lil::opcode::mul: {
            op o = i.op() == lil::opcode::add    ? op::add
                   : i.op() == lil::opcode::sub  ? op::sub
                   : i.op() == lil::opcode::and_ ? op::and_
                   : i.op() == lil::opcode::or_  ? op::or_
                   : i.op() == lil::opcode::xor_ ? op::xor_
                                                 : op::imul;
            emit(make(op::mov, {def(r), use(*a)}));
            emit(make(o, {use_def(r), use(*b)}));
            break;
        }
        case lil::opcode::shl:
        case lil::opcode::lshr:
        case lil::opcode::ashr: {
            reg source = *a;
            if (i.op() != lil::opcode::shl) {
                source = extend(*a, width, i.op() == lil::opcode::ashr);
            }
            emit(make(op::mov, {def(rcx), use(*b)}));
            emit(make(op::mov, {def(r), use(source)}));
            op o = i.op() == lil::opcode::shl    ? op::shl
                   : i.op() == lil::opcode::lshr ? op::shr
                                                 : op::sar;
            mir::instr shift = make(o, {use_def(r), use(rcx, 1)});
            emit(std::move(shift));
            break;
        }
        case lil::opcode::udiv:
        case lil::opcode::urem:
        case lil::opcode::sdiv:
        case lil::opcode::srem: {
            bool sign = i.op() == lil::opcode::sdiv || i.op() == lil::opcode::srem;
            reg x = extend(*a, width, sign);
            reg y = extend(*b, width, sign);
            // A constant divisor other than -1 cannot overflow.
            bool may_overflow = true;
            if (i.operand(1)->kind() == lil::value_kind::constant_int) {
                may_overflow =
                    static_cast<const lil::constant_int*>(i.operand(1))->get().is_all_ones();
            }
            if (sign && width < 64 && may_overflow) {
                // In 64 bits the minimum divided by -1 does not fault, but LIL says it traps.
                u32 ok = fn_->add_block(fn_->blocks()[block_].name + ".div");
                u32 check = fn_->add_block(fn_->blocks()[block_].name + ".min");
                u32 trap = fn_->add_block(fn_->blocks()[block_].name + ".overflow");
                emit(make(op::cmp, {use(y), imm(-1)}));
                emit(make_cond(op::jcc, cond::ne, {operand::block_ref(ok)}));
                emit(make(op::jmp, {operand::block_ref(check)}));
                block_ = check;
                reg minimum = fresh();
                emit(make(op::mov, {def(minimum), imm(static_cast<i64>(~u64{0} << (width - 1)))}));
                emit(make(op::cmp, {use(x), use(minimum)}));
                emit(make_cond(op::jcc, cond::ne, {operand::block_ref(ok)}));
                emit(make(op::jmp, {operand::block_ref(trap)}));
                block_ = trap;
                emit(make(op::ud2, {}));
                block_ = ok;
            }
            emit(make(op::mov, {def(rax), use(x)}));
            if (sign) {
                mir::instr cqo = make(op::cqo, {});
                cqo.implicit_uses = {rax};
                cqo.implicit_defs = {rdx};
                emit(std::move(cqo));
            } else {
                emit(make(op::mov, {def(rdx), imm(0)}));
            }
            mir::instr division = make(sign ? op::idiv : op::div, {use(y)});
            division.implicit_uses = {rax, rdx};
            division.implicit_defs = {rax, rdx};
            emit(std::move(division));
            bool remainder = i.op() == lil::opcode::urem || i.op() == lil::opcode::srem;
            emit(make(op::mov, {def(r), use(remainder ? rdx : rax)}));
            break;
        }
        default:
            return fail("unsupported integer operation");
        }
        values_[&i] = r;
        return {};
    }

    // ---- Floats ----------------------------------------------------------------------------
    //
    // f32 and f64 values live in virtual registers of the xmm class, which register allocation
    // assigns xmm registers. Loads, stores and copies use movd and movq.

    void to_xmm(u8 n, reg v, u8 size) {
        emit(make(op::movq, {operand::def_reg(xmm(n), size), use(v, size)}));
    }

    reg from_xmm(u8 n, u8 size) {
        reg r = fresh_xmm();
        emit(make(op::movq, {def(r, size), operand::use_reg(xmm(n), size)}));
        return r;
    }

    // ---- Vectors (SSE2) ----------------------------------------------------------------------
    //
    // A legal vector (is_legal_vector) lives in a 16-byte xmm virtual register. A vector of N
    // i1 lanes is a mask: N lanes of 128/N bits, all ones for true. Lanes are numbered from the
    // low end, as in memory.

    static bool involves_vector(const lil::instruction& i) {
        if (is_whole_xmm(i.ty())) {
            return true;
        }
        for (usize n = 0; n < i.operand_count(); ++n) {
            if (is_whole_xmm(i.operand(n)->ty())) {
                return true;
            }
        }
        return false;
    }

    /// Bits per lane in the register: the element's width, or 128/N for a mask.
    static u32 lane_bits(const lil::type* t) {
        if (t->element()->is_bool()) {
            return static_cast<u32>(128 / t->count());
        }
        return t->element()->is_pointer() ? 64 : t->element()->scalar_bits();
    }

    /// The bytes of the register a legal vector lives in: 16, or 32 for 256-bit vectors.
    static u8 vector_size(const lil::type* t) {
        return static_cast<u8>(lane_bits(t) * t->count() / 8);
    }

    /// Whether t is a 256-bit vector, which lives in a ymm register.
    static bool ymm_type(const lil::type* t) { return t->is_vector() && vector_size(t) == 32; }

    /// The bytes of a constant vector; poison lanes are zero.
    std::vector<u8> vector_bytes(const lil::constant_vector* c) {
        u32 w = lane_bits(c->ty());
        bool mask = c->ty()->element()->is_bool();
        std::vector<u8> bytes;
        for (const lil::value* lane : c->elements()) {
            u64 bits = 0;
            if (lane->kind() == lil::value_kind::constant_int) {
                const apint& v = static_cast<const lil::constant_int*>(lane)->get();
                bits = mask ? (v.is_zero() ? 0 : ~u64{0}) : v.zext_or_trunc(64).low_u64();
            } else if (lane->kind() == lil::value_kind::constant_float) {
                bits = static_cast<const lil::constant_float*>(lane)->bits().low_u64();
            }
            for (u32 n = 0; n < w / 8; ++n) {
                bytes.push_back(static_cast<u8>(bits >> (8 * n)));
            }
        }
        return bytes;
    }

    /// A vector register holding 16 or 32 constant bytes: pxor for zero, else a pool load.
    reg vector_constant(const std::vector<u8>& bytes) {
        auto size = static_cast<u8>(bytes.size());
        reg r = fresh_vector(size);
        if (std::ranges::all_of(bytes, [](u8 b) { return b == 0; })) {
            emit(make(op::pxor, {def(r, size), use(r, size)}));
            return r;
        }
        mir::memory m;
        m.symbol = static_cast<i32>(constant_symbol(bytes));
        emit(make(op::movups, {def(r, size), operand::mem_ref(m, size)}));
        return r;
    }

    /// A vector constant of size bytes with every lane of w bits equal to bits.
    reg splat_constant(u64 bits, u32 w, u8 size = 16) {
        std::vector<u8> bytes;
        for (u32 lane = 0; lane < size * 8U / w; ++lane) {
            for (u32 n = 0; n < w / 8; ++n) {
                bytes.push_back(static_cast<u8>(bits >> (8 * n)));
            }
        }
        return vector_constant(bytes);
    }

    /// r = a op b for a packed two-operand instruction, leaving a unchanged.
    reg packed(op o, reg a, reg b) {
        reg r = copy(a);
        emit(make(o, {use_def(r, vsize(r)), use(b, vsize(r))}));
        return r;
    }

    reg packed_not(reg a) { return packed(op::pxor, a, splat_constant(~u64{0}, 64, vsize(a))); }

    /// (mask & a) | (~mask & b): the lanes of a where mask is set, else of b.
    reg blend(reg mask, reg a, reg b) {
        reg take_a = packed(op::pand, mask, a);
        reg take_b = packed(op::pandn, mask, b);
        return packed(op::por, take_a, take_b);
    }

    static op lane_op(op b, op w, op d, op q, u32 lane) {
        return lane == 8 ? b : lane == 16 ? w : lane == 32 ? d : q;
    }

    /// The constant shift amount of a splat, as instruction selection checked it.
    static u32 splat_amount(const lil::value* v) {
        const auto* c = static_cast<const lil::constant_vector*>(v);
        return static_cast<u32>(
            static_cast<const lil::constant_int*>(c->element(0))->get().low_u64());
    }

    std::expected<void, std::string> select_vector(const lil::instruction& i) {
        std::vector<reg> ops;
        for (usize n = 0; n < i.operand_count(); ++n) {
            const lil::value* v = i.operand(n);
            // Lane indexes and shuffle masks are read where they are used, and a poison
            // shuffle operand needs no register.
            bool skip = (i.op() == lil::opcode::extractelement && n == 1) ||
                        (i.op() == lil::opcode::insertelement && n == 2) ||
                        (n == 0 && fresh_lane_zero(i)) ||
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
            u32 w = lane_bits(t);
            switch (i.op()) {
            case lil::opcode::add:
                values_[&i] =
                    packed(lane_op(op::paddb, op::paddw, op::paddd, op::paddq, w), ops[0], ops[1]);
                return {};
            case lil::opcode::sub:
                values_[&i] =
                    packed(lane_op(op::psubb, op::psubw, op::psubd, op::psubq, w), ops[0], ops[1]);
                return {};
            case lil::opcode::and_:
                values_[&i] = packed(op::pand, ops[0], ops[1]);
                return {};
            case lil::opcode::or_:
                values_[&i] = packed(op::por, ops[0], ops[1]);
                return {};
            case lil::opcode::xor_:
                values_[&i] = packed(op::pxor, ops[0], ops[1]);
                return {};
            case lil::opcode::mul:
                values_[&i] = w == 16 ? packed(op::pmullw, ops[0], ops[1])
                              : avx2_ ? packed(op::pmulld, ops[0], ops[1])
                                      : multiply_32(ops[0], ops[1]);
                return {};
            case lil::opcode::shl:
            case lil::opcode::lshr:
            case lil::opcode::ashr: {
                op o = i.op() == lil::opcode::shl
                           ? lane_op(op::psllw, op::psllw, op::pslld, op::psllq, w)
                       : i.op() == lil::opcode::lshr
                           ? lane_op(op::psrlw, op::psrlw, op::psrld, op::psrlq, w)
                           : lane_op(op::psraw, op::psraw, op::psrad, op::psrad, w);
                reg r = copy(ops[0]);
                emit(make(o, {use_def(r, vsize(r)), imm(splat_amount(i.operand(1)), 1)}));
                values_[&i] = r;
                return {};
            }
            default:
                break;
            }
            break;
        }
        case lil::opcode_category::float_binary: {
            bool single = t->element()->scalar_bits() == 32;
            op o = i.op() == lil::opcode::fadd   ? (single ? op::addps : op::addpd)
                   : i.op() == lil::opcode::fsub ? (single ? op::subps : op::subpd)
                   : i.op() == lil::opcode::fmul ? (single ? op::mulps : op::mulpd)
                                                 : (single ? op::divps : op::divpd);
            values_[&i] = packed(o, ops[0], ops[1]);
            return {};
        }
        case lil::opcode_category::float_unary: {
            u32 w = lane_bits(t);
            values_[&i] =
                packed(op::pxor, ops[0], splat_constant(u64{1} << (w - 1), w, vsize(ops[0])));
            return {};
        }
        case lil::opcode_category::int_compare:
            values_[&i] = vector_icmp(i.int_pred(), lane_bits(i.operand(0)->ty()), ops[0], ops[1]);
            return {};
        case lil::opcode_category::float_compare:
            values_[&i] =
                vector_fcmp(i.float_pred(), lane_bits(i.operand(0)->ty()) == 32, ops[0], ops[1]);
            return {};
        case lil::opcode_category::cast:
            return select_vector_cast(i, ops[0]);
        case lil::opcode_category::select: {
            reg mask = ops[0];
            if (!i.operand(0)->ty()->is_vector()) {
                // Every lane from one side: 0 - (c & 1) in both halves is the mask.
                reg m = fresh();
                emit(make(op::movzx, {def(m), use(ops[0], 1)}));
                emit(make(op::and_, {use_def(m, 4), imm(1, 4)}));
                emit(make(op::neg, {use_def(m)}));
                mask = fresh_vector();
                emit(make(op::movq, {def(mask, 8), use(m)}));
                if (ymm_type(t)) {
                    reg wide = fresh_vector(32);
                    emit(make(op::vpbroadcastq, {def(wide, 32), use(mask, 16)}));
                    mask = wide;
                } else {
                    emit(make(op::punpcklqdq, {use_def(mask, 16), use(mask, 16)}));
                }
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
                return select_insert(i, ops[0], ops[1]);
            }
            return select_shuffle(i, ops[0], ops[1]);
        default:
            break;
        }
        return fail("unsupported vector operation");
    }

    /// 32-bit lane products: pmuludq multiplies lanes 0 and 2 into 64-bit products; the odd
    /// lanes go through it again after a shuffle, and the low halves are put back together.
    reg multiply_32(reg a, reg b) {
        reg even = packed(op::pmuludq, a, b);
        reg a_odd = fresh_vector();
        reg b_odd = fresh_vector();
        emit(make(op::pshufd, {def(a_odd, 16), use(a, 16), imm(0xf5, 1)}));
        emit(make(op::pshufd, {def(b_odd, 16), use(b, 16), imm(0xf5, 1)}));
        reg odd = packed(op::pmuludq, a_odd, b_odd);
        // even = [e0, -, e2, -] and odd = [o1, -, o3, -] as 32-bit lanes: gather each
        // into its low half, then interleave the 64-bit halves' lanes.
        reg e = fresh_vector();
        reg o = fresh_vector();
        emit(make(op::pshufd, {def(e, 16), use(even, 16), imm(0x08, 1)})); // [e0, e2, e0, e0]
        emit(make(op::pshufd, {def(o, 16), use(odd, 16), imm(0x08, 1)}));  // [o1, o3, o1, o1]
        // [e0, o1, e2, o3]: the low 64 bits of e and o hold the pairs to interleave.
        reg lo = packed(op::punpcklqdq, e, o); // [e0, e2, o1, o3]
        reg r = fresh_vector();
        emit(make(op::pshufd, {def(r, 16), use(lo, 16), imm(0xd8, 1)})); // lanes 0, 2, 1, 3
        return r;
    }

    reg vector_icmp(lil::int_predicate p, u32 w, reg a, reg b) {
        using ip = lil::int_predicate;
        if (w == 64) {
            // Equal 64-bit lanes: both 32-bit halves are equal.
            reg halves = packed(op::pcmpeqd, a, b);
            reg swapped = fresh_vector();
            emit(make(op::pshufd, {def(swapped, 16), use(halves, 16), imm(0xb1, 1)}));
            reg eq = packed(op::pand, halves, swapped);
            return p == ip::eq ? eq : packed_not(eq);
        }
        op eq = lane_op(op::pcmpeqb, op::pcmpeqw, op::pcmpeqd, op::pcmpeqd, w);
        op gt = lane_op(op::pcmpgtb, op::pcmpgtw, op::pcmpgtd, op::pcmpgtd, w);
        if (p == ip::eq || p == ip::ne) {
            reg r = packed(eq, a, b);
            return p == ip::eq ? r : packed_not(r);
        }
        bool is_unsigned = p == ip::ult || p == ip::ule || p == ip::ugt || p == ip::uge;
        if (is_unsigned) {
            // Flipping the sign bits turns unsigned order into signed order.
            reg sign = splat_constant(u64{1} << (w - 1), w);
            a = packed(op::pxor, a, sign);
            b = packed(op::pxor, b, sign);
        }
        switch (p) {
        case ip::sgt:
        case ip::ugt:
            return packed(gt, a, b);
        case ip::slt:
        case ip::ult:
            return packed(gt, b, a);
        case ip::sle:
        case ip::ule:
            return packed_not(packed(gt, a, b));
        default: // sge, uge
            return packed_not(packed(gt, b, a));
        }
    }

    reg vector_fcmp(lil::float_predicate p, bool single, reg a, reg b) {
        using fp = lil::float_predicate;
        // cmpps/cmppd predicates: 0 eq, 1 lt, 2 le, 3 unord, 4 neq, 5 nlt, 6 nle, 7 ord.
        int code = 0;
        bool swap = false;
        switch (p) {
        case fp::oeq:
            code = 0;
            break;
        case fp::olt:
            code = 1;
            break;
        case fp::ole:
            code = 2;
            break;
        case fp::uno:
            code = 3;
            break;
        case fp::une:
            code = 4;
            break;
        case fp::uge:
            code = 5;
            break;
        case fp::ugt:
            code = 6;
            break;
        case fp::ord:
            code = 7;
            break;
        case fp::ogt:
            code = 1;
            swap = true;
            break;
        case fp::oge:
            code = 2;
            swap = true;
            break;
        case fp::ult:
            code = 6;
            swap = true;
            break;
        case fp::ule:
            code = 5;
            swap = true;
            break;
        default:
            code = 0;
            break; // one and ueq are scalarized before selection
        }
        reg r = copy(swap ? b : a);
        emit(make(single ? op::cmpps : op::cmppd,
                  {use_def(r, 16), use(swap ? a : b, 16), imm(code, 1)}));
        return r;
    }

    std::expected<void, std::string> select_vector_cast(const lil::instruction& i, reg v) {
        const lil::type* from = i.operand(0)->ty();
        const lil::type* to = i.ty();
        switch (i.op()) {
        case lil::opcode::bitcast:
            values_[&i] = copy(v);
            return {};
        case lil::opcode::sitofp: {
            reg r = fresh_vector(vsize(v));
            emit(make(op::cvtdq2ps, {def(r, vsize(v)), use(v, vsize(v))}));
            values_[&i] = r;
            return {};
        }
        case lil::opcode::fptosi: {
            reg r = fresh_vector(vsize(v));
            emit(make(op::cvttps2dq, {def(r, vsize(v)), use(v, vsize(v))}));
            values_[&i] = r;
            return {};
        }
        case lil::opcode::sext:
            values_[&i] = copy(v); // a mask lane is already all ones or zeros
            return {};
        case lil::opcode::zext: {
            u32 w = lane_bits(from);
            if (w == 8) {
                values_[&i] = packed(op::pand, v, splat_constant(1, 8));
                return {};
            }
            reg r = copy(v);
            emit(make(lane_op(op::psrlw, op::psrlw, op::psrld, op::psrlq, w),
                      {use_def(r, 16), imm(w - 1, 1)}));
            values_[&i] = r;
            return {};
        }
        case lil::opcode::trunc: {
            // The low bit of each lane, spread over the lane.
            u32 w = lane_bits(to);
            reg r = copy(v);
            emit(make(w == 16 ? op::psllw : op::pslld, {use_def(r, 16), imm(w - 1, 1)}));
            emit(make(w == 16 ? op::psraw : op::psrad, {use_def(r, 16), imm(w - 1, 1)}));
            values_[&i] = r;
            return {};
        }
        default:
            return fail("unsupported vector conversion");
        }
    }

    /// A 16-byte stack slot and a register holding its address.
    reg vector_slot(u64 size = 16) {
        i32 frame = fn_->add_frame_object(size, 16);
        mir::memory m;
        m.frame = frame;
        reg r = fresh();
        emit(make(op::lea, {def(r), operand::mem_ref(m, 8)}));
        return r;
    }

    /// The lane of a vector constant index, or nothing for a variable one. An index past the
    /// end gives poison, so any lane will do: the index wraps.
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
        reg n = extend(*k, value_width(index->ty()), false);
        reg wrapped = copy(n);
        emit(make(op::and_, {use_def(wrapped), imm(static_cast<i64>(count - 1), 8)}));
        if (lane_bytes > 1) {
            emit(make(op::imul, {def(wrapped), use(wrapped), imm(lane_bytes, 4)}));
        }
        reg address = copy(base);
        emit(make(op::add, {use_def(address), use(wrapped)}));
        return address;
    }

    /// Loads a lane of vector type t from memory as its scalar value (a mask lane as an i1).
    reg load_lane(const lil::type* t, reg address, i32 disp) {
        u32 w = lane_bits(t);
        const lil::type* e = t->element();
        if (e->is_float()) {
            reg r = fresh_xmm();
            emit(make(op::movq, {def(r, static_cast<u8>(w / 8)),
                                 mem(address, disp, static_cast<u8>(w / 8))}));
            return r;
        }
        reg r = load_bytes(address, disp, w / 8);
        if (e->is_bool()) {
            emit(make(op::and_, {use_def(r, 4), imm(1, 4)}));
        }
        return r;
    }

    /// Stores a scalar as a lane of vector type t (an i1 as a whole mask lane).
    void store_lane(const lil::type* t, reg address, i32 disp, reg v) {
        u32 w = lane_bits(t);
        const lil::type* e = t->element();
        if (e->is_float()) {
            emit(make(op::movq, {mem(address, disp, static_cast<u8>(w / 8)),
                                 use(v, static_cast<u8>(w / 8))}));
            return;
        }
        reg x = v;
        if (e->is_bool()) {
            x = fresh();
            emit(make(op::movzx, {def(x), use(v, 1)}));
            emit(make(op::and_, {use_def(x, 4), imm(1, 4)}));
            emit(make(op::neg, {use_def(x)}));
        }
        store_bytes(address, disp, w / 8, x);
    }

    std::expected<void, std::string> select_extract(const lil::instruction& i, reg v) {
        const lil::type* t = i.operand(0)->ty();
        u32 w = lane_bits(t);
        const lil::type* e = t->element();
        std::optional<u64> lane = constant_lane(i.operand(1), t->count());
        if (lane && !e->is_bool() && ymm_type(t)) {
            // The half that holds the lane, as a 128-bit vector.
            u64 half = t->count() / 2;
            if (*lane >= half) {
                reg high = fresh_vector();
                emit(make(op::vextracti128, {def(high, 16), use(v, 32), imm(1, 1)}));
                v = high;
                *lane -= half;
            }
        }
        if (lane && !e->is_bool() && w >= 16) {
            if (w == 16) {
                reg r = fresh();
                emit(make(op::pextrw, {def(r, 4), use(v, 16), imm(static_cast<i64>(*lane), 1)}));
                values_[&i] = r;
                return {};
            }
            // Bring the lane to the bottom, then take the low 32 or 64 bits.
            reg low = v;
            if (*lane != 0) {
                low = fresh_vector();
                i64 order = w == 32 ? static_cast<i64>(*lane) : (*lane == 1 ? 0xee : 0x44);
                emit(make(op::pshufd, {def(low, 16), use(v, 16), imm(order, 1)}));
            }
            u8 bytes = static_cast<u8>(w / 8);
            reg r = e->is_float() ? fresh_xmm() : fresh();
            emit(make(op::movq, {def(r, bytes), use(low, bytes)}));
            values_[&i] = r;
            return {};
        }
        // Through memory: the vector to a slot, then the lane back.
        u8 size = vsize(v);
        reg slot = vector_slot(size);
        emit(make(op::movups, {mem(slot, 0, size), use(v, size)}));
        if (lane) {
            values_[&i] = load_lane(t, slot, static_cast<i32>(*lane * (w / 8)));
            return {};
        }
        auto address = lane_address(slot, i.operand(1), t->count(), w / 8);
        if (!address) {
            return std::unexpected(address.error());
        }
        values_[&i] = load_lane(t, *address, 0);
        return {};
    }

    /// Whether i inserts lane 0 into a poison vector, as for a splat: the other lanes may hold
    /// anything, so a move to the bottom of a register makes the vector.
    static bool fresh_lane_zero(const lil::instruction& i) {
        return i.op() == lil::opcode::insertelement &&
               i.operand(0)->kind() == lil::value_kind::constant_poison &&
               constant_lane(i.operand(2), i.ty()->count()) == 0 && !i.ty()->element()->is_bool();
    }

    std::expected<void, std::string> select_insert(const lil::instruction& i, reg v, reg x) {
        const lil::type* t = i.ty();
        u32 w = lane_bits(t);
        u8 size = vector_size(t);
        std::optional<u64> lane = constant_lane(i.operand(2), t->count());
        if (fresh_lane_zero(i)) {
            // Lane 0 of a new vector, as for a splat: the other lanes may hold anything.
            reg r = fresh_vector(size);
            bool from_xmm = t->element()->is_float();
            u8 bytes = from_xmm || w == 64 ? 8 : 4;
            emit(make(op::movq, {def(r, bytes), use(x, bytes)}));
            values_[&i] = r;
            return {};
        }
        reg slot = vector_slot(size);
        emit(make(op::movups, {mem(slot, 0, size), use(v, size)}));
        if (lane) {
            store_lane(t, slot, static_cast<i32>(*lane * (w / 8)), x);
        } else {
            auto address = lane_address(slot, i.operand(2), t->count(), w / 8);
            if (!address) {
                return std::unexpected(address.error());
            }
            store_lane(t, *address, 0, x);
        }
        reg r = fresh_vector(size);
        emit(make(op::movups, {def(r, size), mem(slot, 0, size)}));
        values_[&i] = r;
        return {};
    }

    /// The shuffle mask of i: a lane number below 2 * count, or -1 for poison.
    static std::vector<i64> shuffle_mask(const lil::instruction& i) {
        std::vector<i64> mask;
        const lil::value* m = i.operand(2);
        for (usize n = 0; n < i.ty()->count(); ++n) {
            const lil::value* lane = m->kind() == lil::value_kind::constant_vector
                                         ? static_cast<const lil::constant_vector*>(m)->element(n)
                                         : m;
            mask.push_back(
                lane->kind() == lil::value_kind::constant_int
                    ? static_cast<i64>(static_cast<const lil::constant_int*>(lane)->get().low_u64())
                    : -1);
        }
        return mask;
    }

    /// A shuffle whose result has another lane count than its operands. Half of a ymm
    /// register is one vextracti128; anything else goes through memory.
    std::expected<void, std::string> select_resizing_shuffle(const lil::instruction& i, reg a,
                                                             reg b, const std::vector<i64>& mask) {
        const lil::type* source_type = i.operand(0)->ty();
        u8 source_size = vector_size(source_type);
        u8 size = vector_size(i.ty());
        auto source_count = static_cast<i64>(source_type->count());
        if (source_size == 32 && size == 16) {
            for (i64 half : {i64{0}, source_count / 2}) {
                bool picks_half = true;
                for (usize n = 0; n < mask.size(); ++n) {
                    picks_half =
                        picks_half && (mask[n] < 0 || mask[n] == half + static_cast<i64>(n));
                }
                if (picks_half) {
                    reg r = fresh_vector(16);
                    emit(make(op::vextracti128,
                              {def(r, 16), use(a, 32), imm(half != 0 ? 1 : 0, 1)}));
                    values_[&i] = r;
                    return {};
                }
            }
        }
        reg sources = vector_slot(2U * source_size);
        for (auto [src, offset] : {std::pair{a, 0}, std::pair{b, static_cast<i32>(source_size)}}) {
            if (src != mir::no_reg) {
                emit(make(op::movups, {mem(sources, offset, source_size), use(src, source_size)}));
            }
        }
        reg result = vector_slot(size);
        u32 bytes = lane_bits(i.ty()) / 8;
        for (usize n = 0; n < mask.size(); ++n) {
            if (mask[n] < 0) {
                continue;
            }
            reg lane = load_bytes(sources, static_cast<i32>(mask[n] * bytes), bytes);
            store_bytes(result, static_cast<i32>(n * bytes), bytes, lane);
        }
        reg r = fresh_vector(size);
        emit(make(op::movups, {def(r, size), mem(result, 0, size)}));
        values_[&i] = r;
        return {};
    }

    std::expected<void, std::string> select_shuffle(const lil::instruction& i, reg a, reg b) {
        const lil::type* t = i.ty();
        u8 size = vector_size(t);
        // A poison operand has no register; lanes picked from it may hold anything.
        if (a == mir::no_reg) {
            a = vector_constant(std::vector<u8>(size, 0));
        }
        auto count = static_cast<i64>(t->count());
        u32 w = lane_bits(t);
        std::vector<i64> mask = shuffle_mask(i);
        if (static_cast<i64>(i.operand(0)->ty()->count()) != count) {
            return select_resizing_shuffle(i, a, b, mask);
        }
        // Every lane picked comes from one source, at a lane number below limit.
        auto from = [&](bool second, i64 limit) {
            return std::ranges::all_of(mask, [&](i64 k) {
                return k < 0 || (second ? k >= count && k - count < limit : k < limit);
            });
        };
        bool second = !from(false, count);
        reg source = second && b != mir::no_reg ? b : a;
        bool one_source = from(second, count);
        auto lane_of = [&](usize n) { return mask[n] < 0 ? -1 : mask[n] % count; };
        // The lanes of the result that may be picked: all, or the low half of a ymm register
        // when the high half is poison.
        i64 used = count;
        if (size == 32 && one_source) {
            i64 half = count / 2;
            bool high_poison =
                std::ranges::all_of(mask | std::views::drop(half), [](i64 k) { return k < 0; });
            bool high_to_low = high_poison;
            bool broadcast = true;
            for (i64 n = 0; n < count; ++n) {
                i64 k = lane_of(static_cast<usize>(n));
                high_to_low = high_to_low && (n >= half || k < 0 || k == n + half);
                broadcast = broadcast && k <= 0;
            }
            if (broadcast) {
                // Lane 0 everywhere, as in a splat.
                op o = lane_op(op::vpbroadcastb, op::vpbroadcastw, op::vpbroadcastd,
                               op::vpbroadcastq, w);
                reg r = fresh_vector(32);
                emit(make(o, {def(r, 32), use(source, 16)}));
                values_[&i] = r;
                return {};
            }
            if (high_to_low) {
                // The high half moved down, as in a reduction.
                reg r = fresh_vector(32);
                emit(make(op::vextracti128, {def(r, 16), use(source, 32), imm(1, 1)}));
                values_[&i] = r;
                return {};
            }
            if (high_poison && from(second, half)) {
                used = half; // within the low halves: a 128-bit shuffle
            }
        }
        // One source, lanes of 32 or 64 bits within 128 bits: pshufd.
        if (w >= 32 && one_source && used * w == 128) {
            i64 order = 0;
            for (i64 n = 0; n < used; ++n) {
                i64 k = std::max<i64>(lane_of(static_cast<usize>(n)), 0);
                if (w == 32) {
                    order |= k << (2 * n);
                } else {
                    order |= (2 * k) << (4 * n);
                    order |= (2 * k + 1) << (4 * n + 2);
                }
            }
            reg r = fresh_vector(size);
            emit(make(op::pshufd, {def(r, 16), use(source, 16), imm(order, 1)}));
            values_[&i] = r;
            return {};
        }
        // Otherwise through memory: a then b in one slot, lane by lane into the result.
        reg sources = vector_slot(2U * size);
        for (auto [src, offset] : {std::pair{a, 0}, std::pair{b, static_cast<i32>(size)}}) {
            if (src != mir::no_reg) {
                emit(make(op::movups, {mem(sources, offset, size), use(src, size)}));
            }
        }
        reg result = vector_slot(size);
        u32 bytes = w / 8;
        for (usize n = 0; n < mask.size(); ++n) {
            if (mask[n] < 0) {
                continue;
            }
            reg lane = load_bytes(sources, static_cast<i32>(mask[n] * bytes), bytes);
            store_bytes(result, static_cast<i32>(n * bytes), bytes, lane);
        }
        reg r = fresh_vector(size);
        emit(make(op::movups, {def(r, size), mem(result, 0, size)}));
        values_[&i] = r;
        return {};
    }

    std::expected<void, std::string> select_float_binary(const lil::instruction& i) {
        if (i.op() == lil::opcode::frem) {
            return fail("the O0 x86-64 backend does not support 'frem' yet");
        }
        auto a = value_reg(i.operand(0));
        auto b = value_reg(i.operand(1));
        if (!a || !b) {
            return fail(!a ? a.error() : b.error());
        }
        u8 size = float_size(i.ty());
        op o = i.op() == lil::opcode::fadd   ? op::addf
               : i.op() == lil::opcode::fsub ? op::subf
               : i.op() == lil::opcode::fmul ? op::mulf
                                             : op::divf;
        reg r = copy(*a);
        emit(make(o, {use_def(r, size), use(*b, size)}));
        values_[&i] = r;
        return {};
    }

    /// fneg flips the sign bit, in a general-purpose register.
    std::expected<void, std::string> select_fneg(const lil::instruction& i) {
        auto a = value_reg(i.operand(0));
        if (!a) {
            return std::unexpected(a.error());
        }
        reg r = to_gpr(*a);
        reg mask = fresh();
        i64 sign = float_size(i.ty()) == 4 ? i64{0x80000000} : static_cast<i64>(u64{1} << 63);
        emit(make(op::mov, {def(mask), imm(sign)}));
        emit(make(op::xor_, {use_def(r), use(mask)}));
        values_[&i] = from_gpr(r);
        return {};
    }

    /// ucomis sets ZF, PF and CF; unordered sets all three. Each predicate is one or two
    /// conditions, with the operands swapped where that turns "less" into "above".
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
        using fp = lil::float_predicate;
        fp p = i.float_pred();
        bool swap = p == fp::olt || p == fp::ole || p == fp::ugt || p == fp::uge;
        u8 size = float_size(t);
        emit(make(op::ucomif, {use(swap ? *b : *a, size), use(swap ? *a : *b, size)}));
        reg r = fresh();
        auto set = [&](reg target, cond c) { emit(make_cond(op::setcc, c, {def(target, 1)})); };
        switch (p) {
        case fp::oeq:
        case fp::une: {
            bool eq = p == fp::oeq;
            set(r, eq ? cond::e : cond::ne);
            reg parity = fresh();
            set(parity, eq ? cond::np : cond::p);
            emit(make(eq ? op::and_ : op::or_, {use_def(r, 1), use(parity, 1)}));
            break;
        }
        case fp::one:
            set(r, cond::ne);
            break;
        case fp::ueq:
            set(r, cond::e);
            break;
        case fp::ogt:
        case fp::olt:
            set(r, cond::a);
            break;
        case fp::oge:
        case fp::ole:
            set(r, cond::ae);
            break;
        case fp::ult:
        case fp::ugt:
            set(r, cond::b);
            break;
        case fp::ule:
        case fp::uge:
            set(r, cond::be);
            break;
        case fp::ord:
            set(r, cond::np);
            break;
        case fp::uno:
            set(r, cond::p);
            break;
        }
        values_[&i] = r;
        return {};
    }

    /// Starts a new block and returns its index.
    u32 new_block(const std::string& suffix) {
        return fn_->add_block(fn_->blocks()[block_].name + "." + suffix);
    }

    std::expected<void, std::string> select_float_cast(const lil::instruction& i, reg v) {
        const lil::type* from = i.operand(0)->ty();
        const lil::type* to = i.ty();
        switch (i.op()) {
        case lil::opcode::fpext:
        case lil::opcode::fptrunc: {
            reg r = fresh_xmm();
            emit(make(op::cvtf2f, {def(r, float_size(to)), use(v, float_size(from))}));
            values_[&i] = r;
            return {};
        }
        case lil::opcode::sitofp:
        case lil::opcode::uitofp: {
            bool sign = i.op() == lil::opcode::sitofp;
            u32 width = value_width(from);
            reg x = extend(v, width, sign);
            u8 size = float_size(to);
            reg r = fresh_xmm();
            if (sign || width < 64) {
                // Zero-extended values below 64 bits are non-negative as signed numbers.
                emit(make(op::cvtsi2f, {def(r, size), use(x)}));
                values_[&i] = r;
                return {};
            }
            // u64 with the top bit set: halve it (keeping the low bit for rounding), convert,
            // and double.
            u32 small = new_block("small");
            u32 big = new_block("big");
            u32 done = new_block("converted");
            emit(make(op::test, {use(x), use(x)}));
            emit(make_cond(op::jcc, cond::s, {operand::block_ref(big)}));
            emit(make(op::jmp, {operand::block_ref(small)}));
            block_ = small;
            emit(make(op::cvtsi2f, {def(r, size), use(x)}));
            emit(make(op::jmp, {operand::block_ref(done)}));
            block_ = big;
            reg half = copy(x);
            emit(make(op::shr, {use_def(half), imm(1, 1)}));
            reg low = copy(x);
            emit(make(op::and_, {use_def(low), imm(1)}));
            emit(make(op::or_, {use_def(half), use(low)}));
            emit(make(op::cvtsi2f, {def(r, size), use(half)}));
            emit(make(op::addf, {use_def(r, size), use(r, size)}));
            emit(make(op::jmp, {operand::block_ref(done)}));
            block_ = done;
            values_[&i] = r;
            return {};
        }
        case lil::opcode::fptosi:
        case lil::opcode::fptoui: {
            u8 size = float_size(from);
            u32 width = value_width(to);
            if (i.op() == lil::opcode::fptosi || width < 64) {
                // In-range results fit in a signed 64-bit conversion; others are poison.
                reg r = fresh();
                emit(make(op::cvttf2si, {def(r), use(v, size)}));
                values_[&i] = r;
                return {};
            }
            // u64 at or above 2^63: subtract 2^63 first, then set the top bit.
            reg r = fresh();
            reg limit_bits = fresh();
            i64 limit = size == 4 ? i64{0x5f000000} : i64{0x43e0000000000000};
            emit(make(op::mov, {def(limit_bits), imm(limit)}));
            reg limit_reg = from_gpr(limit_bits);
            u32 small = new_block("small");
            u32 big = new_block("big");
            u32 done = new_block("converted");
            emit(make(op::ucomif, {use(v, size), use(limit_reg, size)}));
            emit(make_cond(op::jcc, cond::ae, {operand::block_ref(big)}));
            emit(make(op::jmp, {operand::block_ref(small)}));
            block_ = small;
            emit(make(op::cvttf2si, {def(r), use(v, size)}));
            emit(make(op::jmp, {operand::block_ref(done)}));
            block_ = big;
            reg reduced = copy(v);
            emit(make(op::subf, {use_def(reduced, size), use(limit_reg, size)}));
            emit(make(op::cvttf2si, {def(r), use(reduced, size)}));
            reg top = fresh();
            emit(make(op::mov, {def(top), imm(static_cast<i64>(u64{1} << 63))}));
            emit(make(op::xor_, {use_def(r), use(top)}));
            emit(make(op::jmp, {operand::block_ref(done)}));
            block_ = done;
            values_[&i] = r;
            return {};
        }
        default:
            return fail("unsupported float cast");
        }
    }

    static cond condition(lil::int_predicate p) {
        switch (p) {
        case lil::int_predicate::eq:
            return cond::e;
        case lil::int_predicate::ne:
            return cond::ne;
        case lil::int_predicate::ult:
            return cond::b;
        case lil::int_predicate::ule:
            return cond::be;
        case lil::int_predicate::ugt:
            return cond::a;
        case lil::int_predicate::uge:
            return cond::ae;
        case lil::int_predicate::slt:
            return cond::l;
        case lil::int_predicate::sle:
            return cond::le;
        case lil::int_predicate::sgt:
            return cond::g;
        case lil::int_predicate::sge:
            return cond::ge;
        }
        return cond::e;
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
        const auto* folded = dynamic_cast_and(i.operand(0));
        auto a = folded != nullptr && folds_into_test(*folded) ? value_reg(folded->operand(0))
                                                               : value_reg(i.operand(0));
        if (!a) {
            return std::unexpected(a.error());
        }
        const auto* masked_and = dynamic_cast_and(i.operand(0));
        reg x =
            masked_and != nullptr && folds_into_test(*masked_and) ? *a : extend(*a, width, sign);
        // A constant compares as an immediate: its value extended the way x was.
        std::optional<i64> k;
        if (i.operand(1)->kind() == lil::value_kind::constant_int && width <= 64) {
            const apint& c = static_cast<const lil::constant_int*>(i.operand(1))->get();
            i64 ext = (sign ? c.sext_or_trunc(64) : c.zext_or_trunc(64)).low_i64();
            if (ext >= INT32_MIN && ext <= INT32_MAX) {
                k = ext;
            }
        }
        const auto* masked = dynamic_cast_and(i.operand(0));
        if (masked != nullptr && folds_into_test(*masked)) {
            // (a & mask) == 0: test the mask's bits of a.
            auto source = value_reg(masked->operand(0));
            if (!source) {
                return std::unexpected(source.error());
            }
            emit(make(op::test, {use(*source), imm(*test_mask(*masked))}));
        } else if (k && *k == 0) {
            emit(make(op::test, {use(x), use(x)})); // like cmp x, 0, one byte shorter
        } else if (k) {
            emit(make(op::cmp, {use(x), imm(*k)}));
        } else {
            auto b = value_reg(i.operand(1));
            if (!b) {
                return std::unexpected(b.error());
            }
            reg y = extend(*b, width, sign);
            emit(make(op::cmp, {use(x), use(y)}));
        }
        if (fuses_into_branch(i)) {
            fused_branch_ = i.parent()->terminator();
            fused_condition_ = condition(p);
            return {};
        }
        reg r = fresh();
        emit(make_cond(op::setcc, condition(p), {def(r, 1)}));
        values_[&i] = r;
        return {};
    }

    std::expected<void, std::string> select_cast(const lil::instruction& i) {
        const lil::type* from = i.operand(0)->ty();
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
            reg r = fresh_for(i.ty());
            move(r, *v);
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
        case lil::opcode::sitofp:
        case lil::opcode::uitofp:
        case lil::opcode::fptosi:
        case lil::opcode::fptoui:
            if (auto r = check_type(i.ty()); !r) {
                return r;
            }
            return select_float_cast(i, *v);
        default:
            return fail("the O0 x86-64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' yet");
        }
    }

    std::expected<u8, std::string> access_size(const lil::type* t) {
        if (auto r = check_type(t); !r) {
            return std::unexpected(r.error());
        }
        return static_cast<u8>(module_.layout().store_size(t));
    }

    std::expected<void, std::string> select_memory(const lil::instruction& i) {
        switch (i.op()) {
        case lil::opcode::alloca: {
            const lil::data_layout& layout = module_.layout();
            u64 align = std::max(i.align(), layout.alignment(i.aux_type()));
            i32 frame =
                fn_->add_frame_object(std::max<u64>(layout.alloc_size(i.aux_type()), 1), align);
            mir::memory m;
            m.frame = frame;
            reg r = fresh();
            emit(make(op::lea, {def(r), operand::mem_ref(m, 8)}));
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
                copy_bytes(r, 0, *p, 0, module_.layout().alloc_size(i.ty()));
                values_[&i] = r;
                return {};
            }
            if (is_whole_xmm(i.ty())) {
                u8 bytes = is_f128(i.ty()) ? 16 : vector_size(i.ty());
                reg r = fresh_vector(bytes);
                emit(make(op::movups, {def(r, bytes), mem(*p, 0, bytes)}));
                values_[&i] = r;
                return {};
            }
            auto size = access_size(i.ty());
            if (!size) {
                return std::unexpected(size.error());
            }
            if (is_half(i.ty())) {
                values_[&i] = from_gpr(load_bytes(*p, 0, 2));
                return {};
            }
            if (is_sse_float(i.ty())) {
                reg r = fresh_xmm();
                emit(make(op::movq, {def(r, *size), mem(*p, 0, *size)}));
                values_[&i] = r;
                return {};
            }
            values_[&i] = load_bytes(*p, 0, *size);
            return {};
        }
        case lil::opcode::store: {
            const lil::type* t = i.operand(0)->ty();
            if (t->is_aggregate()) {
                auto v = value_reg(i.operand(0));
                auto p = value_reg(i.operand(1));
                if (!v || !p) {
                    return fail(!v ? v.error() : p.error());
                }
                copy_bytes(*p, 0, *v, 0, module_.layout().alloc_size(t));
                return {};
            }
            if (is_whole_xmm(t)) {
                auto v = value_reg(i.operand(0));
                auto p = value_reg(i.operand(1));
                if (!v || !p) {
                    return fail(!v ? v.error() : p.error());
                }
                u8 bytes = is_f128(t) ? 16 : vector_size(t);
                emit(make(op::movups, {mem(*p, 0, bytes), use(*v, bytes)}));
                return {};
            }
            auto size = access_size(t);
            auto v = value_reg(i.operand(0));
            auto p = value_reg(i.operand(1));
            if (!size || !v || !p) {
                return fail(!size ? size.error() : !v ? v.error() : p.error());
            }
            if (is_half(t)) {
                store_bytes(*p, 0, 2, to_gpr(*v));
                return {};
            }
            if (is_sse_float(t)) {
                emit(make(op::movq, {mem(*p, 0, *size), use(*v, *size)}));
                return {};
            }
            // Memory gets the value zero-extended to whole bytes.
            reg x = *v;
            if (value_width(t) < 8u * *size) {
                x = extend(*v, value_width(t), false);
            }
            store_bytes(*p, 0, *size, x);
            return {};
        }
        case lil::opcode::ptradd: {
            auto p = value_reg(i.operand(0));
            if (auto k = immediate_of(i.operand(1)); k && p) {
                reg r = copy(*p);
                emit(make(op::add, {use_def(r), operand::immediate(*k, 8)}));
                values_[&i] = r;
                return {};
            }
            auto offset = value_reg(i.operand(1));
            if (!p || !offset) {
                return fail(!p ? p.error() : offset.error());
            }
            reg r = copy(*p);
            emit(make(op::add, {use_def(r), use(*offset)}));
            values_[&i] = r;
            return {};
        }
        default:
            return fail("unsupported memory operation");
        }
    }

    /// The SysV register save area of a variadic function: the six integer argument registers,
    /// then the eight float ones, stored on entry for va_start and the va_arg code to read.
    void save_argument_registers() {
        va_save_area_ = fn_->add_frame_object(176, 16);
        mir::memory m;
        m.frame = va_save_area_;
        for (usize n = 0; n < std::size(argument_registers); ++n) {
            m.disp = static_cast<i32>(8 * n);
            emit(make(op::mov, {operand::mem_ref(m, 8), use(argument_registers[n])}));
        }
        for (usize n = 0; n < std::size(float_argument_registers); ++n) {
            m.disp = static_cast<i32>(48 + 16 * n);
            emit(make(op::movups, {operand::mem_ref(m, 16),
                                   operand::use_reg(float_argument_registers[n], 16)}));
        }
    }

    /// va_start: fills the SysV va_list { u32 gp_offset; u32 fp_offset; void*
    /// overflow_arg_area; void* reg_save_area; } at the argument's address.
    std::expected<void, std::string> select_va_start(const lil::instruction& i) {
        if (va_save_area_ < 0) {
            return fail("va_start outside a variadic function");
        }
        auto list = value_reg(i.call_arg(0));
        if (!list) {
            return std::unexpected(list.error());
        }
        reg gp = fresh();
        emit(make(op::mov, {def(gp, 4), imm(static_cast<i64>(8 * va_named_int_), 4)}));
        emit(make(op::mov, {mem(*list, 0, 4), use(gp, 4)}));
        reg fp = fresh();
        emit(make(op::mov, {def(fp, 4), imm(static_cast<i64>(48 + 16 * va_named_float_), 4)}));
        emit(make(op::mov, {mem(*list, 4, 4), use(fp, 4)}));
        reg overflow = fresh();
        emit(make(op::lea,
                  {def(overflow), mem(rbp, static_cast<i32>(16 + 8 * va_named_stack_), 8)}));
        emit(make(op::mov, {mem(*list, 8, 8), use(overflow)}));
        mir::memory save;
        save.frame = va_save_area_;
        reg area = fresh();
        emit(make(op::lea, {def(area), operand::mem_ref(save, 8)}));
        emit(make(op::mov, {mem(*list, 16, 8), use(area)}));
        return {};
    }

    /// @alpine.cpuid: cpuid writes eax, ebx, ecx and edx. rbx is callee-saved, so its value is
    /// kept in a register meanwhile.
    std::expected<void, std::string> select_cpuid(const lil::instruction& i) {
        auto leaf = value_reg(i.call_arg(0));
        if (!leaf) {
            return std::unexpected(leaf.error());
        }
        auto subleaf = value_reg(i.call_arg(1));
        if (!subleaf) {
            return std::unexpected(subleaf.error());
        }
        u64 which = static_cast<const lil::constant_int*>(i.call_arg(2))->get().low_u64();
        constexpr reg results[] = {rax, rbx, rcx, rdx};
        reg kept = fresh();
        emit(make(op::mov, {def(kept), use(rbx)}));
        emit(make(op::mov, {def(rax, 4), use(*leaf, 4)}));
        emit(make(op::mov, {def(rcx, 4), use(*subleaf, 4)}));
        mir::instr c = make(op::cpuid, {});
        c.implicit_uses = {rax, rcx};
        c.implicit_defs = {rax, rbx, rcx, rdx};
        emit(std::move(c));
        reg r = fresh();
        emit(make(op::mov, {def(r, 4), use(results[which], 4)}));
        emit(make(op::mov, {def(rbx), use(kept)}));
        values_[&i] = r;
        return {};
    }

    /// @alpine.xgetbv: xgetbv reads the register ecx names into edx:eax.
    std::expected<void, std::string> select_xgetbv(const lil::instruction& i) {
        auto index = value_reg(i.call_arg(0));
        if (!index) {
            return std::unexpected(index.error());
        }
        emit(make(op::mov, {def(rcx, 4), use(*index, 4)}));
        mir::instr x = make(op::xgetbv, {});
        x.implicit_uses = {rcx};
        x.implicit_defs = {rax, rdx};
        emit(std::move(x));
        reg low = fresh();
        emit(make(op::mov, {def(low, 4), use(rax, 4)}));
        reg r = fresh();
        emit(make(op::mov, {def(r), use(rdx)}));
        emit(make(op::shl, {use_def(r), imm(32, 1)}));
        emit(make(op::or_, {use_def(r), use(low)}));
        values_[&i] = r;
        return {};
    }

    std::expected<void, std::string> select_call(const lil::instruction& i) {
        if (i.callee()->kind() == lil::value_kind::function) {
            std::string_view name = i.callee()->name();
            if (name == lil::va_start_name) {
                return select_va_start(i);
            }
            if (name == lil::cpuid_name) {
                return select_cpuid(i);
            }
            if (name == lil::xgetbv_name) {
                return select_xgetbv(i);
            }
            if (name == lil::aarch64_id_reg_name) {
                return fail("the x86-64 backend does not support AArch64 CPU identification");
            }
            if (name == lil::cpu_at_least_name) {
                reg r = fresh();
                bool known = module_.cpu().level >=
                             static_cast<const lil::constant_int*>(i.call_arg(0))->get().low_u64();
                emit(make(op::mov, {def(r, 4), imm(known ? 1 : 0, 4)}));
                values_[&i] = r;
                return {};
            }
        }
        std::vector<reg> args;
        std::vector<reg> highs; // the high halves of wide arguments, or no_reg
        bool carries_ymm = ymm_type(i.ty());
        for (usize a = 0; a < i.call_arg_count(); ++a) {
            const lil::type* t = i.call_arg(a)->ty();
            if (auto r = check_type(t); !r) {
                return r;
            }
            if (is_wide(t)) {
                auto w = wide(i.call_arg(a));
                if (!w) {
                    return std::unexpected(w.error());
                }
                args.push_back((*w)[0]);
                highs.push_back((*w)[1]);
                continue;
            }
            auto v = value_reg(i.call_arg(a));
            if (!v) {
                return std::unexpected(v.error());
            }
            args.push_back(*v);
            highs.push_back(mir::no_reg);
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
        mir::instr call = target
                              ? make(op::call, {use(*target)})
                              : make(op::call, {operand::symbol_ref(out_.symbol(callee->name()))});
        usize next_int = 0;
        usize next_float = 0;
        usize next_stack = 0;
        reg result_address = mir::no_reg;
        aggregate_class result_class;
        if (i.ty()->is_aggregate()) {
            if (auto r = check_type(i.ty()); !r) {
                return r;
            }
            result_class = classify(i.ty(), module_.layout());
            result_address = aggregate_slot(i.ty());
            if (result_class.memory) {
                reg r = argument_registers[next_int++];
                emit(make(op::mov, {def(r), use(result_address)}));
                call.implicit_uses.push_back(r);
            }
        }
        for (usize a = 0; a < args.size(); ++a) {
            const lil::type* t = i.call_arg(a)->ty();
            if (t->is_aggregate()) {
                aggregate_class c = classify(t, module_.layout());
                if (fits(c, next_int, next_float)) {
                    std::vector<reg> used;
                    load_parts(c, args[a], std::span(argument_registers).subspan(next_int),
                               std::span(float_argument_registers).subspan(next_float), used);
                    for (reg r : used) {
                        (is_xmm(r) ? next_float : next_int) += 1;
                        call.implicit_uses.push_back(r);
                    }
                } else {
                    usize slot = stack_slot(t, next_stack);
                    copy_bytes(rsp, static_cast<i32>(8 * slot), args[a], 0,
                               round_up(module_.layout().alloc_size(t), 8));
                }
            } else if (highs[a] != mir::no_reg) {
                // A wide integer takes two registers, or two 16-byte aligned stack slots.
                if (next_int + 2 <= std::size(argument_registers)) {
                    for (reg part : {args[a], highs[a]}) {
                        reg r = argument_registers[next_int++];
                        emit(make(op::mov, {def(r), use(part)}));
                        call.implicit_uses.push_back(r);
                    }
                } else {
                    next_stack += next_stack % 2;
                    for (reg part : {args[a], highs[a]}) {
                        emit(make(op::mov,
                                  {mem(rsp, static_cast<i32>(8 * next_stack++), 8), use(part)}));
                    }
                }
            } else if (is_whole_xmm(t)) {
                u8 bytes = is_f128(t) ? 16 : vector_size(t);
                if (bytes == 32) {
                    carries_ymm = true;
                }
                if (next_float >= std::size(float_argument_registers)) {
                    usize slots = bytes / 8;
                    next_stack = round_up(next_stack, slots);
                    fn_->require_stack_alignment(bytes);
                    emit(make(op::movups, {mem(rsp, static_cast<i32>(8 * next_stack), bytes),
                                           use(args[a], bytes)}));
                    next_stack += slots;
                    continue;
                }
                reg x = float_argument_registers[next_float++];
                emit(make(op::movups, {operand::def_reg(x, bytes), use(args[a], bytes)}));
                call.implicit_uses.push_back(x);
            } else if (is_sse_float(t) && next_float < std::size(float_argument_registers)) {
                reg x = float_argument_registers[next_float++];
                u8 size = float_size(t);
                emit(make(op::movq, {operand::def_reg(x, size), use(args[a], size)}));
                call.implicit_uses.push_back(x);
            } else if (!t->is_float() && next_int < std::size(argument_registers)) {
                reg r = argument_registers[next_int++];
                emit(make(op::mov, {def(r), use(args[a])}));
                call.implicit_uses.push_back(r);
            } else {
                emit(make(xmm_reg(args[a]) ? op::movq : op::mov,
                          {mem(rsp, static_cast<i32>(8 * next_stack++), 8), use(args[a])}));
            }
        }
        fn_->reserve_outgoing_args(8 * next_stack);
        // al holds the number of vector registers a variadic callee may have to save. A direct
        // call to a function that is not variadic does not need it.
        bool maybe_variadic = callee->kind() != lil::value_kind::function ||
                              static_cast<const lil::function*>(callee)->signature()->is_variadic();
        if (maybe_variadic) {
            emit(make(op::mov, {def(rax, 4), imm(static_cast<i64>(next_float), 4)}));
            call.implicit_uses.push_back(rax);
        }
        call.implicit_defs = {rax, rcx, rdx, rsi, rdi, r8, r9, r10, r11};
        for (u8 n = 0; n < 16; ++n) {
            call.implicit_defs.push_back(xmm(n));
        }
        if (carries_ymm) {
            call.cond = ymm_marker;
        }
        emit(std::move(call));
        if (!i.ty()->is_void()) {
            if (result_address != mir::no_reg) {
                // Results in registers go to the slot: integers from rax then rdx, floats from
                // xmm0 then xmm1.
                std::array<reg, 2> ints{rax, rdx};
                std::array<reg, 2> floats{xmm(0), xmm(1)};
                usize next_int_result = 0;
                usize next_float_result = 0;
                for (u32 n = 0; n < result_class.count && !result_class.memory; ++n) {
                    if (whole_register(result_class, n)) {
                        reg whole = fresh_vector();
                        emit(make(op::movups, {def(whole, 16),
                                               operand::use_reg(floats[next_float_result++], 16)}));
                        emit(make(op::movups, {mem(result_address, static_cast<i32>(8 * n), 16),
                                               use(whole, 16)}));
                        ++n;
                        continue;
                    }
                    reg part = fresh();
                    if (result_class.parts[n] == eightbyte::integer) {
                        emit(make(op::mov, {def(part), use(ints[next_int_result++])}));
                    } else {
                        emit(make(op::movq,
                                  {def(part), operand::use_reg(floats[next_float_result++], 8)}));
                    }
                    emit(make(op::mov,
                              {mem(result_address, static_cast<i32>(8 * n), 8), use(part)}));
                }
                values_[&i] = result_address;
            } else if (is_whole_xmm(i.ty())) {
                u8 bytes = is_f128(i.ty()) ? 16 : vector_size(i.ty());
                reg r = fresh_vector(bytes);
                emit(make(op::movups, {def(r, bytes), operand::use_reg(xmm(0), bytes)}));
                values_[&i] = r;
            } else if (is_sse_float(i.ty())) {
                values_[&i] = from_xmm(0, float_size(i.ty()));
            } else if (is_wide(i.ty())) {
                values_[&i] = copy(rax);
                high_[&i] = copy(rdx);
            } else {
                reg r = fresh();
                emit(make(op::mov, {def(r), use(rax)}));
                values_[&i] = r;
            }
        }
        return {};
    }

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
            auto v = value_reg(arg.get());
            if (!v) {
                return std::unexpected(v.error());
            }
            temporaries.emplace_back(values_.at(param), copy(*v)); // parallel copy: read all first
        }
        for (const auto& [destination, value] : temporaries) {
            move(destination, value);
        }
        emit(make(op::jmp, {operand::block_ref(blocks_.at(dest))}));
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

    std::expected<void, std::string> select_terminator(const lil::instruction& i) {
        switch (i.op()) {
        case lil::opcode::ret: {
            mir::instr ret = make(op::ret, {});
            if (i.operand_count() == 1 && i.operand(0)->ty()->is_aggregate()) {
                const lil::type* t = i.operand(0)->ty();
                auto v = value_reg(i.operand(0));
                if (!v) {
                    return std::unexpected(v.error());
                }
                aggregate_class c = classify(t, module_.layout());
                if (c.memory) {
                    copy_bytes(result_address_, 0, *v, 0, module_.layout().alloc_size(t));
                    emit(make(op::mov, {def(rax), use(result_address_)}));
                    ret.implicit_uses = {rax};
                } else {
                    std::array<reg, 2> ints{rax, rdx};
                    std::array<reg, 2> floats{xmm(0), xmm(1)};
                    load_parts(c, *v, ints, floats, ret.implicit_uses);
                }
            } else if (i.operand_count() == 1 && is_wide(i.operand(0)->ty())) {
                auto w = wide(i.operand(0));
                if (!w) {
                    return std::unexpected(w.error());
                }
                emit(make(op::mov, {def(rax), use((*w)[0])}));
                emit(make(op::mov, {def(rdx), use((*w)[1])}));
                ret.implicit_uses = {rax, rdx};
            } else if (i.operand_count() == 1) {
                auto v = value_reg(i.operand(0));
                if (!v) {
                    return std::unexpected(v.error());
                }
                const lil::type* t = i.operand(0)->ty();
                if (is_whole_xmm(t)) {
                    u8 bytes = is_f128(t) ? 16 : vector_size(t);
                    emit(make(op::movups, {operand::def_reg(xmm(0), bytes), use(*v, bytes)}));
                    ret.cond = bytes == 32 ? ymm_marker : 0;
                    ret.implicit_uses.push_back(xmm(0));
                } else if (is_sse_float(t)) {
                    to_xmm(0, *v, float_size(t));
                    ret.implicit_uses.push_back(xmm(0));
                } else {
                    emit(make(op::mov, {def(rax), use(*v)}));
                    ret.implicit_uses.push_back(rax);
                }
            }
            emit(std::move(ret));
            return {};
        }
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
                auto v = value_reg(i.operand(0));
                if (!v) {
                    return std::unexpected(v.error());
                }
                emit(make(op::test, {use(*v, 1), imm(1, 1)}));
            }
            emit(make_cond(op::jcc, c, {operand::block_ref(*if_true)}));
            emit(make(op::jmp, {operand::block_ref(*if_false)}));
            return {};
        }
        case lil::opcode::switch_: {
            const lil::type* t = i.operand(0)->ty();
            if (auto r = check_type(t); !r) {
                return r;
            }
            if (is_wide(t)) {
                return select_wide_switch(i);
            }
            auto v = value_reg(i.operand(0));
            if (!v) {
                return std::unexpected(v.error());
            }
            u32 width = value_width(t);
            reg x = extend(*v, width, false);
            std::vector<u32> targets;
            for (usize c = 0; c <= i.case_count(); ++c) {
                auto b = edge_block(i, c);
                if (!b) {
                    return std::unexpected(b.error());
                }
                targets.push_back(*b);
            }
            for (usize c = 0; c < i.case_count(); ++c) {
                auto value = static_cast<i64>(i.case_value(c)->get().zext_or_trunc(64).low_u64());
                if (value >= INT32_MIN && value <= INT32_MAX) {
                    emit(make(op::cmp, {use(x), imm(value)}));
                } else {
                    reg k = fresh();
                    emit(make(op::mov, {def(k), imm(value)}));
                    emit(make(op::cmp, {use(x), use(k)}));
                }
                emit(make_cond(op::jcc, cond::e, {operand::block_ref(targets[c + 1])}));
            }
            emit(make(op::jmp, {operand::block_ref(targets[0])}));
            return {};
        }
        case lil::opcode::unreachable:
        case lil::opcode::trap:
            emit(make(op::ud2, {}));
            return {};
        default:
            return fail("unsupported terminator");
        }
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

    reg constant(u64 bits) {
        reg r = fresh();
        emit(make(op::mov, {def(r), imm(static_cast<i64>(bits))}));
        return r;
    }

    /// The two halves of a wide value. Constants are materialized into new registers.
    std::expected<pair, std::string> wide(const lil::value* v) {
        switch (v->kind()) {
        case lil::value_kind::constant_int: {
            apint x = static_cast<const lil::constant_int*>(v)->get().zext_or_trunc(128);
            return pair{constant(x.low_u64()), constant(x.lshr(64).low_u64())};
        }
        case lil::value_kind::constant_poison:
            return pair{constant(0), constant(0)};
        default: {
            auto lo = values_.find(v);
            auto hi = high_.find(v);
            if (lo == values_.end() || hi == high_.end()) {
                return fail("value used before it was selected");
            }
            return pair{lo->second, hi->second};
        }
        }
    }

    /// v with the high half zero- or sign-extended from the value's width.
    pair extended(pair v, u32 width, bool sign) { return {v[0], extend(v[1], width - 64, sign)}; }

    pair copy(pair v) { return {copy(v[0]), copy(v[1])}; }

    void define(const lil::instruction& i, pair v) {
        values_[&i] = v[0];
        high_[&i] = v[1];
    }

    /// Sets ZF when a and b are equal.
    void compare_equal(pair a, pair b) {
        reg lo = copy(a[0]);
        emit(make(op::xor_, {use_def(lo), use(b[0])}));
        reg hi = copy(a[1]);
        emit(make(op::xor_, {use_def(hi), use(b[1])}));
        emit(make(op::or_, {use_def(lo), use(hi)}));
    }

    /// (v ^ mask) - mask: negates v when mask is all ones, and leaves it when mask is zero.
    pair conditional_negate(pair v, reg mask) {
        pair r = copy(v);
        emit(make(op::xor_, {use_def(r[0]), use(mask)}));
        emit(make(op::xor_, {use_def(r[1]), use(mask)}));
        emit(make(op::sub, {use_def(r[0]), use(mask)}));
        emit(make(op::sbb, {use_def(r[1]), use(mask)}));
        return r;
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
            pair r = copy(*b);
            emit(make(op::test, {use(*c, 1), imm(1, 1)}));
            emit(make_cond(op::cmovcc, cond::ne, {use_def(r[0]), use((*a)[0])}));
            emit(make_cond(op::cmovcc, cond::ne, {use_def(r[1]), use((*a)[1])}));
            define(i, r);
            return {};
        }
        case lil::opcode_category::freeze: {
            auto v = wide(i.operand(0));
            if (!v) {
                return std::unexpected(v.error());
            }
            define(i, copy(*v));
            return {};
        }
        case lil::opcode_category::memory:
            return select_wide_memory(i);
        default:
            return fail("the O0 x86-64 backend does not support '" +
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
        case lil::opcode::sub:
        case lil::opcode::and_:
        case lil::opcode::or_:
        case lil::opcode::xor_: {
            op low = i.op() == lil::opcode::add    ? op::add
                     : i.op() == lil::opcode::sub  ? op::sub
                     : i.op() == lil::opcode::and_ ? op::and_
                     : i.op() == lil::opcode::or_  ? op::or_
                                                   : op::xor_;
            op high = low == op::add ? op::adc : low == op::sub ? op::sbb : low;
            pair r = copy(*a);
            emit(make(low, {use_def(r[0]), use((*b)[0])}));
            emit(make(high, {use_def(r[1]), use((*b)[1])}));
            define(i, r);
            return {};
        }
        case lil::opcode::mul: {
            // lo(a) * lo(b) gives 128 bits; the cross products add to the high half.
            emit(make(op::mov, {def(rax), use((*a)[0])}));
            mir::instr m = make(op::mul, {use((*b)[0])});
            m.implicit_uses = {rax};
            m.implicit_defs = {rax, rdx};
            emit(std::move(m));
            pair r{copy(rax), copy(rdx)};
            reg cross = copy((*a)[0]);
            emit(make(op::imul, {use_def(cross), use((*b)[1])}));
            emit(make(op::add, {use_def(r[1]), use(cross)}));
            cross = copy((*a)[1]);
            emit(make(op::imul, {use_def(cross), use((*b)[0])}));
            emit(make(op::add, {use_def(r[1]), use(cross)}));
            define(i, r);
            return {};
        }
        case lil::opcode::shl:
        case lil::opcode::lshr:
        case lil::opcode::ashr: {
            // Shift by the amount mod 64 with shld/shrd, then move one half into the other when
            // the amount is 64 or more. Amounts of the width or more are poison.
            bool left = i.op() == lil::opcode::shl;
            bool sign = i.op() == lil::opcode::ashr;
            pair x = left ? *a : extended(*a, width, sign);
            pair r = copy(x);
            reg fill = copy(x[1]);
            if (sign) {
                emit(make(op::sar, {use_def(fill), imm(63, 1)}));
            } else {
                emit(make(op::mov, {def(fill), imm(0)}));
            }
            emit(make(op::mov, {def(rcx), use((*b)[0])}));
            if (left) {
                emit(make(op::shld, {use_def(r[1]), use(r[0]), use(rcx, 1)}));
                emit(make(op::shl, {use_def(r[0]), use(rcx, 1)}));
            } else {
                emit(make(op::shrd, {use_def(r[0]), use(r[1]), use(rcx, 1)}));
                emit(make(sign ? op::sar : op::shr, {use_def(r[1]), use(rcx, 1)}));
            }
            emit(make(op::test, {use(rcx, 1), imm(64, 1)}));
            // The half that moves goes first, before the other one is filled.
            reg moved = left ? r[1] : r[0];
            reg filled = left ? r[0] : r[1];
            emit(make_cond(op::cmovcc, cond::ne, {use_def(moved), use(filled)}));
            emit(make_cond(op::cmovcc, cond::ne, {use_def(filled), use(fill)}));
            define(i, r);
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

        u32 trap = new_block("trap");
        u32 checked = new_block("divide");
        reg any = copy(y[0]);
        emit(make(op::or_, {use_def(any), use(y[1])}));
        emit(make_cond(op::jcc, cond::e, {operand::block_ref(trap)}));
        if (sign) {
            // The minimum divided by -1 overflows, which LIL says traps.
            u32 minus_one = new_block("minus.one");
            emit(make(op::jmp, {operand::block_ref(minus_one)}));
            block_ = minus_one;
            reg ones = copy(y[0]);
            emit(make(op::and_, {use_def(ones), use(y[1])}));
            emit(make(op::cmp, {use(ones), imm(-1)}));
            emit(make_cond(op::jcc, cond::ne, {operand::block_ref(checked)}));
            reg minimum_high = constant(~u64{0} << (width - 65));
            emit(make(op::xor_, {use_def(minimum_high), use(x[1])}));
            emit(make(op::or_, {use_def(minimum_high), use(x[0])}));
            emit(make_cond(op::jcc, cond::e, {operand::block_ref(trap)}));
        }
        emit(make(op::jmp, {operand::block_ref(checked)}));
        block_ = trap;
        emit(make(op::ud2, {}));
        block_ = checked;

        reg x_sign = mir::no_reg;
        reg y_sign = mir::no_reg;
        if (sign) {
            x_sign = copy(x[1]);
            emit(make(op::sar, {use_def(x_sign), imm(63, 1)}));
            y_sign = copy(y[1]);
            emit(make(op::sar, {use_def(y_sign), imm(63, 1)}));
            x = conditional_negate(x, x_sign);
            y = conditional_negate(y, y_sign);
        }

        pair q = copy(x);
        pair r{constant(0), constant(0)};
        reg count = constant(128);
        u32 loop = new_block("step");
        u32 done = new_block("divided");
        emit(make(op::jmp, {operand::block_ref(loop)}));
        block_ = loop;
        // (r:q) <<= 1, keeping the bit that leaves r.
        emit(make(op::add, {use_def(q[0]), use(q[0])}));
        emit(make(op::adc, {use_def(q[1]), use(q[1])}));
        emit(make(op::adc, {use_def(r[0]), use(r[0])}));
        emit(make(op::adc, {use_def(r[1]), use(r[1])}));
        reg out = fresh();
        emit(make_cond(op::setcc, cond::b, {def(out, 1)}));
        // Subtract y when it fits: when there is no borrow, or a bit left r.
        pair t = copy(r);
        emit(make(op::sub, {use_def(t[0]), use(y[0])}));
        emit(make(op::sbb, {use_def(t[1]), use(y[1])}));
        reg fits = fresh();
        emit(make_cond(op::setcc, cond::ae, {def(fits, 1)}));
        emit(make(op::or_, {use_def(fits, 1), use(out, 1)}));
        emit(make(op::test, {use(fits, 1), imm(1, 1)}));
        emit(make_cond(op::cmovcc, cond::ne, {use_def(r[0]), use(t[0])}));
        emit(make_cond(op::cmovcc, cond::ne, {use_def(r[1]), use(t[1])}));
        reg bit = fresh();
        emit(make(op::movzx, {def(bit), use(fits, 1)}));
        emit(make(op::or_, {use_def(q[0]), use(bit)}));
        emit(make(op::sub, {use_def(count), imm(1)}));
        emit(make_cond(op::jcc, cond::ne, {operand::block_ref(loop)}));
        emit(make(op::jmp, {operand::block_ref(done)}));
        block_ = done;

        pair result = remainder ? r : q;
        if (sign) {
            reg result_sign = x_sign;
            if (!remainder) {
                result_sign = copy(x_sign);
                emit(make(op::xor_, {use_def(result_sign), use(y_sign)}));
            }
            result = conditional_negate(result, result_sign);
        } else {
            result = copy(result);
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
        reg r = fresh();
        if (p == ip::eq || p == ip::ne) {
            compare_equal(x, y);
            emit(make_cond(op::setcc, p == ip::eq ? cond::e : cond::ne, {def(r, 1)}));
            values_[&i] = r;
            return {};
        }
        // A 128-bit subtraction sets CF, SF and OF as a 128-bit compare would. Greater and
        // less-or-equal swap the operands.
        bool swap = p == ip::ugt || p == ip::ule || p == ip::sgt || p == ip::sle;
        if (swap) {
            std::swap(x, y);
        }
        reg high = copy(x[1]);
        emit(make(op::cmp, {use(x[0]), use(y[0])}));
        emit(make(op::sbb, {use_def(high), use(y[1])}));
        bool less = p == ip::ult || p == ip::slt || p == ip::ugt || p == ip::sgt;
        cond c = sign ? (less ? cond::l : cond::ge) : (less ? cond::b : cond::ae);
        emit(make_cond(op::setcc, c, {def(r, 1)}));
        values_[&i] = r;
        return {};
    }

    std::expected<void, std::string> select_wide_cast(const lil::instruction& i) {
        const lil::type* from = i.operand(0)->ty();
        const lil::type* to = i.ty();
        if (i.op() == lil::opcode::bitcast && (is_whole_xmm(from) || is_whole_xmm(to))) {
            // A 128-bit vector or an f128 and an i128: through a stack slot.
            const lil::type* whole = is_whole_xmm(from) ? from : to;
            if (whole->is_vector() && whole->element()->is_bool()) {
                return fail("unsupported vector conversion");
            }
            reg slot = vector_slot();
            if (is_whole_xmm(from)) {
                auto v = value_reg(i.operand(0));
                if (!v) {
                    return std::unexpected(v.error());
                }
                emit(make(op::movups, {mem(slot, 0, 16), use(*v, 16)}));
                define(i, {load_bytes(slot, 0, 8), load_bytes(slot, 8, 8)});
                return {};
            }
            auto v = wide(i.operand(0));
            if (!v) {
                return std::unexpected(v.error());
            }
            store_bytes(slot, 0, 8, (*v)[0]);
            store_bytes(slot, 8, 8, (*v)[1]);
            reg r = fresh_vector();
            emit(make(op::movups, {def(r, 16), mem(slot, 0, 16)}));
            values_[&i] = r;
            return {};
        }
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
            return fail("the O0 x86-64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' from " + from->to_string() +
                        " to " + to->to_string() + " yet");
        }
        if (is_wide(from)) {
            auto v = wide(i.operand(0));
            if (!v) {
                return std::unexpected(v.error());
            }
            if (!is_wide(to)) {
                values_[&i] = copy((*v)[0]); // trunc to 64 bits or fewer, or inttoptr
                return {};
            }
            pair x = i.op() == lil::opcode::zext || sign ? extended(*v, from->integer_width(), sign)
                                                         : *v;
            define(i, copy(x));
            return {};
        }
        // Widening a value of 64 bits or fewer.
        auto v = value_reg(i.operand(0));
        if (!v) {
            return std::unexpected(v.error());
        }
        reg lo = copy(extend(*v, value_width(from), sign));
        reg hi = copy(lo);
        if (sign) {
            emit(make(op::sar, {use_def(hi), imm(63, 1)}));
        } else {
            emit(make(op::mov, {def(hi), imm(0)}));
        }
        define(i, {lo, hi});
        return {};
    }

    /// Loads size bytes (1 to 8) at base + offset, zero-extended to 64 bits.
    reg load_bytes(reg base, i32 offset, u64 size) {
        reg r = fresh();
        if (size == 8) {
            emit(make(op::mov, {def(r), mem(base, offset, 8)}));
            return r;
        }
        if (size == 4) {
            emit(make(op::mov, {def(r, 4), mem(base, offset, 4)}));
            return r;
        }
        if (size == 1 || size == 2) {
            emit(make(op::movzx, {def(r), mem(base, offset, static_cast<u8>(size))}));
            return r;
        }
        // 3, 5, 6 or 7 bytes: the largest power of two first, then the rest above it.
        u64 first = size > 4 ? 4 : 2;
        r = load_bytes(base, offset, first);
        reg rest = load_bytes(base, offset + static_cast<i32>(first), size - first);
        emit(make(op::shl, {use_def(rest), imm(static_cast<i64>(8 * first), 1)}));
        emit(make(op::or_, {use_def(r), use(rest)}));
        return r;
    }

    /// Stores the low size bytes (1 to 8) of v at base + offset.
    void store_bytes(reg base, i32 offset, u64 size, reg v) {
        if (size == 1 || size == 2 || size == 4 || size == 8) {
            emit(make(op::mov,
                      {mem(base, offset, static_cast<u8>(size)), use(v, static_cast<u8>(size))}));
            return;
        }
        u64 first = size > 4 ? 4 : 2;
        store_bytes(base, offset, first, v);
        reg rest = copy(v);
        emit(make(op::shr, {use_def(rest), imm(static_cast<i64>(8 * first), 1)}));
        store_bytes(base, offset + static_cast<i32>(first), size - first, rest);
    }

    std::expected<void, std::string> select_wide_memory(const lil::instruction& i) {
        switch (i.op()) {
        case lil::opcode::load: {
            auto p = value_reg(i.operand(0));
            if (!p) {
                return std::unexpected(p.error());
            }
            u64 size = module_.layout().store_size(i.ty());
            reg lo = load_bytes(*p, 0, 8);
            define(i, {lo, load_bytes(*p, 8, size - 8)});
            return {};
        }
        case lil::opcode::store: {
            auto v = wide(i.operand(0));
            auto p = value_reg(i.operand(1));
            if (!v || !p) {
                return fail(!v ? v.error() : p.error());
            }
            const lil::type* t = i.operand(0)->ty();
            u64 size = module_.layout().store_size(t);
            // Memory gets the value zero-extended to whole bytes.
            pair x = extended(*v, t->integer_width(), false);
            store_bytes(*p, 0, 8, x[0]);
            store_bytes(*p, 8, size - 8, x[1]);
            return {};
        }
        default:
            return fail("the O0 x86-64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' on " + i.ty()->to_string() +
                        " values yet");
        }
    }

    std::expected<void, std::string> select_wide_switch(const lil::instruction& i) {
        auto v = wide(i.operand(0));
        if (!v) {
            return std::unexpected(v.error());
        }
        pair x = extended(*v, i.operand(0)->ty()->integer_width(), false);
        std::vector<u32> targets;
        for (usize c = 0; c <= i.case_count(); ++c) {
            auto b = edge_block(i, c);
            if (!b) {
                return std::unexpected(b.error());
            }
            targets.push_back(*b);
        }
        for (usize c = 0; c < i.case_count(); ++c) {
            apint k = i.case_value(c)->get().zext_or_trunc(128);
            compare_equal(x, {constant(k.low_u64()), constant(k.lshr(64).low_u64())});
            emit(make_cond(op::jcc, cond::e, {operand::block_ref(targets[c + 1])}));
        }
        emit(make(op::jmp, {operand::block_ref(targets[0])}));
        return {};
    }

    // ---- Data ------------------------------------------------------------------------------

    std::expected<void, std::string> select_global(const lil::global_variable& g) {
        if (g.is_declaration()) {
            out_.symbol(g.name());
            return {};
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
            // Position-independent programs relocate the pointers at load time, so they cannot
            // live in .rodata.
            d.section = mir::data_object::kind::relro;
        }
        out_.symbol(g.name());
        out_.data.push_back(std::move(d));
        return {};
    }

    /// The symbol of a pool entry holding the low size bytes of bits.
    u32 constant_symbol(u64 bits, u8 size) {
        std::vector<u8> bytes;
        for (u8 n = 0; n < size; ++n) {
            bytes.push_back(static_cast<u8>(bits >> (8 * n)));
        }
        return constant_symbol(std::move(bytes));
    }

    /// A read-only pool entry holding bytes, aligned to its size; one entry per pattern.
    u32 constant_symbol(std::vector<u8> bytes) {
        if (auto it = constants_.find(bytes); it != constants_.end()) {
            return it->second;
        }
        mir::data_object d;
        d.name = "__alpine_constant_" + std::to_string(constants_.size());
        d.section = mir::data_object::kind::rodata;
        d.align = bytes.size();
        d.size = bytes.size();
        d.bytes = bytes;
        u32 symbol = out_.symbol(d.name);
        out_.data.push_back(std::move(d));
        constants_.emplace(std::move(bytes), symbol);
        return symbol;
    }

    std::map<std::vector<u8>, u32> constants_;
    const lil::module& module_;
    mir::module& out_;
    compile_options options_;
    /// Whether the module's CPU has AVX2: 256-bit vectors in ymm registers, and pmulld.
    bool avx2_;
    mir::function* fn_ = nullptr;
    u32 block_ = 0;
    std::unordered_map<const lil::value*, reg>
        values_;                                      ///< The value, or the low half of a wide one.
    std::unordered_map<const lil::value*, reg> high_; ///< The high half of wide values.
    /// A br whose compare was fused into it: the compare set the flags, and the branch tests
    /// this condition.
    const lil::instruction* fused_branch_ = nullptr;
    cond fused_condition_ = cond::ne;
    reg result_address_ = mir::no_reg; ///< Where an aggregate result in memory goes.
    i32 va_save_area_ = -1;            ///< The register save area of a variadic function.
    usize va_named_int_ = 0;           ///< Integer argument registers the named parameters use.
    usize va_named_float_ = 0;         ///< Float argument registers the named parameters use.
    usize va_named_stack_ = 0;         ///< Stack eightbytes the named parameters use.
    std::unordered_map<const lil::basic_block*, u32> blocks_;
};

} // namespace

std::expected<mir::module, std::string> select_instructions(const lil::module& m,
                                                            const compile_options& options) {
    if (m.target().arch != arch::x86_64) {
        return fail("the x86-64 backend cannot compile for " + m.target().to_string());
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

} // namespace alpine::x86
