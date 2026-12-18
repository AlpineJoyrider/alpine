#include "../framework/test.hpp"

#include "alpine/aarch64/aarch64.hpp"
#include "alpine/aarch64/encoder.hpp"
#include "alpine/obj/object.hpp"

#include <cstdint>
#include <initializer_list>
#include <vector>

using namespace alpine;
using namespace alpine::aarch64;
using mir::operand;

// The expected words come from the GNU assembler (aarch64-linux-gnu-as), so the encoder is
// checked against an independent implementation.

namespace {

std::vector<u8> words_of(const mir::instr& i) {
    auto encoded = encode(i);
    if (!encoded) {
        return {};
    }
    return encoded->code;
}

/// Instruction words as little-endian bytes, which is how they compare and print.
std::vector<u8> words(std::initializer_list<u32> w) {
    std::vector<u8> bytes;
    for (u32 word : w) {
        for (u32 n = 0; n < 4; ++n) {
            bytes.push_back(static_cast<u8>(word >> (8 * n)));
        }
    }
    return bytes;
}

operand u64r(mir::reg r) {
    return operand::use_reg(r, 8);
}
operand u32r(mir::reg r) {
    return operand::use_reg(r, 4);
}
operand d64(mir::reg r) {
    return operand::def_reg(r, 8);
}
operand d32(mir::reg r) {
    return operand::def_reg(r, 4);
}
/// A whole 128-bit vector register (q).
operand q(u8 n) {
    return operand::use_reg(v(n), 16);
}
operand imm(i64 v) {
    return operand::immediate(v, 8);
}
operand mem(mir::reg base, i32 disp, u8 size) {
    mir::memory m;
    m.base = base;
    m.disp = disp;
    return operand::mem_ref(m, size);
}

} // namespace

ALPINE_TEST(aarch64_encoder, instructions) {
    // mov x0, x1
    CHECK_EQ(words_of(make(op::mov, {d64(x(0)), u64r(x(1))})), words({0xaa0103e0}));
    // mov w3, w4
    CHECK_EQ(words_of(make(op::mov, {d32(x(3)), u32r(x(4))})), words({0x2a0403e3}));
    // mov x29, sp
    CHECK_EQ(words_of(make(op::mov, {d64(x(29)), u64r(sp)})), words({0x910003fd}));
    // mov sp, x29
    CHECK_EQ(words_of(make(op::mov, {d64(sp), u64r(x(29))})), words({0x910003bf}));
    // fmov d1, d2
    CHECK_EQ(words_of(make(op::mov, {d64(v(1)), u64r(v(2))})), words({0x1e604041}));
    // fmov s1, s2
    CHECK_EQ(words_of(make(op::mov, {d32(v(1)), u32r(v(2))})), words({0x1e204041}));
    // fmov x5, d6
    CHECK_EQ(words_of(make(op::mov, {d64(x(5)), u64r(v(6))})), words({0x9e6600c5}));
    // fmov d6, x5
    CHECK_EQ(words_of(make(op::mov, {d64(v(6)), u64r(x(5))})), words({0x9e6700a6}));
    // fmov w5, s6
    CHECK_EQ(words_of(make(op::mov, {d32(x(5)), u32r(v(6))})), words({0x1e2600c5}));
    // fmov s6, w5
    CHECK_EQ(words_of(make(op::mov, {d32(v(6)), u32r(x(5))})), words({0x1e2700a6}));
    // mov v3.16b, v4.16b
    CHECK_EQ(words_of(make(op::mov, {operand::def_reg(v(3), 16), operand::use_reg(v(4), 16)})),
             words({0x4ea41c83}));
    // movz x0, #0x1234
    CHECK_EQ(words_of(make(op::mov, {d64(x(0)), imm(0x1234)})), words({0xd2824680}));
    // movz x0, #0x1234, lsl #32
    CHECK_EQ(words_of(make(op::mov, {d64(x(0)), imm(0x123400000000)})), words({0xd2c24680}));
    // movn x0, #0
    CHECK_EQ(words_of(make(op::mov, {d64(x(0)), imm(-1)})), words({0x92800000}));
    // movn x0, #4
    CHECK_EQ(words_of(make(op::mov, {d64(x(0)), imm(-5)})), words({0x92800080}));
    // movz x0, #0
    CHECK_EQ(words_of(make(op::mov, {d64(x(0)), imm(0)})), words({0xd2800000}));
    // movn w1, #0
    CHECK_EQ(words_of(make(op::mov, {d32(x(1)), imm(-1)})), words({0x12800001}));
    // orr x2, xzr, #0x5555555555555555
    CHECK_EQ(words_of(make(op::mov, {d64(x(2)), imm(0x5555555555555555)})), words({0xb200f3e2}));
    // movz x3, #0x5678; movk x3, #0x1234, lsl #16; movk x3, #0xabcd, lsl #48
    CHECK_EQ(words_of(make(op::mov, {d64(x(3)), imm(static_cast<i64>(0xabcd000012345678))})),
             words({0xd28acf03, 0xf2a24683, 0xf2f579a3}));
    // movn x4, #0x1234; movk x4, #0x5678, lsl #16
    CHECK_EQ(words_of(make(op::mov, {d64(x(4)), imm(static_cast<i64>(0xffffffff5678edcb))})),
             words({0x92824684, 0xf2aacf04}));
    // movz w5, #0x5678; movk w5, #0x1234, lsl #16
    CHECK_EQ(words_of(make(op::mov, {d32(x(5)), imm(0x12345678)})),
             words({0x528acf05, 0x72a24685}));
    // add x0, x1, x2
    CHECK_EQ(words_of(make(op::add, {d64(x(0)), u64r(x(1)), u64r(x(2))})), words({0x8b020020}));
    // add w0, w1, w2
    CHECK_EQ(words_of(make(op::add, {d32(x(0)), u32r(x(1)), u32r(x(2))})), words({0xb020020}));
    // add x0, x1, #4095
    CHECK_EQ(words_of(make(op::add, {d64(x(0)), u64r(x(1)), imm(4095)})), words({0x913ffc20}));
    // add x0, x1, #1, lsl #12
    CHECK_EQ(words_of(make(op::add, {d64(x(0)), u64r(x(1)), imm(4096)})), words({0x91400420}));
    // sub x0, x1, #16
    CHECK_EQ(words_of(make(op::add, {d64(x(0)), u64r(x(1)), imm(-16)})), words({0xd1004020}));
    // sub sp, sp, #32
    CHECK_EQ(words_of(make(op::sub, {d64(sp), u64r(sp), imm(32)})), words({0xd10083ff}));
    // add x15, sp, x15
    CHECK_EQ(words_of(make(op::add, {d64(x(15)), u64r(sp), u64r(x(15))})), words({0x8b2f63ef}));
    // subs x3, x4, x5
    CHECK_EQ(words_of(make(op::subs, {d64(x(3)), u64r(x(4)), u64r(x(5))})), words({0xeb050083}));
    // adds x3, x4, #7
    CHECK_EQ(words_of(make(op::adds, {d64(x(3)), u64r(x(4)), imm(7)})), words({0xb1001c83}));
    // cmp x1, x2
    CHECK_EQ(words_of(make(op::cmp, {u64r(x(1)), u64r(x(2))})), words({0xeb02003f}));
    // cmp w1, #5
    CHECK_EQ(words_of(make(op::cmp, {u32r(x(1)), imm(5)})), words({0x7100143f}));
    // cmn x1, #5
    CHECK_EQ(words_of(make(op::cmp, {u64r(x(1)), imm(-5)})), words({0xb100143f}));
    // adc x1, x2, x3
    CHECK_EQ(words_of(make(op::adc, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0x9a030041}));
    // adcs x1, x2, x3
    CHECK_EQ(words_of(make(op::adcs, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0xba030041}));
    // sbc x1, x2, x3
    CHECK_EQ(words_of(make(op::sbc, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0xda030041}));
    // sbcs x1, x2, x3
    CHECK_EQ(words_of(make(op::sbcs, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0xfa030041}));
    // neg x1, x2
    CHECK_EQ(words_of(make(op::neg, {d64(x(1)), u64r(x(2))})), words({0xcb0203e1}));
    // and x1, x2, x3
    CHECK_EQ(words_of(make(op::and_, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0x8a030041}));
    // orr x1, x2, x3
    CHECK_EQ(words_of(make(op::orr, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0xaa030041}));
    // eor w1, w2, w3
    CHECK_EQ(words_of(make(op::eor, {d32(x(1)), u32r(x(2)), u32r(x(3))})), words({0x4a030041}));
    // ands x1, x2, x3
    CHECK_EQ(words_of(make(op::ands, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0xea030041}));
    // and x1, x2, #0xff
    CHECK_EQ(words_of(make(op::and_, {d64(x(1)), u64r(x(2)), imm(0xff)})), words({0x92401c41}));
    // and x1, x2, #0xfffffffffffffff0
    CHECK_EQ(words_of(make(op::and_, {d64(x(1)), u64r(x(2)), imm(-16)})), words({0x927cec41}));
    // eor x1, x2, #0x8000000000000000
    CHECK_EQ(words_of(make(op::eor, {d64(x(1)), u64r(x(2)), imm(INT64_MIN)})), words({0xd2410041}));
    // orr w1, w2, #0x80000000
    CHECK_EQ(words_of(make(op::orr, {d32(x(1)), u32r(x(2)), imm(0x80000000)})),
             words({0x32010041}));
    // tst x1, #1
    CHECK_EQ(words_of(make(op::tst, {u64r(x(1)), imm(1)})), words({0xf240003f}));
    // tst w1, w2
    CHECK_EQ(words_of(make(op::tst, {u32r(x(1)), u32r(x(2))})), words({0x6a02003f}));
    // mvn x1, x2
    CHECK_EQ(words_of(make(op::mvn, {d64(x(1)), u64r(x(2))})), words({0xaa2203e1}));
    // lsl x1, x2, x3
    CHECK_EQ(words_of(make(op::lsl, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0x9ac32041}));
    // lsr x1, x2, x3
    CHECK_EQ(words_of(make(op::lsr, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0x9ac32441}));
    // asr w1, w2, w3
    CHECK_EQ(words_of(make(op::asr, {d32(x(1)), u32r(x(2)), u32r(x(3))})), words({0x1ac32841}));
    // lsl x1, x2, #3
    CHECK_EQ(words_of(make(op::lsl, {d64(x(1)), u64r(x(2)), imm(3)})), words({0xd37df041}));
    // lsr x1, x2, #63
    CHECK_EQ(words_of(make(op::lsr, {d64(x(1)), u64r(x(2)), imm(63)})), words({0xd37ffc41}));
    // asr x1, x2, #7
    CHECK_EQ(words_of(make(op::asr, {d64(x(1)), u64r(x(2)), imm(7)})), words({0x9347fc41}));
    // lsl w1, w2, #31
    CHECK_EQ(words_of(make(op::lsl, {d32(x(1)), u32r(x(2)), imm(31)})), words({0x53010041}));
    // ubfx x1, x2, #0, #8
    CHECK_EQ(words_of(make(op::ubfx, {d64(x(1)), u64r(x(2)), imm(0), imm(8)})),
             words({0xd3401c41}));
    // sbfx x1, x2, #0, #32
    CHECK_EQ(words_of(make(op::sbfx, {d64(x(1)), u64r(x(2)), imm(0), imm(32)})),
             words({0x93407c41}));
    // sbfx x1, x2, #4, #7
    CHECK_EQ(words_of(make(op::sbfx, {d64(x(1)), u64r(x(2)), imm(4), imm(7)})),
             words({0x93442841}));
    // mul x1, x2, x3
    CHECK_EQ(words_of(make(op::mul, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0x9b037c41}));
    // mul w1, w2, w3
    CHECK_EQ(words_of(make(op::mul, {d32(x(1)), u32r(x(2)), u32r(x(3))})), words({0x1b037c41}));
    // umulh x1, x2, x3
    CHECK_EQ(words_of(make(op::umulh, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0x9bc37c41}));
    // smulh x1, x2, x3
    CHECK_EQ(words_of(make(op::smulh, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0x9b437c41}));
    // udiv x1, x2, x3
    CHECK_EQ(words_of(make(op::udiv, {d64(x(1)), u64r(x(2)), u64r(x(3))})), words({0x9ac30841}));
    // sdiv w1, w2, w3
    CHECK_EQ(words_of(make(op::sdiv, {d32(x(1)), u32r(x(2)), u32r(x(3))})), words({0x1ac30c41}));
    // csel x1, x2, x3, lt
    CHECK_EQ(words_of(make_cond(op::csel, cond::lt, {d64(x(1)), u64r(x(2)), u64r(x(3))})),
             words({0x9a83b041}));
    // cset x1, eq
    CHECK_EQ(words_of(make_cond(op::cset, cond::eq, {d64(x(1))})), words({0x9a9f17e1}));
    // cset w1, hi
    CHECK_EQ(words_of(make_cond(op::cset, cond::hi, {d32(x(1))})), words({0x1a9f97e1}));
    // fadd d0, d1, d2
    CHECK_EQ(words_of(make(op::fadd, {d64(v(0)), u64r(v(1)), u64r(v(2))})), words({0x1e622820}));
    // fsub s0, s1, s2
    CHECK_EQ(words_of(make(op::fsub, {d32(v(0)), u32r(v(1)), u32r(v(2))})), words({0x1e223820}));
    // fmul d3, d4, d5
    CHECK_EQ(words_of(make(op::fmul, {d64(v(3)), u64r(v(4)), u64r(v(5))})), words({0x1e650883}));
    // fdiv s3, s4, s5
    CHECK_EQ(words_of(make(op::fdiv, {d32(v(3)), u32r(v(4)), u32r(v(5))})), words({0x1e251883}));
    // fneg d1, d2
    CHECK_EQ(words_of(make(op::fneg, {d64(v(1)), u64r(v(2))})), words({0x1e614041}));
    // fneg s1, s2
    CHECK_EQ(words_of(make(op::fneg, {d32(v(1)), u32r(v(2))})), words({0x1e214041}));
    // fcvt d1, s2
    CHECK_EQ(words_of(make(op::fcvt, {d64(v(1)), u32r(v(2))})), words({0x1e22c041}));
    // fcvt s1, d2
    CHECK_EQ(words_of(make(op::fcvt, {d32(v(1)), u64r(v(2))})), words({0x1e624041}));
    // fcmp d1, d2
    CHECK_EQ(words_of(make(op::fcmp, {u64r(v(1)), u64r(v(2))})), words({0x1e622020}));
    // fcmp s1, s2
    CHECK_EQ(words_of(make(op::fcmp, {u32r(v(1)), u32r(v(2))})), words({0x1e222020}));
    // fcsel d1, d2, d3, ne
    CHECK_EQ(words_of(make_cond(op::fcsel, cond::ne, {d64(v(1)), u64r(v(2)), u64r(v(3))})),
             words({0x1e631c41}));
    // scvtf d1, x2
    CHECK_EQ(words_of(make(op::scvtf, {d64(v(1)), u64r(x(2))})), words({0x9e620041}));
    // scvtf s1, x2
    CHECK_EQ(words_of(make(op::scvtf, {d32(v(1)), u64r(x(2))})), words({0x9e220041}));
    // ucvtf d1, x2
    CHECK_EQ(words_of(make(op::ucvtf, {d64(v(1)), u64r(x(2))})), words({0x9e630041}));
    // scvtf d1, w2
    CHECK_EQ(words_of(make(op::scvtf, {d64(v(1)), u32r(x(2))})), words({0x1e620041}));
    // fcvtzs x1, d2
    CHECK_EQ(words_of(make(op::fcvtzs, {d64(x(1)), u64r(v(2))})), words({0x9e780041}));
    // fcvtzu x1, s2
    CHECK_EQ(words_of(make(op::fcvtzu, {d64(x(1)), u32r(v(2))})), words({0x9e390041}));
    // fcvtzs w1, d2
    CHECK_EQ(words_of(make(op::fcvtzs, {d32(x(1)), u64r(v(2))})), words({0x1e780041}));
    // ldr x1, [x2]
    CHECK_EQ(words_of(make(op::ldr, {d64(x(1)), mem(x(2), 0, 8)})), words({0xf9400041}));
    // ldr x1, [x2, #32760]
    CHECK_EQ(words_of(make(op::ldr, {d64(x(1)), mem(x(2), 32760, 8)})), words({0xf97ffc41}));
    // ldur x1, [x2, #-8]
    CHECK_EQ(words_of(make(op::ldr, {d64(x(1)), mem(x(2), -8, 8)})), words({0xf85f8041}));
    // ldur x1, [x2, #3]
    CHECK_EQ(words_of(make(op::ldr, {d64(x(1)), mem(x(2), 3, 8)})), words({0xf8403041}));
    // ldr w1, [sp, #4]
    CHECK_EQ(words_of(make(op::ldr, {d32(x(1)), mem(sp, 4, 4)})), words({0xb94007e1}));
    // ldrh w1, [x2, #6]
    CHECK_EQ(words_of(make(op::ldr, {operand::def_reg(x(1), 2), mem(x(2), 6, 2)})),
             words({0x79400c41}));
    // ldrb w1, [x2, #4095]
    CHECK_EQ(words_of(make(op::ldr, {operand::def_reg(x(1), 1), mem(x(2), 4095, 1)})),
             words({0x397ffc41}));
    // str x1, [sp, #16]
    CHECK_EQ(words_of(make(op::str, {u64r(x(1)), mem(sp, 16, 8)})), words({0xf9000be1}));
    // strb w1, [x2, #1]
    CHECK_EQ(words_of(make(op::str, {operand::use_reg(x(1), 1), mem(x(2), 1, 1)})),
             words({0x39000441}));
    // strh w1, [x2, #2]
    CHECK_EQ(words_of(make(op::str, {operand::use_reg(x(1), 2), mem(x(2), 2, 2)})),
             words({0x79000441}));
    // str w1, [x2, #8]
    CHECK_EQ(words_of(make(op::str, {u32r(x(1)), mem(x(2), 8, 4)})), words({0xb9000841}));
    // stur x1, [x29, #-16]
    CHECK_EQ(words_of(make(op::str, {u64r(x(1)), mem(x(29), -16, 8)})), words({0xf81f03a1}));
    // ldr d1, [x2, #8]
    CHECK_EQ(words_of(make(op::ldr, {d64(v(1)), mem(x(2), 8, 8)})), words({0xfd400441}));
    // ldr s1, [x2, #4]
    CHECK_EQ(words_of(make(op::ldr, {d32(v(1)), mem(x(2), 4, 4)})), words({0xbd400441}));
    // str d1, [sp, #8]
    CHECK_EQ(words_of(make(op::str, {u64r(v(1)), mem(sp, 8, 8)})), words({0xfd0007e1}));
    // stur d9, [x29, #-24]
    CHECK_EQ(words_of(make(op::str, {u64r(v(9)), mem(x(29), -24, 8)})), words({0xfc1e83a9}));
    // ldr q1, [x2, #16]
    CHECK_EQ(words_of(make(op::ldr, {operand::def_reg(v(1), 16), mem(x(2), 16, 16)})),
             words({0x3dc00441}));
    // str q1, [x2, #32]
    CHECK_EQ(words_of(make(op::str, {operand::use_reg(v(1), 16), mem(x(2), 32, 16)})),
             words({0x3d800841}));
    // stp x29, x30, [sp, #-16]!
    CHECK_EQ(words_of(make(op::stp_pre, {u64r(x(29)), u64r(x(30)), mem(sp, -16, 8)})),
             words({0xa9bf7bfd}));
    // ldp x29, x30, [sp], #16
    CHECK_EQ(words_of(make(op::ldp_post, {d64(x(29)), d64(x(30)), mem(sp, 16, 8)})),
             words({0xa8c17bfd}));
    // stp d8, d9, [sp, #-16]!
    CHECK_EQ(words_of(make(op::stp_pre, {u64r(v(8)), u64r(v(9)), mem(sp, -16, 8)})),
             words({0x6dbf27e8}));
    // ldp d8, d9, [sp], #16
    CHECK_EQ(words_of(make(op::ldp_post, {d64(v(8)), d64(v(9)), mem(sp, 16, 8)})),
             words({0x6cc127e8}));
    // add x0, x29, #24
    CHECK_EQ(words_of(make(op::addr, {d64(x(0)), mem(x(29), 24, 8)})), words({0x910063a0}));
    // sub x0, x29, #24
    CHECK_EQ(words_of(make(op::addr, {d64(x(0)), mem(x(29), -24, 8)})), words({0xd10063a0}));
    // add x0, sp, #1, lsl #12; add x0, x0, #8
    CHECK_EQ(words_of(make(op::addr, {d64(x(0)), mem(sp, 4104, 8)})),
             words({0x914007e0, 0x91002000}));
    // blr x3
    CHECK_EQ(words_of(make(op::blr, {u64r(x(3))})), words({0xd63f0060}));
    // ret
    CHECK_EQ(words_of(make(op::ret, {})), words({0xd65f03c0}));
    // svc #0
    CHECK_EQ(words_of(make(op::svc, {imm(0)})), words({0xd4000001}));
    // brk #0x3e8
    CHECK_EQ(words_of(make(op::brk, {imm(1000)})), words({0xd4207d00}));
    // fcvtxn s3, d4; clz x1, x2; fcvt h1, s2; fcvt s1, h2; fcvt d1, h2; fcvt h1, d2
    CHECK_EQ(words_of(make(op::fcvtxn, {d32(v(3)), u64r(v(4))})), words({0x7e616883}));
    CHECK_EQ(words_of(make(op::clz, {d64(x(1)), u64r(x(2))})), words({0xdac01041}));
    CHECK_EQ(words_of(make(op::fcvt, {operand::def_reg(v(1), 2), u32r(v(2))})),
             words({0x1e23c041}));
    CHECK_EQ(words_of(make(op::fcvt, {d32(v(1)), operand::use_reg(v(2), 2)})), words({0x1ee24041}));
    CHECK_EQ(words_of(make(op::fcvt, {d64(v(1)), operand::use_reg(v(2), 2)})), words({0x1ee2c041}));
    CHECK_EQ(words_of(make(op::fcvt, {operand::def_reg(v(1), 2), u64r(v(2))})),
             words({0x1e63c041}));
    // mrs x3, id_aa64isar0_el1; mrs x0, id_aa64isar1_el1; mrs x17, id_aa64pfr0_el1
    CHECK_EQ(words_of(make(op::mrs, {d64(x(3)), imm(id_aa64isar0_el1)})), words({0xd5380603}));
    CHECK_EQ(words_of(make(op::mrs, {d64(x(0)), imm(id_aa64isar1_el1)})), words({0xd5380620}));
    CHECK_EQ(words_of(make(op::mrs, {d64(x(17)), imm(id_aa64pfr0_el1)})), words({0xd5380411}));
    // nop
    CHECK_EQ(words_of(make(op::nop, {})), words({0xd503201f}));
}

// Advanced SIMD forms, against the GNU assembler.
ALPINE_TEST(aarch64_encoder, vectors) {
    // add v1.16b, v2.16b, v3.16b
    CHECK_EQ(words_of(make_lanes(op::vadd, 1, {q(1), q(2), q(3)})), words({0x4e238441}));
    // add v1.8h, v2.8h, v3.8h
    CHECK_EQ(words_of(make_lanes(op::vadd, 2, {q(1), q(2), q(3)})), words({0x4e638441}));
    // add v1.4s, v2.4s, v3.4s
    CHECK_EQ(words_of(make_lanes(op::vadd, 4, {q(1), q(2), q(3)})), words({0x4ea38441}));
    // add v1.2d, v2.2d, v3.2d
    CHECK_EQ(words_of(make_lanes(op::vadd, 8, {q(1), q(2), q(3)})), words({0x4ee38441}));
    // sub v1.2d, v2.2d, v3.2d
    CHECK_EQ(words_of(make_lanes(op::vsub, 8, {q(1), q(2), q(3)})), words({0x6ee38441}));
    // mul v1.8h, v2.8h, v3.8h
    CHECK_EQ(words_of(make_lanes(op::vmul, 2, {q(1), q(2), q(3)})), words({0x4e639c41}));
    // and v1.16b, v2.16b, v3.16b
    CHECK_EQ(words_of(make_lanes(op::vand, 1, {q(1), q(2), q(3)})), words({0x4e231c41}));
    // orr v1.16b, v2.16b, v3.16b
    CHECK_EQ(words_of(make_lanes(op::vorr, 1, {q(1), q(2), q(3)})), words({0x4ea31c41}));
    // eor v1.16b, v2.16b, v3.16b
    CHECK_EQ(words_of(make_lanes(op::veor, 1, {q(1), q(2), q(3)})), words({0x6e231c41}));
    // bsl v1.16b, v2.16b, v3.16b
    CHECK_EQ(words_of(make_lanes(op::vbsl, 1, {q(1), q(2), q(3)})), words({0x6e631c41}));
    // mvn v1.16b, v2.16b
    CHECK_EQ(words_of(make_lanes(op::vnot, 1, {q(1), q(2)})), words({0x6e205841}));
    // neg v1.4s, v2.4s
    CHECK_EQ(words_of(make_lanes(op::vneg, 4, {q(1), q(2)})), words({0x6ea0b841}));
    // shl v1.4s, v2.4s, #5
    CHECK_EQ(words_of(make_lanes(op::vshl, 4, {q(1), q(2), imm(5)})), words({0x4f255441}));
    // shl v1.2d, v2.2d, #63
    CHECK_EQ(words_of(make_lanes(op::vshl, 8, {q(1), q(2), imm(63)})), words({0x4f7f5441}));
    // ushr v1.8h, v2.8h, #3
    CHECK_EQ(words_of(make_lanes(op::vushr, 2, {q(1), q(2), imm(3)})), words({0x6f1d0441}));
    // sshr v1.16b, v2.16b, #7
    CHECK_EQ(words_of(make_lanes(op::vsshr, 1, {q(1), q(2), imm(7)})), words({0x4f090441}));
    // sshr v1.2d, v2.2d, #1
    CHECK_EQ(words_of(make_lanes(op::vsshr, 8, {q(1), q(2), imm(1)})), words({0x4f7f0441}));
    // ushl v1.4s, v2.4s, v3.4s
    CHECK_EQ(words_of(make_lanes(op::vushl, 4, {q(1), q(2), q(3)})), words({0x6ea34441}));
    // sshl v1.2d, v2.2d, v3.2d
    CHECK_EQ(words_of(make_lanes(op::vsshl, 8, {q(1), q(2), q(3)})), words({0x4ee34441}));
    // cmeq v1.4s, v2.4s, v3.4s
    CHECK_EQ(words_of(make_lanes(op::vcmeq, 4, {q(1), q(2), q(3)})), words({0x6ea38c41}));
    // cmgt v1.2d, v2.2d, v3.2d
    CHECK_EQ(words_of(make_lanes(op::vcmgt, 8, {q(1), q(2), q(3)})), words({0x4ee33441}));
    // cmge v1.16b, v2.16b, v3.16b
    CHECK_EQ(words_of(make_lanes(op::vcmge, 1, {q(1), q(2), q(3)})), words({0x4e233c41}));
    // cmhi v1.8h, v2.8h, v3.8h
    CHECK_EQ(words_of(make_lanes(op::vcmhi, 2, {q(1), q(2), q(3)})), words({0x6e633441}));
    // cmhs v1.4s, v2.4s, v3.4s
    CHECK_EQ(words_of(make_lanes(op::vcmhs, 4, {q(1), q(2), q(3)})), words({0x6ea33c41}));
    // fadd v1.4s, v2.4s, v3.4s
    CHECK_EQ(words_of(make_lanes(op::vfadd, 4, {q(1), q(2), q(3)})), words({0x4e23d441}));
    // fadd v1.2d, v2.2d, v3.2d
    CHECK_EQ(words_of(make_lanes(op::vfadd, 8, {q(1), q(2), q(3)})), words({0x4e63d441}));
    // fsub v1.2d, v2.2d, v3.2d
    CHECK_EQ(words_of(make_lanes(op::vfsub, 8, {q(1), q(2), q(3)})), words({0x4ee3d441}));
    // fmul v1.4s, v2.4s, v3.4s
    CHECK_EQ(words_of(make_lanes(op::vfmul, 4, {q(1), q(2), q(3)})), words({0x6e23dc41}));
    // fdiv v1.2d, v2.2d, v3.2d
    CHECK_EQ(words_of(make_lanes(op::vfdiv, 8, {q(1), q(2), q(3)})), words({0x6e63fc41}));
    // fneg v1.4s, v2.4s
    CHECK_EQ(words_of(make_lanes(op::vfneg, 4, {q(1), q(2)})), words({0x6ea0f841}));
    // fcmeq v1.2d, v2.2d, v3.2d
    CHECK_EQ(words_of(make_lanes(op::vfcmeq, 8, {q(1), q(2), q(3)})), words({0x4e63e441}));
    // fcmge v1.4s, v2.4s, v3.4s
    CHECK_EQ(words_of(make_lanes(op::vfcmge, 4, {q(1), q(2), q(3)})), words({0x6e23e441}));
    // fcmgt v1.2d, v2.2d, v3.2d
    CHECK_EQ(words_of(make_lanes(op::vfcmgt, 8, {q(1), q(2), q(3)})), words({0x6ee3e441}));
    // scvtf v1.4s, v2.4s
    CHECK_EQ(words_of(make_lanes(op::vscvtf, 4, {q(1), q(2)})), words({0x4e21d841}));
    // ucvtf v1.2d, v2.2d
    CHECK_EQ(words_of(make_lanes(op::vucvtf, 8, {q(1), q(2)})), words({0x6e61d841}));
    // fcvtzs v1.2d, v2.2d
    CHECK_EQ(words_of(make_lanes(op::vfcvtzs, 8, {q(1), q(2)})), words({0x4ee1b841}));
    // fcvtzu v1.4s, v2.4s
    CHECK_EQ(words_of(make_lanes(op::vfcvtzu, 4, {q(1), q(2)})), words({0x6ea1b841}));
    // dup v1.16b, w2
    CHECK_EQ(words_of(make_lanes(op::vdup, 1, {q(1), u32r(x(2))})), words({0x4e010c41}));
    // dup v1.2d, x2
    CHECK_EQ(words_of(make_lanes(op::vdup, 8, {q(1), u64r(x(2))})), words({0x4e080c41}));
    // mov v1.s[3], w2
    CHECK_EQ(words_of(make_lanes(op::vins, 4, {q(1), u32r(x(2)), imm(3)})), words({0x4e1c1c41}));
    // mov v1.d[1], x2
    CHECK_EQ(words_of(make_lanes(op::vins, 8, {q(1), u64r(x(2)), imm(1)})), words({0x4e181c41}));
    // mov v1.b[9], w2
    CHECK_EQ(words_of(make_lanes(op::vins, 1, {q(1), u32r(x(2)), imm(9)})), words({0x4e131c41}));
    // mov v1.h[5], v2.h[2]
    CHECK_EQ(words_of(make_lanes(op::vinsel, 2, {q(1), q(2), imm(5), imm(2)})),
             words({0x6e162441}));
    // mov v1.d[0], v2.d[1]
    CHECK_EQ(words_of(make_lanes(op::vinsel, 8, {q(1), q(2), imm(0), imm(1)})),
             words({0x6e084441}));
    // umov w1, v2.b[15]
    CHECK_EQ(words_of(make_lanes(op::vumov, 1, {d32(x(1)), q(2), imm(15)})), words({0x0e1f3c41}));
    // umov w1, v2.h[3]
    CHECK_EQ(words_of(make_lanes(op::vumov, 2, {d32(x(1)), q(2), imm(3)})), words({0x0e0e3c41}));
    // mov w1, v2.s[2]
    CHECK_EQ(words_of(make_lanes(op::vumov, 4, {d32(x(1)), q(2), imm(2)})), words({0x0e143c41}));
    // mov x1, v2.d[1]
    CHECK_EQ(words_of(make_lanes(op::vumov, 8, {d64(x(1)), q(2), imm(1)})), words({0x4e183c41}));
    // mov s1, v2.s[3]
    CHECK_EQ(words_of(make_lanes(op::vdupel, 4, {d32(v(1)), q(2), imm(3)})), words({0x5e1c0441}));
    // mov d1, v2.d[1]
    CHECK_EQ(words_of(make_lanes(op::vdupel, 8, {d64(v(1)), q(2), imm(1)})), words({0x5e180441}));
    // dup v1.4s, v2.s[3]
    CHECK_EQ(words_of(make_lanes(op::vduplane, 4, {q(1), q(2), imm(3)})), words({0x4e1c0441}));
    // dup v1.16b, v2.b[9]
    CHECK_EQ(words_of(make_lanes(op::vduplane, 1, {q(1), q(2), imm(9)})), words({0x4e130441}));
    // dup v1.2d, v2.d[1]
    CHECK_EQ(words_of(make_lanes(op::vduplane, 8, {q(1), q(2), imm(1)})), words({0x4e180441}));
    // movi v1.2d, #0
    CHECK_EQ(words_of(make_lanes(op::vmovi0, 8, {q(1)})), words({0x6f00e401}));
}

ALPINE_TEST(aarch64_encoder, logical_immediates) {
    // Each pattern and its N:immr:imms fields, from the GNU assembler.
    CHECK_EQ(logical_immediate(0xff, 64).value_or(0), 0x1007u);
    CHECK_EQ(logical_immediate(0x5555555555555555, 64).value_or(0), 0x03cu);
    CHECK_EQ(logical_immediate(0xfffffffffffffff0, 64).value_or(0), 0x1f3bu);
    CHECK_EQ(logical_immediate(0x8000000000000000, 64).value_or(0), 0x1040u);
    CHECK_EQ(logical_immediate(0x80000000, 32).value_or(0), 0x040u);
    CHECK(!logical_immediate(0, 64).has_value());
    CHECK(!logical_immediate(~u64{0}, 64).has_value());
    CHECK(!logical_immediate(0x12345, 64).has_value());
    CHECK(!logical_immediate(0xffffffff, 32).has_value());
}

ALPINE_TEST(aarch64_encoder, symbols_and_branches) {
    // adrp and add (or ldr from the GOT) with their relocations, and calls.
    mir::memory m;
    m.symbol = 3;
    m.disp = 8;
    auto address = encode(make(op::addr, {d64(x(1)), operand::mem_ref(m, 8)}));
    REQUIRE(address.has_value());
    CHECK_EQ(address->code, words({0x90000001, 0x91000021}));
    REQUIRE(address->relocs.size() == 2);
    CHECK(address->relocs[0].kind == obj::reloc_kind::page21);
    CHECK_EQ(address->relocs[1].offset, 4u);
    CHECK(address->relocs[1].kind == obj::reloc_kind::lo12);
    CHECK_EQ(address->relocs[1].addend, 8);
    m.disp = 0;
    m.got = true;
    auto got = encode(make(op::addr, {d64(x(2)), operand::mem_ref(m, 8)}));
    REQUIRE(got.has_value());
    CHECK_EQ(got->code, words({0x90000002, 0xf9400042}));
    CHECK(got->relocs[0].kind == obj::reloc_kind::got_page21);
    CHECK(got->relocs[1].kind == obj::reloc_kind::got_lo12);
    auto call = encode(make(op::bl, {operand::symbol_ref(5)}));
    REQUIRE(call.has_value());
    CHECK_EQ(call->code, words({0x94000000}));
    CHECK(call->relocs[0].kind == obj::reloc_kind::call26);
    CHECK_EQ(call->relocs[0].symbol, 5u);

    // Branches within a function: forward, backward, conditional and compare-and-branch.
    mir::function f("f");
    f.add_block("a");
    f.add_block("b");
    f.blocks()[0].instrs = {
        make_cond(op::bcc, cond::ne, {operand::block_ref(1)}),
        make(op::cbz, {u64r(x(3)), operand::block_ref(1)}),
        make(op::b, {operand::block_ref(1)}),
    };
    f.blocks()[1].instrs = {
        make(op::cbnz, {u32r(x(4)), operand::block_ref(0)}),
        make(op::b, {operand::block_ref(0)}),
    };
    auto code = encode(f);
    REQUIRE(code.has_value());
    // b.ne +12; cbz x3, +8; b +4; cbnz w4, -12; b -16
    CHECK_EQ(code->code, words({0x54000061, 0xb4000043, 0x14000001, 0x35ffffa4, 0x17fffffc}));
}

ALPINE_TEST(aarch64_encoder, rejects) {
    CHECK(!encode(make(op::add, {d64(x(0)), u64r(x(1)), imm(4097)})).has_value());
    CHECK(!encode(make(op::and_, {d64(x(0)), u64r(x(1)), imm(0x12345)})).has_value());
    CHECK(!encode(make(op::ldr, {d64(x(0)), mem(x(1), 32768, 8)})).has_value());
    CHECK(!encode(make(op::ldr, {d64(x(0)), mem(x(1), 257, 8)})).has_value());
    CHECK(!encode(make(op::add, {d64(mir::first_virtual), u64r(x(1)), imm(1)})).has_value());
}

ALPINE_TEST(aarch64_encoder, pairs_and_bit_tests) {
    // Checked against GNU as.
    // stp x20, x19, [x29, #-16]; ldp x20, x19, [x29, #-16]
    CHECK_EQ(words_of(make(op::stp, {u64r(x(20)), u64r(x(19)), mem(x(29), -16, 8)})),
             words({0xa93f4fb4}));
    CHECK_EQ(words_of(make(op::ldp, {d64(x(20)), d64(x(19)), mem(x(29), -16, 8)})),
             words({0xa97f4fb4}));
    // stp d9, d8, [x29, #-32]; ldp d9, d8, [x29, #-32]
    CHECK_EQ(words_of(make(op::stp, {u64r(v(9)), u64r(v(8)), mem(x(29), -32, 8)})),
             words({0x6d3e23a9}));
    CHECK_EQ(words_of(make(op::ldp, {d64(v(9)), d64(v(8)), mem(x(29), -32, 8)})),
             words({0x6d7e23a9}));

    // a: tbz x3, #0, b; tbnz w4, #5, a; tbnz x1, #40, a; b: (empty)
    mir::function f("f");
    f.add_block("a");
    f.add_block("b");
    f.blocks()[0].instrs = {
        make(op::tbz, {u64r(x(3)), imm(0), operand::block_ref(1)}),
        make(op::tbnz, {u32r(x(4)), imm(5), operand::block_ref(0)}),
        make(op::tbnz, {u64r(x(1)), imm(40), operand::block_ref(0)}),
    };
    f.blocks()[1].instrs = {make(op::ret, {})};
    auto code = encode(f);
    REQUIRE(code.has_value());
    CHECK_EQ(code->code, words({0x36000063, 0x372fffe4, 0xb747ffc1, 0xd65f03c0}));

    // A test that cannot reach becomes tst and b.cond.
    mir::function far("far");
    far.add_block("a");
    far.add_block("b");
    far.blocks()[0].instrs = {make(op::tbnz, {u64r(x(3)), imm(2), operand::block_ref(1)})};
    for (int n = 0; n < 9000; ++n) {
        far.blocks()[0].instrs.push_back(make(op::add, {d64(x(0)), u64r(x(0)), imm(1)}));
    }
    far.blocks()[1].instrs = {make(op::ret, {})};
    auto long_code = encode(far);
    REQUIRE(long_code.has_value());
    // tst x3, #4; b.ne b (9001 instructions on)
    CHECK_EQ(std::vector<u8>(long_code->code.begin(), long_code->code.begin() + 8),
             words({0xf27e007f, 0x54046521}));
}
