// The x86-64 register file as the shared register allocators see it (mir::register_target).
//
// rsp and rbp hold the frame. r10 and r11 (xmm14 and xmm15 for the xmm class) are the scratch
// registers for values in stack slots. Allocatable registers are the rest, caller-saved first;
// rbx and r12 to r15 are callee-saved, and no xmm register survives a call.

#include "alpine/mir/regalloc.hpp"

#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <array>

namespace alpine::x86 {

namespace {

using mir::operand;
using mir::operand_kind;
using mir::reg;

constexpr std::array<reg, 12> allocatable_gpr = {rax,
                                                 rcx,
                                                 rdx,
                                                 rsi,
                                                 rdi,
                                                 r8,
                                                 r9,
                                                 rbx,
                                                 reg_of(gpr::r12),
                                                 reg_of(gpr::r13),
                                                 reg_of(gpr::r14),
                                                 reg_of(gpr::r15)};

constexpr std::array<reg, 14> allocatable_xmm = {xmm(0),  xmm(1),  xmm(2),  xmm(3), xmm(4),
                                                 xmm(5),  xmm(6),  xmm(7),  xmm(8), xmm(9),
                                                 xmm(10), xmm(11), xmm(12), xmm(13)};

constexpr std::array<reg, 2> scratch_gpr = {r10, r11};
constexpr std::array<reg, 2> scratch_xmm = {xmm(14), xmm(15)};

class x86_registers final : public mir::register_target {
public:
    [[nodiscard]] std::span<const reg> allocatable(u8 reg_class) const override {
        return reg_class == xmm_class ? std::span<const reg>(allocatable_xmm)
                                      : std::span<const reg>(allocatable_gpr);
    }
    [[nodiscard]] std::span<const reg> scratch(u8 reg_class) const override {
        return reg_class == xmm_class ? std::span<const reg>(scratch_xmm)
                                      : std::span<const reg>(scratch_gpr);
    }
    [[nodiscard]] bool callee_saved(reg r) const override {
        return r == rbx || r == reg_of(gpr::r12) || r == reg_of(gpr::r13) ||
               r == reg_of(gpr::r14) || r == reg_of(gpr::r15);
    }
    [[nodiscard]] bool reserved(reg r) const override { return r == rsp || r == rbp; }
    [[nodiscard]] bool ends_block(const mir::instr& i) const override {
        auto o = static_cast<op>(i.op);
        return o == op::jmp || o == op::ret || o == op::ud2;
    }
    [[nodiscard]] bool is_copy(const mir::function& f, const mir::instr& i) const override {
        auto o = static_cast<op>(i.op);
        if ((o != op::mov && o != op::movq && o != op::movups) || i.ops.size() != 2 ||
            i.ops[0].kind != operand_kind::reg_ref || i.ops[1].kind != operand_kind::reg_ref) {
            return false;
        }
        return holds_xmm(f, i.ops[0].r) == holds_xmm(f, i.ops[1].r);
    }
    /// A 4-byte general-purpose copy clears the upper half, so it stays; for xmm registers only
    /// the low bits matter.
    [[nodiscard]] bool removable_copy(const mir::instr& i) const override {
        return is_xmm(i.ops[0].r) || (i.ops[0].size == i.ops[1].size && i.ops[0].size != 4);
    }
    [[nodiscard]] mir::instr load(reg r, const operand& slot, u8 size,
                                  u8 reg_class) const override {
        return make(move_op(size, reg_class), {operand::def_reg(r, size), slot});
    }
    [[nodiscard]] mir::instr store(reg r, const operand& slot, u8 size,
                                   u8 reg_class) const override {
        return make(move_op(size, reg_class), {slot, operand::use_reg(r, size)});
    }

private:
    static op move_op(u8 size, u8 reg_class) {
        return size >= 16 ? op::movups : reg_class == xmm_class ? op::movq : op::mov;
    }
};

} // namespace

const mir::register_target& registers() {
    static const x86_registers target;
    return target;
}

std::expected<void, std::string> allocate_registers_fast(mir::function& f) {
    return mir::allocate_registers_fast(f, registers());
}

std::expected<void, std::string> allocate_registers_linear(mir::function& f) {
    return mir::allocate_registers_linear(f, registers());
}

} // namespace alpine::x86
