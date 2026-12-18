#pragma once

#include "alpine/mir/mir.hpp"

#include <initializer_list>
#include <string>
#include <string_view>

namespace alpine::aarch64 {

// ---- Registers ---------------------------------------------------------------------------
//
// MIR numbers the 31 general-purpose registers x0 to x30 from 1, then sp and the zero
// register, then the 32 SIMD and floating-point registers v0 to v31. An operand's size picks
// the view: 4 bytes is w0 (or s0), 8 bytes x0 (or d0), 16 bytes q0.

[[nodiscard]] constexpr mir::reg x(u8 n) {
    return static_cast<mir::reg>(1 + n);
}
inline constexpr mir::reg sp = 32;
inline constexpr mir::reg zr = 33; ///< xzr or wzr: reads zero, writes are discarded
[[nodiscard]] constexpr mir::reg v(u8 n) {
    return static_cast<mir::reg>(34 + n);
}

[[nodiscard]] constexpr bool is_gpr(mir::reg r) {
    return r >= 1 && r <= zr;
}
[[nodiscard]] constexpr bool is_fpr(mir::reg r) {
    return r >= v(0) && r <= v(31);
}
/// The 5-bit register number in instructions; sp and the zero register are both 31.
[[nodiscard]] constexpr u32 hw(mir::reg r) {
    return is_fpr(r) ? r - v(0) : r >= sp ? 31 : r - 1;
}

inline constexpr mir::reg fp = x(29); ///< The frame pointer.
inline constexpr mir::reg lr = x(30); ///< The link register, written by bl and blr.
/// The register that carries the address of a result returned in memory.
inline constexpr mir::reg indirect_result = x(8);
/// The intra-procedure-call scratch registers ip0 and ip1, which hold values from stack slots
/// around instructions (see registers()). Veneers the linker inserts may also clobber them.
inline constexpr mir::reg ip0 = x(16);
inline constexpr mir::reg ip1 = x(17);
/// Holds addresses of frame objects that are too far from sp for an instruction's offset; frame
/// lowering uses it, and nothing else does.
inline constexpr mir::reg frame_scratch = x(15);

/// The register class of virtual registers that hold f32 and f64 values in SIMD and
/// floating-point registers. Class 0 is the general-purpose registers.
inline constexpr u8 fpr_class = 1;
/// The register class of virtual registers that hold 128-bit vectors in q registers.
inline constexpr u8 vec_class = 2;

/// Whether r is a SIMD and floating-point register, or a virtual register of the float or
/// vector class.
[[nodiscard]] inline bool holds_fpr(const mir::function& f, mir::reg r) {
    return mir::is_virtual(r) ? f.vreg_class(r) != 0 : is_fpr(r);
}

/// Whether r is a virtual register of the vector class.
[[nodiscard]] inline bool holds_vector(const mir::function& f, mir::reg r) {
    return mir::is_virtual(r) && f.vreg_class(r) == vec_class;
}

/// AAPCS64 argument registers.
inline constexpr mir::reg argument_registers[] = {x(0), x(1), x(2), x(3), x(4), x(5), x(6), x(7)};
inline constexpr mir::reg float_argument_registers[] = {v(0), v(1), v(2), v(3),
                                                        v(4), v(5), v(6), v(7)};

// ---- Condition codes -----------------------------------------------------------------------

/// Condition codes in hardware encoding order. After fcmp, mi is "less than", ls "less or
/// equal", gt "greater", ge "greater or equal" (all ordered), vs "unordered" and vc "ordered";
/// lt, le, hi and hs include unordered.
enum class cond : u8 { eq, ne, hs, lo, mi, pl, vs, vc, hi, ls, ge, lt, gt, le, al, nv };

[[nodiscard]] constexpr cond invert(cond c) {
    return static_cast<cond>(static_cast<u8>(c) ^ 1);
}

// ---- Instructions --------------------------------------------------------------------------

#define ALPINE_AARCH64_OPS(X)                                                                      \
    X(mov)                                                                                         \
    X(add)                                                                                         \
    X(sub)                                                                                         \
    X(adds)                                                                                        \
    X(subs)                                                                                        \
    X(cmp)                                                                                         \
    X(cmn)                                                                                         \
    X(adc)                                                                                         \
    X(adcs)                                                                                        \
    X(sbc)                                                                                         \
    X(sbcs)                                                                                        \
    X(neg)                                                                                         \
    X(and_)                                                                                        \
    X(orr)                                                                                         \
    X(eor)                                                                                         \
    X(ands)                                                                                        \
    X(tst)                                                                                         \
    X(mvn)                                                                                         \
    X(lsl)                                                                                         \
    X(lsr)                                                                                         \
    X(asr)                                                                                         \
    X(ubfx)                                                                                        \
    X(sbfx)                                                                                        \
    X(mul)                                                                                         \
    X(umulh)                                                                                       \
    X(clz)                                                                                         \
    X(smulh)                                                                                       \
    X(udiv)                                                                                        \
    X(sdiv)                                                                                        \
    X(csel)                                                                                        \
    X(cset)                                                                                        \
    X(fadd)                                                                                        \
    X(fsub)                                                                                        \
    X(fmul)                                                                                        \
    X(fdiv)                                                                                        \
    X(fneg)                                                                                        \
    X(fcvt)                                                                                        \
    X(fcvtxn)                                                                                      \
    X(fcmp)                                                                                        \
    X(fcsel)                                                                                       \
    X(scvtf)                                                                                       \
    X(ucvtf)                                                                                       \
    X(fcvtzs)                                                                                      \
    X(fcvtzu)                                                                                      \
    X(ldr)                                                                                         \
    X(str)                                                                                         \
    X(stp_pre)                                                                                     \
    X(ldp_post)                                                                                    \
    X(stp)                                                                                         \
    X(ldp)                                                                                         \
    X(addr)                                                                                        \
    X(b)                                                                                           \
    X(bcc)                                                                                         \
    X(cbz)                                                                                         \
    X(cbnz)                                                                                        \
    X(tbz)                                                                                         \
    X(tbnz)                                                                                        \
    X(bl)                                                                                          \
    X(blr)                                                                                         \
    X(ret)                                                                                         \
    X(svc)                                                                                         \
    X(brk)                                                                                         \
    X(mrs)                                                                                         \
    X(vadd)                                                                                        \
    X(vsub)                                                                                        \
    X(vmul)                                                                                        \
    X(vand)                                                                                        \
    X(vorr)                                                                                        \
    X(veor)                                                                                        \
    X(vbsl)                                                                                        \
    X(vnot)                                                                                        \
    X(vneg)                                                                                        \
    X(vshl)                                                                                        \
    X(vushr)                                                                                       \
    X(vsshr)                                                                                       \
    X(vushl)                                                                                       \
    X(vsshl)                                                                                       \
    X(vcmeq)                                                                                       \
    X(vcmgt)                                                                                       \
    X(vcmge)                                                                                       \
    X(vcmhi)                                                                                       \
    X(vcmhs)                                                                                       \
    X(vfadd)                                                                                       \
    X(vfsub)                                                                                       \
    X(vfmul)                                                                                       \
    X(vfdiv)                                                                                       \
    X(vfneg)                                                                                       \
    X(vfcmeq)                                                                                      \
    X(vfcmge)                                                                                      \
    X(vfcmgt)                                                                                      \
    X(vscvtf)                                                                                      \
    X(vucvtf)                                                                                      \
    X(vfcvtzs)                                                                                     \
    X(vfcvtzu)                                                                                     \
    X(vdup)                                                                                        \
    X(vins)                                                                                        \
    X(vinsel)                                                                                      \
    X(vumov)                                                                                       \
    X(vdupel)                                                                                      \
    X(vduplane)                                                                                    \
    X(vmovi0)                                                                                      \
    X(nop)

/// AArch64 instructions. The first operand is the destination when there is one, and operand
/// sizes pick the form: 4-byte registers are w (or s) registers, 8-byte ones x (or d).
///
///   mov    rd, rn         copy: orr for general-purpose registers (add with sp), fmov when
///                         either side is a floating-point register (moving the bits across)
///   mov    rd, #imm       any constant: movz or movn, then movk, or one orr of a bitmask
///   add sub adds subs     rd, rn, rm | rd, rn, #imm12 (optionally shifted left by 12)
///   cmp cmn               rn, rm | rn, #imm12
///   adc adcs sbc sbcs     rd, rn, rm (with the carry flag)
///   neg mvn               rd, rm
///   and orr eor ands      rd, rn, rm | rd, rn, #bitmask
///   tst                   rn, rm | rn, #bitmask
///   lsl lsr asr           rd, rn, rm | rd, rn, #amount
///   ubfx sbfx             rd, rn, #lsb, #width: a bit field, zero- or sign-extended
///   mul umulh smulh udiv sdiv     rd, rn, rm
///   csel                  rd, rn, rm: rn if cond holds, else rm
///   cset                  rd: 1 if cond holds, else 0
///   fadd fsub fmul fdiv   rd, rn, rm (4 bytes single precision, 8 double)
///   fneg                  rd, rn
///   fcvt                  rd, rn: to another precision (2 bytes half, 4 single, 8 double)
///   fcvtxn                rd (4), rn (8): double to single, rounding to odd
///   clz                   rd, rn: leading zero bits
///   fcmp                  rn, rm
///   fcsel                 rd, rn, rm
///   scvtf ucvtf           rd (float), rn (integer)
///   fcvtzs fcvtzu         rd (integer), rn (float): truncating, saturating
///   ldr str               rt, [base + disp]: the size of rt is the access size, and 1 and
///                         2-byte loads zero-extend. The encoder picks the scaled unsigned
///                         offset form, or the unscaled signed one for small offsets
///   stp_pre               rt1, rt2, [sp + disp]!   (store a pair, sp pre-decremented)
///   ldp_post              rt1, rt2, [sp], disp     (load a pair, sp post-incremented)
///   stp ldp               rt1, rt2, [base + disp]  (a pair at a signed offset)
///   addr                  rd, [mem]: an address. For a symbol, adrp + add (or adrp + ldr from
///                         the GOT); for a register base, add rd, base, #disp
///   b bcc                 block (bcc tests cond)
///   cbz cbnz              rt, block
///   tbz tbnz              rt, #bit, block: branch if the bit is zero (tbz) or one (tbnz);
///                         the encoder turns one that cannot reach into tst and b.cond
///   bl                    symbol;    blr rn
///
/// Advanced SIMD (NEON) on whole 128-bit registers (q). The lane size is the instruction's
/// cond field: 0 for 8-bit lanes, 1 for 16, 2 for 32, 3 for 64 (see make_lanes).
///   vadd vsub vmul        vd, vn, vm (vmul: 8 to 32-bit lanes)
///   vand vorr veor        vd, vn, vm (any lanes)
///   vbsl                  vd (the mask, read and written), vn, vm: vn where vd is set, else vm
///   vnot vneg             vd, vn
///   vshl vushr vsshr      vd, vn, #amount (from 0, or 1 for right shifts, to the lane width)
///   vushl vsshl           vd, vn, vm: each lane shifted left by vm's lane (right if negative)
///   vcmeq vcmgt vcmge vcmhi vcmhs     vd, vn, vm: all ones where the compare holds
///   vfadd vfsub vfmul vfdiv vfcmeq vfcmge vfcmgt   vd, vn, vm (32 or 64-bit lanes)
///   vfneg vscvtf vucvtf vfcvtzs vfcvtzu            vd, vn
///   vdup                  vd, rn: a general-purpose register in every lane
///   vins                  vd (read and written), rn, #lane: rn into one lane
///   vinsel                vd (read and written), vn, #lane, #from: vn's lane from into lane
///   vumov                 rd, vn, #lane: a lane to a general-purpose register, zero-extended
///   vdupel                sd, vn, #lane: a lane to the bottom of a register (a float lane)
///   vduplane              vd, vn, #lane: one of vn's lanes in every lane
///   vmovi0                vd: all zeros
///   mrs                   rd, #sysreg: a system register, by its 15-bit encoding
///                         (o0:op1:CRn:CRm:op2, as id_aa64isar0_el1 and the like below)
///   ret svc brk nop
enum class op : u16 {
#define ALPINE_X(name) name,
    ALPINE_AARCH64_OPS(ALPINE_X)
#undef ALPINE_X
};

/// System registers mrs reads: the ID registers that say what the CPU has.
inline constexpr i64 id_aa64isar0_el1 = 0x4030; ///< S3_0_C0_C6_0
inline constexpr i64 id_aa64isar1_el1 = 0x4031; ///< S3_0_C0_C6_1
inline constexpr i64 id_aa64pfr0_el1 = 0x4020;  ///< S3_0_C0_C4_0

[[nodiscard]] std::string_view op_name(op o);
[[nodiscard]] std::string_view cond_name(cond c);
[[nodiscard]] std::string register_name(mir::reg r, u8 size);

/// Makes a vector instruction (see above) on lanes of lane_bytes bytes.
[[nodiscard]] mir::instr make_lanes(op o, u32 lane_bytes,
                                    std::initializer_list<mir::operand> operands);

/// Makes an instruction with the given operands.
[[nodiscard]] mir::instr make(op o, std::initializer_list<mir::operand> operands);
[[nodiscard]] mir::instr make_cond(op o, cond c, std::initializer_list<mir::operand> operands);

/// Prints a function in Alpine assembly syntax (provisional).
[[nodiscard]] std::string print(const mir::module& m, const mir::function& f);

} // namespace alpine::aarch64
