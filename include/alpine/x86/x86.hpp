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
    return static_cast<u8>((r - 1) & 15);
}

/// The sixteen SSE registers xmm0 to xmm15 follow the general-purpose registers.
[[nodiscard]] constexpr mir::reg xmm(u8 n) {
    return static_cast<mir::reg>(17 + n);
}
[[nodiscard]] constexpr bool is_xmm(mir::reg r) {
    return r >= 17 && r < 33;
}

/// The register class of virtual registers that hold f32 and f64 values in xmm registers.
inline constexpr u8 xmm_class = 1;

/// Whether r is an xmm register, or a virtual register of the xmm class.
[[nodiscard]] inline bool holds_xmm(const mir::function& f, mir::reg r) {
    return mir::is_virtual(r) ? f.vreg_class(r) == xmm_class : is_xmm(r);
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
    X(movsx)                                                                                       \
    X(lea)                                                                                         \
    X(add) X(sub) X(and_) X(or_) X(xor_) X(cmp) X(test) X(imul) X(neg) X(not_) X(shl) X(shr)       \
        X(sar) X(cqo) X(div) X(idiv) X(setcc) X(cmovcc) X(jmp) X(jcc) X(call) X(ret) X(push)       \
            X(pop) X(syscall) X(ud2) X(nop) X(movq) X(addf) X(subf) X(mulf) X(divf) X(ucomif)      \
                X(cvtsi2f) X(cvttf2si) X(cvtf2f) X(adc) X(sbb) X(mul) X(shld) X(shrd)

/// x86-64 instructions. The operand kinds and sizes select the encoding, the way an
/// assembler picks between forms such as "add r/m, r" and "add r/m, imm8".
///
/// The SSE instructions take their precision from the size of their xmm operand: 4 bytes
/// for single (ss) and 8 for double (sd) precision.
///   movq      xmm <- r/m or r/m <- xmm; a 4-byte integer operand makes it movd
///   addf subf mulf divf   xmm, xmm/m
///   ucomif    xmm, xmm/m          compare, setting ZF, PF and CF
///   cvtsi2f   xmm, r/m            integer (4 or 8 bytes) to float
///   cvttf2si  r, xmm/m            float to integer, truncating
///   cvtf2f    xmm, xmm/m          to the other precision; the source size says which
///
/// For wide integers: adc and sbb (add and subtract with carry), mul (unsigned rdx:rax = rax *
/// r/m), and shld/shrd r/m, r, cl (double-precision shifts by cl).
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

/// SysV AMD64 float argument registers.
inline constexpr mir::reg float_argument_registers[] = {xmm(0), xmm(1), xmm(2), xmm(3),
                                                        xmm(4), xmm(5), xmm(6), xmm(7)};

/// Makes an instruction with the given operands.
[[nodiscard]] mir::instr make(op o, std::initializer_list<mir::operand> operands);
[[nodiscard]] mir::instr make_cond(op o, cond c, std::initializer_list<mir::operand> operands);

/// Prints a function in Alpine assembly syntax (provisional).
[[nodiscard]] std::string print(const mir::module& m, const mir::function& f);

} // namespace alpine::x86
