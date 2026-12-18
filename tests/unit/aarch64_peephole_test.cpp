#include "../framework/test.hpp"

#include "alpine/aarch64/aarch64.hpp"
#include "alpine/aarch64/codegen.hpp"

#include <string>
#include <vector>

using namespace alpine;
using namespace alpine::aarch64;
using mir::operand;

// The AArch64 machine-code clean-up, frame lowering of leaves and saved pairs, and the
// outliner.

namespace {

operand use64(mir::reg r) {
    return operand::use_reg(r, 8);
}
operand def64(mir::reg r) {
    return operand::def_reg(r, 8);
}
operand imm(i64 v) {
    return operand::immediate(v, 8);
}

mir::memory slot(i32 frame) {
    mir::memory m;
    m.frame = frame;
    return m;
}

/// The op names of every block, blocks separated by " | ".
std::string listing(const mir::function& f) {
    std::string result;
    for (const mir::block& b : f.blocks()) {
        result += &b == &f.blocks().front() ? "" : " | ";
        std::string line;
        for (const mir::instr& i : b.instrs) {
            line += line.empty() ? "" : " ";
            if (static_cast<op>(i.op) == op::bcc) {
                line += "b." + std::string(cond_name(static_cast<cond>(i.cond)));
            } else {
                line += op_name(static_cast<op>(i.op));
            }
        }
        result += line;
    }
    return result;
}

/// entry: <code>; b.<c> then; b other. then: ret. other: ret.
mir::function branching(std::vector<mir::instr> code, cond c) {
    mir::function f("f");
    f.add_block("entry");
    f.add_block("then");
    f.add_block("other");
    code.push_back(make_cond(op::bcc, c, {operand::block_ref(1)}));
    code.push_back(make(op::b, {operand::block_ref(2)}));
    f.blocks()[0].instrs = std::move(code);
    f.blocks()[1].instrs = {make(op::mov, {def64(x(0)), imm(1)}), make(op::ret, {})};
    f.blocks()[2].instrs = {make(op::mov, {def64(x(0)), imm(2)}), make(op::ret, {})};
    return f;
}

} // namespace

ALPINE_TEST(aarch64_peephole, compares_with_zero_become_cbz) {
    mir::function f = branching({make(op::cmp, {use64(x(3)), imm(0)})}, cond::eq);
    optimize_machine_code(f);
    CHECK_EQ(listing(f), "cbz b | mov ret | mov ret");
    CHECK_EQ(f.blocks()[0].instrs[0].ops[0].r, x(3));

    mir::function g = branching({make(op::cmp, {use64(x(3)), imm(0)})}, cond::ne);
    optimize_machine_code(g);
    CHECK_EQ(listing(g), "cbnz b | mov ret | mov ret");
}

ALPINE_TEST(aarch64_peephole, bit_tests_become_tbz) {
    mir::function f = branching({make(op::tst, {use64(x(2)), imm(8)})}, cond::ne);
    optimize_machine_code(f);
    CHECK_EQ(listing(f), "tbnz b | mov ret | mov ret");
    CHECK_EQ(f.blocks()[0].instrs[0].ops[1].imm, 3);
}

ALPINE_TEST(aarch64_peephole, other_compares_stay) {
    // Not zero, not one bit, another condition, or the register changes in between.
    mir::function a = branching({make(op::cmp, {use64(x(3)), imm(1)})}, cond::eq);
    mir::function b = branching({make(op::tst, {use64(x(3)), imm(6)})}, cond::eq);
    mir::function c = branching({make(op::cmp, {use64(x(3)), imm(0)})}, cond::lt);
    mir::function d = branching(
        {make(op::cmp, {use64(x(3)), imm(0)}), make(op::mov, {def64(x(3)), imm(7)})}, cond::eq);
    for (mir::function* f : {&a, &b, &c, &d}) {
        optimize_machine_code(*f);
    }
    CHECK_EQ(listing(a), "cmp b.eq b | mov ret | mov ret");
    CHECK_EQ(listing(b), "tst b.eq b | mov ret | mov ret");
    CHECK_EQ(listing(c), "cmp b.lt b | mov ret | mov ret");
    CHECK_EQ(listing(d), "cmp mov b.eq b | mov ret | mov ret");
}

ALPINE_TEST(aarch64_peephole, loads_after_stores_become_moves) {
    mir::function f("f");
    f.add_frame_object(8, 8);
    f.add_block("entry");
    f.blocks()[0].instrs = {
        make(op::str, {use64(x(1)), operand::mem_ref(slot(0), 8)}),
        make(op::ldr, {def64(x(2)), operand::mem_ref(slot(0), 8)}),
        make(op::str, {use64(x(4)), operand::mem_ref(slot(0), 8)}),
        make(op::ldr, {def64(x(4)), operand::mem_ref(slot(0), 8)}),
        make(op::ret, {}),
    };
    optimize_machine_code(f);
    CHECK_EQ(listing(f), "str mov str ret");
}

ALPINE_TEST(aarch64_peephole, unreachable_blocks_go) {
    mir::function f("f");
    f.add_block("entry");
    f.add_block("dead");
    f.add_block("live");
    f.blocks()[0].instrs = {make(op::b, {operand::block_ref(2)})};
    f.blocks()[1].instrs = {make(op::brk, {imm(1000)})};
    f.blocks()[2].instrs = {make(op::ret, {})};
    optimize_machine_code(f);
    CHECK_EQ(f.blocks().size(), 2U);
    lower_frame(f, compile_options{true, false});
    CHECK_EQ(listing(f), " | ret"); // the jump to the next block goes; a leaf needs no frame
}

ALPINE_TEST(aarch64_peephole, returns_share_an_epilogue_for_size) {
    mir::function f = branching({make(op::cmp, {use64(x(3)), imm(1)})}, cond::eq);
    f.set_saved_registers({x(19)});
    compile_options size{true, true};
    optimize_machine_code(f, size);
    lower_frame(f, size);
    usize returns = 0;
    for (const mir::block& b : f.blocks()) {
        for (const mir::instr& i : b.instrs) {
            returns += static_cast<op>(i.op) == op::ret ? 1 : 0;
        }
    }
    CHECK_EQ(returns, 1U);
}

ALPINE_TEST(aarch64_frame, saved_registers_go_in_pairs) {
    mir::function f("f");
    f.add_block("entry");
    f.blocks()[0].instrs = {make(op::bl, {operand::symbol_ref(0)}), make(op::ret, {})};
    f.set_saved_registers({x(19), x(20), x(21), v(8)});
    lower_frame(f, compile_options{true, false});
    // stp x29, x30; mov x29, sp; sub sp; stp x20, x19; str x21; str d8; bl;
    // ldp x20, x19; ldr x21; ldr d8; mov sp, x29; ldp x29, x30; ret
    CHECK_EQ(listing(f), "stp_pre mov sub stp str str bl ldp ldr ldr mov ldp_post ret");
}

ALPINE_TEST(aarch64_outliner, shares_runs_and_tails) {
    mir::module m;
    auto shared = [] {
        return std::vector<mir::instr>{
            make(op::mul, {def64(x(0)), use64(x(0)), use64(x(1))}),
            make(op::eor, {def64(x(0)), use64(x(0)), use64(x(2))}),
            make(op::add, {def64(x(0)), use64(x(0)), imm(1000)}),
            make(op::sub, {def64(x(0)), use64(x(0)), use64(x(3))}),
            make(op::eor, {def64(x(0)), use64(x(0)), use64(x(4))}),
        };
    };
    for (int n = 0; n < 3; ++n) {
        std::string name = "f" + std::to_string(n);
        m.symbol(name);
        auto f = std::make_unique<mir::function>(name);
        f->add_block("entry");
        f->blocks()[0].instrs = {make(op::bl, {operand::symbol_ref(m.symbol("g"))}),
                                 make(op::mov, {def64(x(0)), imm(n + 1)})};
        for (const mir::instr& i : shared()) {
            f->blocks()[0].instrs.push_back(i);
        }
        f->blocks()[0].instrs.push_back(make(op::add, {def64(x(0)), use64(x(0)), imm(n + 1)}));
        f->blocks()[0].instrs.push_back(make(op::mul, {def64(x(5)), use64(x(0)), use64(x(0))}));
        f->blocks()[0].instrs.push_back(make(op::add, {def64(x(0)), use64(x(0)), use64(x(5))}));
        f->blocks()[0].instrs.push_back(make(op::sub, {def64(x(0)), use64(x(0)), use64(x(6))}));
        f->blocks()[0].instrs.push_back(make(op::ret, {}));
        f->set_saved_registers({x(19)});
        lower_frame(*f, compile_options{true, true});
        m.functions.push_back(std::move(f));
    }
    CHECK_EQ(outline_machine_code(m), 2U);
    CHECK_EQ(m.functions.size(), 5U);
    for (int n = 0; n < 3; ++n) {
        const auto& code = m.functions[static_cast<usize>(n)]->blocks()[0].instrs;
        // stp; mov; sub; str; bl g; mov x0, k; bl shared; add x0, k; b tail.
        CHECK_EQ(listing(*m.functions[static_cast<usize>(n)]),
                 "stp_pre mov sub str bl mov bl add b");
        CHECK(code.back().ops[0].kind == mir::operand_kind::symbol);
    }
    for (usize n = 3; n < 5; ++n) {
        const mir::function& f = *m.functions[n];
        CHECK(!f.is_global());
        CHECK(static_cast<op>(f.blocks()[0].instrs.back().op) == op::ret);
    }
}

ALPINE_TEST(aarch64_outliner, leaves_do_not_call) {
    // Without a frame, x30 holds the return address: only a tail may move.
    mir::module m;
    for (int n = 0; n < 3; ++n) {
        std::string name = "f" + std::to_string(n);
        m.symbol(name);
        auto f = std::make_unique<mir::function>(name);
        f->add_block("entry");
        f->blocks()[0].instrs = {
            make(op::mov, {def64(x(0)), imm(n + 1)}),
            make(op::mul, {def64(x(0)), use64(x(0)), use64(x(1))}),
            make(op::eor, {def64(x(0)), use64(x(0)), use64(x(2))}),
            make(op::add, {def64(x(0)), use64(x(0)), imm(1000)}),
            make(op::sub, {def64(x(0)), use64(x(0)), use64(x(3))}),
            make(op::add, {def64(x(0)), use64(x(0)), imm(n + 1)}),
            make(op::ret, {}),
        };
        lower_frame(*f, compile_options{true, true});
        m.functions.push_back(std::move(f));
    }
    outline_machine_code(m);
    for (const auto& f : m.functions) {
        for (const mir::instr& i : f->blocks()[0].instrs) {
            CHECK(static_cast<op>(i.op) != op::bl);
        }
    }
}
