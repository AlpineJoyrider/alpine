#include "../framework/test.hpp"

#include "alpine/obj/object.hpp"
#include "alpine/x86/encoder.hpp"
#include "alpine/x86/x86.hpp"

#include <initializer_list>
#include <vector>

using namespace alpine;
using namespace alpine::x86;
using mir::operand;

// The expected bytes come from the GNU assembler, so the encoder is checked against an
// independent implementation.

namespace {

std::vector<u8> bytes_of(const mir::instr& i) {
    auto encoded = encode(i);
    if (!encoded) {
        return {};
    }
    return encoded->code;
}

std::vector<u8> expect(std::initializer_list<u8> b) {
    return b;
}

operand reg64(mir::reg r) {
    return operand::use_reg(r, 8);
}
operand reg32(mir::reg r) {
    return operand::use_reg(r, 4);
}
operand reg8(mir::reg r) {
    return operand::use_reg(r, 1);
}
operand def64(mir::reg r) {
    return operand::def_reg(r, 8);
}
operand def32(mir::reg r) {
    return operand::def_reg(r, 4);
}

operand mem(mir::reg base, i32 disp, u8 size) {
    mir::memory m;
    m.base = base;
    m.disp = disp;
    return operand::mem_ref(m, size);
}

constexpr mir::reg r12 = reg_of(gpr::r12);
constexpr mir::reg r13 = reg_of(gpr::r13);

} // namespace

ALPINE_TEST(x86_encoder, moves) {
    CHECK_EQ(bytes_of(make(op::mov, {def64(rax), reg64(rbx)})), expect({0x48, 0x89, 0xd8}));
    CHECK_EQ(bytes_of(make(op::mov, {def32(r10), reg32(r11)})), expect({0x45, 0x89, 0xda}));
    CHECK_EQ(bytes_of(make(op::mov, {mem(rbp, -16, 8), reg64(r10)})),
             expect({0x4c, 0x89, 0x55, 0xf0}));
    CHECK_EQ(bytes_of(make(op::mov, {def64(r11), mem(rbp, -24, 8)})),
             expect({0x4c, 0x8b, 0x5d, 0xe8}));
    CHECK_EQ(bytes_of(make(op::mov, {mem(rsp, 8, 2), operand::use_reg(rax, 2)})),
             expect({0x66, 0x89, 0x44, 0x24, 0x08}));
    CHECK_EQ(bytes_of(make(op::mov, {mem(r12, 0, 1), reg8(rsi)})),
             expect({0x41, 0x88, 0x34, 0x24}));
    CHECK_EQ(bytes_of(make(op::mov, {def64(rax), operand::immediate(0x123456789, 8)})),
             expect({0x48, 0xb8, 0x89, 0x67, 0x45, 0x23, 0x01, 0x00, 0x00, 0x00}));
    CHECK_EQ(bytes_of(make(op::mov, {def32(rcx), operand::immediate(7, 4)})),
             expect({0xb9, 0x07, 0x00, 0x00, 0x00}));
    CHECK_EQ(bytes_of(make(op::mov, {mem(rbp, -8, 8), operand::immediate(-1, 8)})),
             expect({0x48, 0xc7, 0x45, 0xf8, 0xff, 0xff, 0xff, 0xff}));
}

ALPINE_TEST(x86_encoder, extensions_and_addresses) {
    CHECK_EQ(bytes_of(make(op::movzx, {def32(rax), mem(rbp, -8, 1)})),
             expect({0x0f, 0xb6, 0x45, 0xf8}));
    mir::memory indexed;
    indexed.base = rbx;
    indexed.index = rcx;
    indexed.scale = 4;
    indexed.disp = 16;
    CHECK_EQ(bytes_of(make(op::movsx, {def64(rax), operand::mem_ref(indexed, 2)})),
             expect({0x48, 0x0f, 0xbf, 0x44, 0x8b, 0x10}));
    // r13 as a base always needs a displacement byte.
    CHECK_EQ(bytes_of(make(op::movsx, {def64(rax), mem(r13, 0, 4)})),
             expect({0x49, 0x63, 0x45, 0x00}));
    CHECK_EQ(bytes_of(make(op::lea, {def64(rax), mem(rbp, -32, 8)})),
             expect({0x48, 0x8d, 0x45, 0xe0}));
}

ALPINE_TEST(x86_encoder, arithmetic) {
    CHECK_EQ(bytes_of(make(op::add, {operand::use_def_reg(rax, 8), operand::immediate(1, 8)})),
             expect({0x48, 0x83, 0xc0, 0x01}));
    CHECK_EQ(bytes_of(make(op::sub, {operand::use_def_reg(r10, 8), operand::immediate(300, 8)})),
             expect({0x49, 0x81, 0xea, 0x2c, 0x01, 0x00, 0x00}));
    CHECK_EQ(bytes_of(make(op::and_, {operand::use_def_reg(rax, 4), reg32(rcx)})),
             expect({0x21, 0xc8}));
    CHECK_EQ(bytes_of(make(op::xor_, {operand::use_def_reg(r11, 8), reg64(r11)})),
             expect({0x4d, 0x31, 0xdb}));
    CHECK_EQ(bytes_of(make(op::cmp, {mem(rbp, -8, 8), operand::immediate(0, 8)})),
             expect({0x48, 0x83, 0x7d, 0xf8, 0x00}));
    CHECK_EQ(bytes_of(make(op::test, {reg8(rax), reg8(rax)})), expect({0x84, 0xc0}));
    CHECK_EQ(bytes_of(make(op::imul, {operand::use_def_reg(r10, 8), reg64(r11)})),
             expect({0x4d, 0x0f, 0xaf, 0xd3}));
    CHECK_EQ(
        bytes_of(make(op::imul, {operand::def_reg(rax, 8), reg64(rcx), operand::immediate(3, 8)})),
        expect({0x48, 0x6b, 0xc1, 0x03}));
    CHECK_EQ(bytes_of(make(op::imul, {operand::def_reg(r10, 8), mem(rbp, -8, 8),
                                      operand::immediate(1000, 8)})),
             expect({0x4c, 0x69, 0x55, 0xf8, 0xe8, 0x03, 0x00, 0x00}));
    CHECK_EQ(bytes_of(make(op::neg, {operand::use_def_reg(rax, 8)})), expect({0x48, 0xf7, 0xd8}));
    CHECK_EQ(bytes_of(make(op::not_, {operand::use_def_reg(r9, 4)})), expect({0x41, 0xf7, 0xd1}));
    CHECK_EQ(bytes_of(make(op::shl, {operand::use_def_reg(rax, 8), operand::use_reg(rcx, 1)})),
             expect({0x48, 0xd3, 0xe0}));
    CHECK_EQ(bytes_of(make(op::sar, {operand::use_def_reg(r10, 8), operand::immediate(3, 1)})),
             expect({0x49, 0xc1, 0xfa, 0x03}));
    CHECK_EQ(bytes_of(make(op::cqo, {})), expect({0x48, 0x99}));
    CHECK_EQ(bytes_of(make(op::idiv, {reg64(rcx)})), expect({0x48, 0xf7, 0xf9}));
    CHECK_EQ(bytes_of(make(op::div, {reg32(r11)})), expect({0x41, 0xf7, 0xf3}));
}

ALPINE_TEST(x86_encoder, conditions_and_control) {
    CHECK_EQ(bytes_of(make_cond(op::setcc, cond::e, {operand::def_reg(rax, 1)})),
             expect({0x0f, 0x94, 0xc0}));
    CHECK_EQ(bytes_of(make_cond(op::setcc, cond::l, {operand::def_reg(r10, 1)})),
             expect({0x41, 0x0f, 0x9c, 0xc2}));
    CHECK_EQ(bytes_of(make_cond(op::cmovcc, cond::ne, {operand::use_def_reg(rax, 8), reg64(rbx)})),
             expect({0x48, 0x0f, 0x45, 0xc3}));
    CHECK_EQ(bytes_of(make(op::push, {reg64(rbp)})), expect({0x55}));
    CHECK_EQ(bytes_of(make(op::pop, {def64(r12)})), expect({0x41, 0x5c}));
    CHECK_EQ(bytes_of(make(op::push, {operand::immediate(5, 1)})), expect({0x6a, 0x05}));
    CHECK_EQ(bytes_of(make(op::push, {operand::immediate(-2, 1)})), expect({0x6a, 0xfe}));
    CHECK_EQ(bytes_of(make(op::push, {operand::immediate(1000, 4)})),
             expect({0x68, 0xe8, 0x03, 0x00, 0x00}));
    CHECK_EQ(bytes_of(make(op::ret, {})), expect({0xc3}));
    CHECK_EQ(bytes_of(make(op::syscall, {})), expect({0x0f, 0x05}));
    CHECK_EQ(bytes_of(make(op::ud2, {})), expect({0x0f, 0x0b}));
    CHECK_EQ(bytes_of(make(op::nop, {})), expect({0x90}));
}

ALPINE_TEST(x86_encoder, relocations) {
    // call sym: the plt32 addend points at the end of the instruction.
    auto call = encode(make(op::call, {operand::symbol_ref(3)}));
    REQUIRE(call.has_value());
    CHECK_EQ(call->code, expect({0xe8, 0x00, 0x00, 0x00, 0x00}));
    REQUIRE(call->relocs.size() == 1);
    CHECK_EQ(call->relocs[0].offset, u64{1});
    CHECK_EQ(call->relocs[0].symbol, u32{3});
    CHECK(call->relocs[0].kind == obj::reloc_kind::plt32);
    CHECK_EQ(call->relocs[0].addend, i64{-4});

    // mov dword [rip + sym + 8], 5: the immediate follows the displacement, so the
    // addend also accounts for it.
    mir::memory m;
    m.symbol = 2;
    m.disp = 8;
    auto store = encode(make(op::mov, {operand::mem_ref(m, 4), operand::immediate(5, 4)}));
    REQUIRE(store.has_value());
    CHECK_EQ(store->code, expect({0xc7, 0x05, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00}));
    REQUIRE(store->relocs.size() == 1);
    CHECK_EQ(store->relocs[0].offset, u64{2});
    CHECK(store->relocs[0].kind == obj::reloc_kind::pc32);
    CHECK_EQ(store->relocs[0].addend, i64{8 - 8});
}

ALPINE_TEST(x86_encoder, rejects_bad_operands) {
    CHECK(!encode(make(op::lea, {def64(rax), reg64(rbx)})).has_value());
    CHECK(!encode(make(op::shl, {operand::use_def_reg(rax, 8), reg8(rdx)})).has_value());
}

ALPINE_TEST(x86_encoder, sse) {
    auto x = [](u8 n, u8 size = 8) { return operand::use_reg(xmm(n), size); };
    auto dx = [](u8 n, u8 size = 8) { return operand::def_reg(xmm(n), size); };
    CHECK_EQ(bytes_of(make(op::movq, {dx(0), reg64(r10)})), expect({0x66, 0x49, 0x0f, 0x6e, 0xc2}));
    CHECK_EQ(bytes_of(make(op::movq, {dx(1, 4), reg32(r11)})),
             expect({0x66, 0x41, 0x0f, 0x6e, 0xcb}));
    CHECK_EQ(bytes_of(make(op::movq, {def64(r10), x(0)})), expect({0x66, 0x49, 0x0f, 0x7e, 0xc2}));
    CHECK_EQ(bytes_of(make(op::movq, {def32(r11), x(9, 4)})),
             expect({0x66, 0x45, 0x0f, 0x7e, 0xcb}));
    // movq xmm8, [rbp - 8] through the 66 REX.W 0F 6E form (GNU as picks F3 0F 7E).
    CHECK_EQ(bytes_of(make(op::movq, {dx(8), mem(rbp, -8, 8)})),
             expect({0x66, 0x4c, 0x0f, 0x6e, 0x45, 0xf8}));
    CHECK_EQ(bytes_of(make(op::movq, {dx(2), x(3)})), expect({0xf3, 0x0f, 0x7e, 0xd3}));
    CHECK_EQ(bytes_of(make(op::addf, {dx(0), x(1)})), expect({0xf2, 0x0f, 0x58, 0xc1}));
    CHECK_EQ(bytes_of(make(op::addf, {dx(8, 4), x(1, 4)})), expect({0xf3, 0x44, 0x0f, 0x58, 0xc1}));
    CHECK_EQ(bytes_of(make(op::subf, {dx(0), x(9)})), expect({0xf2, 0x41, 0x0f, 0x5c, 0xc1}));
    CHECK_EQ(bytes_of(make(op::mulf, {dx(1, 4), x(2, 4)})), expect({0xf3, 0x0f, 0x59, 0xca}));
    CHECK_EQ(bytes_of(make(op::divf, {dx(0), x(1)})), expect({0xf2, 0x0f, 0x5e, 0xc1}));
    CHECK_EQ(bytes_of(make(op::ucomif, {x(0), x(1)})), expect({0x66, 0x0f, 0x2e, 0xc1}));
    CHECK_EQ(bytes_of(make(op::ucomif, {x(1, 4), x(0, 4)})), expect({0x0f, 0x2e, 0xc8}));
    CHECK_EQ(bytes_of(make(op::cvtsi2f, {dx(0), reg64(r10)})),
             expect({0xf2, 0x49, 0x0f, 0x2a, 0xc2}));
    CHECK_EQ(bytes_of(make(op::cvtsi2f, {dx(1, 4), reg32(r11)})),
             expect({0xf3, 0x41, 0x0f, 0x2a, 0xcb}));
    CHECK_EQ(bytes_of(make(op::cvttf2si, {def64(r10), x(0)})),
             expect({0xf2, 0x4c, 0x0f, 0x2c, 0xd0}));
    CHECK_EQ(bytes_of(make(op::cvttf2si, {def32(r11), x(1, 4)})),
             expect({0xf3, 0x44, 0x0f, 0x2c, 0xd9}));
    CHECK_EQ(bytes_of(make(op::cvtf2f, {dx(0), x(1, 4)})), expect({0xf3, 0x0f, 0x5a, 0xc1}));
    CHECK_EQ(bytes_of(make(op::cvtf2f, {dx(1, 4), x(0)})), expect({0xf2, 0x0f, 0x5a, 0xc8}));
}

ALPINE_TEST(x86_encoder, wide_integer_helpers) {
    CHECK_EQ(bytes_of(make(op::adc, {operand::use_def_reg(r10, 8), reg64(r11)})),
             expect({0x4d, 0x11, 0xda}));
    CHECK_EQ(bytes_of(make(op::sbb, {operand::use_def_reg(rax, 8), operand::immediate(0, 8)})),
             expect({0x48, 0x83, 0xd8, 0x00}));
    CHECK_EQ(bytes_of(make(op::adc, {mem(rbp, -8, 8), operand::immediate(1, 8)})),
             expect({0x48, 0x83, 0x55, 0xf8, 0x01}));
    CHECK_EQ(bytes_of(make(op::mul, {reg64(r11)})), expect({0x49, 0xf7, 0xe3}));
    CHECK_EQ(bytes_of(make(op::shld,
                           {operand::use_def_reg(r10, 8), reg64(r11), operand::use_reg(rcx, 1)})),
             expect({0x4d, 0x0f, 0xa5, 0xda}));
    CHECK_EQ(bytes_of(make(op::shrd,
                           {operand::use_def_reg(rax, 8), reg64(rdx), operand::use_reg(rcx, 1)})),
             expect({0x48, 0x0f, 0xad, 0xd0}));
}

namespace {

/// A function that jumps (forward to block 2, or backward to block 0) over n one-byte nops.
std::vector<u8> jump_over(usize n, bool forward) {
    mir::function f("f");
    f.add_block("a");
    f.add_block("b");
    f.add_block("c");
    auto& b = f.blocks();
    if (forward) {
        b[0].instrs = {make(op::jmp, {operand::block_ref(2)})};
    }
    for (usize k = 0; k < n; ++k) {
        b[1].instrs.push_back(make(op::nop, {}));
    }
    if (!forward) {
        b[1].instrs.push_back(make_cond(op::jcc, cond::ne, {operand::block_ref(0)}));
    }
    b[2].instrs = {make(op::ret, {})};
    auto encoded = encode(f);
    return encoded ? encoded->code : std::vector<u8>{};
}

} // namespace

// Branches are rel8 while their target is within reach, and rel32 beyond it.
ALPINE_TEST(x86_encoder, branch_relaxation) {
    std::vector<u8> near = jump_over(127, true);
    CHECK_EQ(near.size(), 2U + 127U + 1U);
    CHECK_EQ(near[0], 0xeb);
    CHECK_EQ(near[1], 127);
    std::vector<u8> far = jump_over(128, true);
    CHECK_EQ(far.size(), 5U + 128U + 1U);
    CHECK_EQ(far[0], 0xe9);
    CHECK_EQ(far[1], 128);
    // Backward: the 2-byte jcc itself counts, so 126 nops reach -128.
    std::vector<u8> back = jump_over(126, false);
    CHECK_EQ(back.size(), 126U + 2U + 1U);
    CHECK_EQ(back[126], 0x75);
    CHECK_EQ(back[127], 0x80);
    std::vector<u8> back_far = jump_over(127, false);
    CHECK_EQ(back_far.size(), 127U + 6U + 1U);
    CHECK_EQ(back_far[127], 0x0f);
    CHECK_EQ(back_far[128], 0x85);
    CHECK_EQ(back_far[129], 0x7b); // -133
    CHECK_EQ(back_far[130], 0xff);
}

namespace {

operand x(u8 n) {
    return operand::use_reg(xmm(n), 16);
}
operand xdef(u8 n) {
    return operand::def_reg(xmm(n), 16);
}
operand xmem(mir::reg base, i32 disp) {
    return mem(base, disp, 16);
}

} // namespace

// Packed SSE2 instructions; the expected bytes come from llvm-mc.
ALPINE_TEST(x86_encoder, packed_sse2) {
    CHECK_EQ(bytes_of(make(op::movups, {xdef(1), x(2)})), expect({0x0f, 0x10, 0xca}));
    CHECK_EQ(bytes_of(make(op::movups, {xdef(9), xmem(rbp, -32)})),
             expect({0x44, 0x0f, 0x10, 0x4d, 0xe0}));
    CHECK_EQ(bytes_of(make(op::movups, {xmem(rax, 16), x(12)})),
             expect({0x44, 0x0f, 0x11, 0x60, 0x10}));
    CHECK_EQ(bytes_of(make(op::paddd, {xdef(0), x(1)})), expect({0x66, 0x0f, 0xfe, 0xc1}));
    CHECK_EQ(bytes_of(make(op::paddq, {xdef(8), x(15)})), expect({0x66, 0x45, 0x0f, 0xd4, 0xc7}));
    CHECK_EQ(bytes_of(make(op::psubb, {xdef(3), xmem(rdi, 0)})), expect({0x66, 0x0f, 0xf8, 0x1f}));
    CHECK_EQ(bytes_of(make(op::pmullw, {xdef(2), x(3)})), expect({0x66, 0x0f, 0xd5, 0xd3}));
    CHECK_EQ(bytes_of(make(op::pmuludq, {xdef(2), x(3)})), expect({0x66, 0x0f, 0xf4, 0xd3}));
    CHECK_EQ(bytes_of(make(op::pandn, {xdef(10), x(1)})), expect({0x66, 0x44, 0x0f, 0xdf, 0xd1}));
    CHECK_EQ(bytes_of(make(op::pxor, {xdef(0), x(0)})), expect({0x66, 0x0f, 0xef, 0xc0}));
    CHECK_EQ(bytes_of(make(op::pcmpgtd, {xdef(4), x(5)})), expect({0x66, 0x0f, 0x66, 0xe5}));
    CHECK_EQ(bytes_of(make(op::punpcklqdq, {xdef(1), x(1)})), expect({0x66, 0x0f, 0x6c, 0xc9}));
    CHECK_EQ(bytes_of(make(op::addps, {xdef(1), x(2)})), expect({0x0f, 0x58, 0xca}));
    CHECK_EQ(bytes_of(make(op::divpd, {xdef(1), x(9)})), expect({0x66, 0x41, 0x0f, 0x5e, 0xc9}));
    CHECK_EQ(bytes_of(make(op::cvttps2dq, {xdef(2), x(3)})), expect({0xf3, 0x0f, 0x5b, 0xd3}));
    CHECK_EQ(bytes_of(make(op::pshufd, {xdef(1), x(2), operand::immediate(0x1b, 1)})),
             expect({0x66, 0x0f, 0x70, 0xca, 0x1b}));
    CHECK_EQ(bytes_of(make(op::cmppd, {xdef(11), x(2), operand::immediate(2, 1)})),
             expect({0x66, 0x44, 0x0f, 0xc2, 0xda, 0x02}));
    CHECK_EQ(
        bytes_of(make(op::pslld, {operand::use_def_reg(xmm(5), 16), operand::immediate(31, 1)})),
        expect({0x66, 0x0f, 0x72, 0xf5, 0x1f}));
    CHECK_EQ(
        bytes_of(make(op::psrlq, {operand::use_def_reg(xmm(12), 16), operand::immediate(32, 1)})),
        expect({0x66, 0x41, 0x0f, 0x73, 0xd4, 0x20}));
    CHECK_EQ(
        bytes_of(make(op::psraw, {operand::use_def_reg(xmm(1), 16), operand::immediate(3, 1)})),
        expect({0x66, 0x0f, 0x71, 0xe1, 0x03}));
    CHECK_EQ(bytes_of(make(op::pextrw, {def32(rax), x(3), operand::immediate(5, 1)})),
             expect({0x66, 0x0f, 0xc5, 0xc3, 0x05}));
    CHECK_EQ(bytes_of(make(op::pextrw, {def32(reg_of(gpr::r10)), x(13), operand::immediate(7, 1)})),
             expect({0x66, 0x45, 0x0f, 0xc5, 0xd5, 0x07}));
}

namespace {

operand y(u8 n) {
    return operand::use_reg(xmm(n), 32);
}
operand ydef(u8 n) {
    return operand::def_reg(xmm(n), 32);
}
operand yuse_def(u8 n) {
    return operand::use_def_reg(xmm(n), 32);
}
operand xuse_def(u8 n, u8 size = 16) {
    return operand::use_def_reg(xmm(n), size);
}
operand ymem(mir::reg base, i32 disp) {
    return mem(base, disp, 32);
}
operand imm8(i64 v) {
    return operand::immediate(v, 1);
}

/// The bytes of i in a function that uses ymm registers, where every SSE instruction is
/// VEX-encoded: the function starts with vmovups ymm15, ymm15 (5 bytes), left out here.
std::vector<u8> vex_bytes(const mir::instr& i) {
    mir::function f("f");
    f.add_block("entry");
    f.blocks()[0].instrs.push_back(make(op::movups, {ydef(15), y(15)}));
    f.blocks()[0].instrs.push_back(i);
    auto encoded = encode(f);
    if (!encoded || encoded->code.size() < 5) {
        return {};
    }
    return {encoded->code.begin() + 5, encoded->code.end()};
}

} // namespace

// AVX2: 256-bit operands, and VEX encodings of the SSE instructions in functions that use
// ymm registers; the expected bytes come from llvm-mc.
ALPINE_TEST(x86_encoder, avx2) {
    // A 32-byte operand is VEX.256 even on its own.
    CHECK_EQ(bytes_of(make(op::paddd, {yuse_def(0), y(1)})), expect({0xc5, 0xfd, 0xfe, 0xc1}));
    CHECK_EQ(bytes_of(make(op::paddq, {yuse_def(8), y(15)})),
             expect({0xc4, 0x41, 0x3d, 0xd4, 0xc7}));
    CHECK_EQ(bytes_of(make(op::psubb, {yuse_def(3), ymem(rdi, 0)})),
             expect({0xc5, 0xe5, 0xf8, 0x1f}));
    CHECK_EQ(bytes_of(make(op::pmulld, {yuse_def(2), y(3)})),
             expect({0xc4, 0xe2, 0x6d, 0x40, 0xd3}));
    CHECK_EQ(bytes_of(make(op::addps, {yuse_def(1), ymem(r12, 8)})),
             expect({0xc4, 0xc1, 0x74, 0x58, 0x4c, 0x24, 0x08}));
    CHECK_EQ(bytes_of(make(op::cvtdq2ps, {ydef(4), y(5)})), expect({0xc5, 0xfc, 0x5b, 0xe5}));
    CHECK_EQ(bytes_of(make(op::cvttps2dq, {ydef(1), y(2)})), expect({0xc5, 0xfe, 0x5b, 0xca}));
    CHECK_EQ(bytes_of(make(op::movups, {ydef(0), ymem(rax, 0)})), expect({0xc5, 0xfc, 0x10, 0x00}));
    CHECK_EQ(bytes_of(make(op::movups, {ymem(r9, 0), y(11)})),
             expect({0xc4, 0x41, 0x7c, 0x11, 0x19}));
    CHECK_EQ(bytes_of(make(op::cmppd, {yuse_def(11), y(2), imm8(2)})),
             expect({0xc5, 0x25, 0xc2, 0xda, 0x02}));
    CHECK_EQ(bytes_of(make(op::pslld, {yuse_def(5), imm8(31)})),
             expect({0xc5, 0xd5, 0x72, 0xf5, 0x1f}));
    CHECK_EQ(bytes_of(make(op::psllq, {yuse_def(12), imm8(3)})),
             expect({0xc4, 0xc1, 0x1d, 0x73, 0xf4, 0x03}));
    CHECK_EQ(bytes_of(make(op::pxor, {yuse_def(0), y(0)})), expect({0xc5, 0xfd, 0xef, 0xc0}));
    CHECK_EQ(bytes_of(make(op::vpbroadcastd, {ydef(0), x(1)})),
             expect({0xc4, 0xe2, 0x7d, 0x58, 0xc1}));
    CHECK_EQ(bytes_of(make(op::vpbroadcastq, {ydef(9), x(10)})),
             expect({0xc4, 0x42, 0x7d, 0x59, 0xca}));
    CHECK_EQ(bytes_of(make(op::vpbroadcastb, {ydef(2), x(3)})),
             expect({0xc4, 0xe2, 0x7d, 0x78, 0xd3}));
    CHECK_EQ(bytes_of(make(op::vpbroadcastw, {ydef(2), x(3)})),
             expect({0xc4, 0xe2, 0x7d, 0x79, 0xd3}));
    CHECK_EQ(bytes_of(make(op::vextracti128, {xdef(1), y(9), imm8(1)})),
             expect({0xc4, 0x63, 0x7d, 0x39, 0xc9, 0x01}));
    CHECK_EQ(bytes_of(make(op::vinserti128, {yuse_def(2), x(12), imm8(1)})),
             expect({0xc4, 0xc3, 0x6d, 0x38, 0xd4, 0x01}));
    CHECK_EQ(bytes_of(make(op::vzeroupper, {})), expect({0xc5, 0xf8, 0x77}));

    // 16-byte and scalar operands are VEX.128 in a function that uses ymm registers.
    CHECK_EQ(vex_bytes(make(op::paddd, {xuse_def(0), x(1)})), expect({0xc5, 0xf9, 0xfe, 0xc1}));
    CHECK_EQ(vex_bytes(make(op::pmulld, {xuse_def(9), x(1)})),
             expect({0xc4, 0x62, 0x31, 0x40, 0xc9}));
    CHECK_EQ(vex_bytes(make(op::pshufd, {xdef(1), x(2), imm8(0x1b)})),
             expect({0xc5, 0xf9, 0x70, 0xca, 0x1b}));
    CHECK_EQ(vex_bytes(make(op::psraw, {xuse_def(3), imm8(2)})),
             expect({0xc5, 0xe1, 0x71, 0xe3, 0x02}));
    CHECK_EQ(vex_bytes(make(op::pextrw, {def32(rax), x(9), imm8(3)})),
             expect({0xc4, 0xc1, 0x79, 0xc5, 0xc1, 0x03}));
    CHECK_EQ(vex_bytes(make(op::movq, {operand::def_reg(xmm(0), 8), reg64(rax)})),
             expect({0xc4, 0xe1, 0xf9, 0x6e, 0xc0}));
    CHECK_EQ(vex_bytes(make(op::movq, {operand::def_reg(xmm(1), 4), reg32(rcx)})),
             expect({0xc5, 0xf9, 0x6e, 0xc9}));
    CHECK_EQ(vex_bytes(make(op::movq, {def64(rax), operand::use_reg(xmm(3), 8)})),
             expect({0xc4, 0xe1, 0xf9, 0x7e, 0xd8}));
    // vmovq xmm2, xmm10 in its load form (llvm-mc picks the store form, 66 0F D6).
    CHECK_EQ(vex_bytes(make(op::movq, {operand::def_reg(xmm(2), 8), operand::use_reg(xmm(10), 8)})),
             expect({0xc4, 0xc1, 0x7a, 0x7e, 0xd2}));
    CHECK_EQ(vex_bytes(make(op::addf, {xuse_def(1, 8), operand::use_reg(xmm(2), 8)})),
             expect({0xc5, 0xf3, 0x58, 0xca}));
    CHECK_EQ(vex_bytes(make(op::addf, {xuse_def(8, 4), operand::use_reg(xmm(2), 4)})),
             expect({0xc5, 0x3a, 0x58, 0xc2}));
    CHECK_EQ(
        vex_bytes(make(op::ucomif, {operand::use_reg(xmm(0), 8), operand::use_reg(xmm(9), 8)})),
        expect({0xc4, 0xc1, 0x79, 0x2e, 0xc1}));
    CHECK_EQ(vex_bytes(make(op::cvtsi2f, {xuse_def(0, 8), reg64(rax)})),
             expect({0xc4, 0xe1, 0xfb, 0x2a, 0xc0}));
    CHECK_EQ(vex_bytes(make(op::cvttf2si, {def64(rax), operand::use_reg(xmm(1), 8)})),
             expect({0xc4, 0xe1, 0xfb, 0x2c, 0xc1}));
    CHECK_EQ(vex_bytes(make(op::cvtf2f, {xuse_def(0, 8), operand::use_reg(xmm(1), 4)})),
             expect({0xc5, 0xfa, 0x5a, 0xc1}));
    // Without ymm registers in the function, legacy SSE: pmulld is SSE4.1's 66 0F 38 40.
    CHECK_EQ(bytes_of(make(op::pmulld, {xuse_def(9), x(1)})),
             expect({0x66, 0x44, 0x0f, 0x38, 0x40, 0xc9}));
    CHECK_EQ(bytes_of(make(op::paddd, {xuse_def(0), x(1)})), expect({0x66, 0x0f, 0xfe, 0xc1}));
}
