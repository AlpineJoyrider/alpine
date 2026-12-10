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
                X(cvtsi2f) X(cvttf2si) X(cvtf2f) X(adc) X(sbb) X(mul) X(shld) X(shrd)             \
    X(movups)                                                                                      \
    X(paddb)                                                                                       \
    X(paddw)                                                                                       \
    X(paddd)                                                                                       \
    X(paddq)                                                                                       \
    X(psubb)                                                                                       \
    X(psubw)                                                                                       \
    X(psubd)                                                                                       \
    X(psubq)                                                                                       \
    X(pmullw)                                                                                      \
    X(pmuludq)                                                                                     \
    X(pand)                                                                                        \
    X(pandn)                                                                                       \
    X(por)                                                                                         \
    X(pxor)                                                                                        \
    X(pcmpeqb)                                                                                     \
    X(pcmpeqw)                                                                                     \
    X(pcmpeqd)                                                                                     \
    X(pcmpgtb)                                                                                     \
    X(pcmpgtw)                                                                                     \
    X(pcmpgtd)                                                                                     \
    X(punpcklqdq)                                                                                  \
    X(punpckhqdq)                                                                                  \
    X(addps)                                                                                       \
    X(addpd)                                                                                       \
    X(subps)                                                                                       \
    X(subpd)                                                                                       \
    X(mulps)                                                                                       \
    X(mulpd)                                                                                       \
    X(divps)                                                                                       \
    X(divpd)                                                                                       \
    X(cvtdq2ps)                                                                                    \
    X(cvttps2dq)                                                                                   \
    X(pshufd)                                                                                      \
    X(psllw)                                                                                       \
    X(pslld)                                                                                       \
    X(psllq)                                                                                       \
    X(psrlw)                                                                                       \
    X(psrld)                                                                                       \
    X(psrlq)                                                                                       \
    X(psraw)                                                                                       \
    X(psrad)                                                                                       \
    X(cmpps)                                                                                       \
    X(cmppd)                                                                                       \
    X(pextrw)                                                                                      \
    X(pmulld)                                                                                      \
    X(vpbroadcastb)                                                                                \
    X(vpbroadcastw)                                                                                \
    X(vpbroadcastd)                                                                                \
    X(vpbroadcastq)                                                                                \
    X(vextracti128)                                                                                \
    X(vinserti128)                                                                                 \
    X(vzeroupper)                                                                                  \
    X(cpuid)                                                                                       \
    X(xgetbv)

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
/// Packed SSE2 instructions work on all 16 bytes of xmm registers (operand size 16):
///   movups    xmm <- xmm/m128, or m128 <- xmm (unaligned; also full register copies)
///   padd* psub* pmullw pmuludq pand pandn por pxor pcmpeq* pcmpgt* punpck*qdq
///   addps/pd subps/pd mulps/pd divps/pd cvtdq2ps cvttps2dq     xmm, xmm/m128
///   pshufd cmpps cmppd                                         xmm, xmm/m128, imm8
///   psll* psrl* psra*                                          xmm, imm8 (shift every lane)
///   pextrw    r32, xmm, imm8 (a 16-bit lane, zero-extended)
///   pmulld    xmm, xmm/m128 (32-bit lane products; SSE4.1, selected with AVX2 only)
///
/// With AVX2 the packed instructions also take 32-byte operands, which are ymm registers
/// (the same registers as xmm0 to xmm15, 256 bits wide) and 32-byte memory. A function with
/// any 32-byte operand has all its SSE instructions encoded with VEX prefixes, so that it
/// never mixes legacy SSE with 256-bit AVX code; the two-operand forms keep their meaning,
/// with the destination as the first source (vpaddd ymm0, ymm0, ymm1). AVX2 only:
///   vpbroadcastb/w/d/q  ymm, xmm     lane 0 of the source in every lane
///   vextracti128  xmm, ymm, imm8     the low (0) or high (1) 128 bits
///   vinserti128   ymm, xmm, imm8     ymm with its low (0) or high (1) half replaced
///   vzeroupper                       clears the upper halves; before calls and returns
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
