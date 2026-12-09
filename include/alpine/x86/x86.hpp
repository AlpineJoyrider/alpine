#pragma once

#include "alpine/mir/mir.hpp"

#include <string>
#include <string_view>

namespace alpine::x86 {

/// The sixteen general-purpose registers, in hardware encoding order.
enum class gpr : u8 {
    rax,
    rcx,
    rdx,
    rbx,
    rsp,
    rbp,
    rsi,
    rdi,
    r8,
    r9,
    r10,
    r11,
    r12,
    r13,
    r14,
    r15
};

[[nodiscard]] constexpr mir::reg reg_of(gpr g) {
    return static_cast<mir::reg>(g) + 1;
}
[[nodiscard]] constexpr gpr gpr_of(mir::reg r) {
    return static_cast<gpr>(r - 1);
}
[[nodiscard]] constexpr u8 hw(mir::reg r) {
    return static_cast<u8>(r - 1);
}

inline constexpr mir::reg rax = reg_of(gpr::rax);
inline constexpr mir::reg rcx = reg_of(gpr::rcx);
inline constexpr mir::reg rdx = reg_of(gpr::rdx);
inline constexpr mir::reg rbx = reg_of(gpr::rbx);
inline constexpr mir::reg rsp = reg_of(gpr::rsp);
inline constexpr mir::reg rbp = reg_of(gpr::rbp);
inline constexpr mir::reg rsi = reg_of(gpr::rsi);
inline constexpr mir::reg rdi = reg_of(gpr::rdi);
inline constexpr mir::reg r8 = reg_of(gpr::r8);
inline constexpr mir::reg r9 = reg_of(gpr::r9);
inline constexpr mir::reg r10 = reg_of(gpr::r10);
inline constexpr mir::reg r11 = reg_of(gpr::r11);

/// Condition codes in hardware encoding order (the low nibble of jcc, setcc and cmovcc).
enum class cond : u8 { o, no, b, ae, e, ne, be, a, s, ns, p, np, l, ge, le, g };

[[nodiscard]] constexpr cond invert(cond c) {
    return static_cast<cond>(static_cast<u8>(c) ^ 1);
}

#define ALPINE_X86_OPS(X)                                                                          \
    X(mov)                                                                                         \
    X(movzx)                                                                                       \
    X(movsx) X(lea) X(add) X(sub) X(and_) X(or_) X(xor_) X(cmp) X(test) X(imul) X(neg) X(not_)     \
        X(shl) X(shr) X(sar) X(cqo) X(div) X(idiv) X(setcc) X(cmovcc) X(jmp) X(jcc) X(call) X(ret) \
            X(push) X(pop) X(syscall) X(ud2) X(nop)

/// x86-64 instructions. The operand kinds and sizes select the encoding, the way an
/// assembler picks between forms such as "add r/m, r" and "add r/m, imm8".
enum class op : u16 {
#define ALPINE_X(name) name,
    ALPINE_X86_OPS(ALPINE_X)
#undef ALPINE_X
};

[[nodiscard]] std::string_view op_name(op o);
[[nodiscard]] std::string_view cond_name(cond c);
[[nodiscard]] std::string register_name(mir::reg r, u8 size);

/// SysV AMD64 integer argument registers.
inline constexpr mir::reg argument_registers[] = {rdi, rsi, rdx, rcx, r8, r9};

/// Makes an instruction with the given operands.
[[nodiscard]] mir::instr make(op o, std::initializer_list<mir::operand> operands);
[[nodiscard]] mir::instr make_cond(op o, cond c, std::initializer_list<mir::operand> operands);

/// Prints a function in Alpine assembly syntax (provisional).
[[nodiscard]] std::string print(const mir::module& m, const mir::function& f);

} // namespace alpine::x86
