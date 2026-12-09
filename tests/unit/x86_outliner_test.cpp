#include "../framework/test.hpp"

#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <string>
#include <vector>

using namespace alpine;
using namespace alpine::x86;
using mir::operand;

namespace {

operand use64(mir::reg r) {
    return operand::use_reg(r, 8);
}
operand def64(mir::reg r) {
    return operand::def_reg(r, 8);
}
operand use_def64(mir::reg r) {
    return operand::use_def_reg(r, 8);
}

/// Shared arithmetic in the middle of each function.
std::vector<mir::instr> shared_run() {
    return {make(op::imul, {def64(rax), use64(rax), operand::immediate(31, 4)}),
            make(op::xor_, {use_def64(rax), use64(rsi)}),
            make(op::add, {use_def64(rax), operand::immediate(1000, 4)}),
            make(op::sub, {use_def64(rax), use64(rdx)}),
            make(op::xor_, {use_def64(rax), operand::immediate(12345, 4)})};
}

/// push rbp; mov rbp, rsp; mov rax, k; <shared>; add rax, k; <epilogue with pops>.
std::unique_ptr<mir::function> function_with(i64 k, const std::string& name) {
    auto f = std::make_unique<mir::function>(name);
    f->add_block("entry");
    auto& code = f->blocks()[0].instrs;
    code = {make(op::push, {use64(rbp)}), make(op::mov, {def64(rbp), use64(rsp)}),
            make(op::push, {use64(rbx)}), make(op::mov, {def64(rax), operand::immediate(k, 4)})};
    for (const mir::instr& i : shared_run()) {
        code.push_back(i);
    }
    code.push_back(make(op::add, {use_def64(rax), operand::immediate(k, 4)}));
    code.push_back(make(op::mov, {def64(rcx), use64(rax)}));
    code.push_back(make(op::imul, {def64(rcx), use64(rcx), operand::immediate(77, 4)}));
    code.push_back(make(op::add, {use_def64(rax), use64(rcx)}));
    code.push_back(make(op::pop, {def64(rbx)}));
    code.push_back(make(op::pop, {def64(rbp)}));
    code.push_back(make(op::ret, {}));
    return f;
}

} // namespace

ALPINE_TEST(x86_outliner, shares_runs_and_tails) {
    mir::module m;
    for (int n = 0; n < 3; ++n) {
        std::string name = "f" + std::to_string(n);
        m.symbol(name);
        m.functions.push_back(function_with(n + 1, name));
    }
    CHECK_EQ(outline_machine_code(m), 2U);
    CHECK_EQ(m.functions.size(), 5U);
    for (int n = 0; n < 3; ++n) {
        const auto& code = m.functions[static_cast<usize>(n)]->blocks()[0].instrs;
        // push rbp; mov rbp, rsp; push rbx; mov rax, k; call; add rax, k; jmp.
        CHECK_EQ(code.size(), 7U);
        CHECK(static_cast<op>(code[4].op) == op::call);
        CHECK(static_cast<op>(code.back().op) == op::jmp);
        CHECK(code.back().ops[0].kind == mir::operand_kind::symbol);
    }
    // The called function ends with its own ret; the tail one ends with the original ret.
    for (usize n = 3; n < 5; ++n) {
        const mir::function& f = *m.functions[n];
        CHECK(!f.is_global());
        CHECK(static_cast<op>(f.blocks()[0].instrs.back().op) == op::ret);
    }
}

// The prologue pushes and moves rsp, so it can only leave as part of a tail.
ALPINE_TEST(x86_outliner, keeps_stack_changes_in_place) {
    mir::module m;
    for (int n = 0; n < 4; ++n) {
        std::string name = "g" + std::to_string(n);
        m.symbol(name);
        auto f = std::make_unique<mir::function>(name);
        f->add_block("entry");
        f->blocks()[0].instrs = {make(op::push, {use64(rbp)}),
                                 make(op::mov, {def64(rbp), use64(rsp)}),
                                 make(op::push, {use64(rbx)}),
                                 make(op::push, {use64(reg_of(gpr::r12))}),
                                 make(op::sub, {use_def64(rsp), operand::immediate(64, 4)}),
                                 make(op::mov, {def64(rax), operand::immediate(n, 4)}),
                                 make(op::ret, {})};
        m.functions.push_back(std::move(f));
    }
    CHECK_EQ(outline_machine_code(m), 0U);
}

// Pushes and pops move rsp, so a run of them stays put unless it ends in ret.
ALPINE_TEST(x86_outliner, keeps_pushes_and_pops_in_place) {
    mir::module m;
    const mir::reg saved[] = {rbx, reg_of(gpr::r12), reg_of(gpr::r13), reg_of(gpr::r14),
                              reg_of(gpr::r15)};
    for (int n = 0; n < 4; ++n) {
        std::string name = "p" + std::to_string(n);
        m.symbol(name);
        auto f = std::make_unique<mir::function>(name);
        f->add_block("entry");
        auto& code = f->blocks()[0].instrs;
        code.push_back(make(op::mov, {def64(rax), operand::immediate(n, 4)}));
        for (mir::reg r : saved) {
            code.push_back(make(op::push, {use64(r)}));
        }
        for (usize k = 5; k-- > 0;) {
            code.push_back(make(op::pop, {def64(saved[k])}));
        }
        code.push_back(make(op::mov, {def64(rcx), operand::immediate(n, 4)}));
        code.push_back(make(op::ret, {}));
        m.functions.push_back(std::move(f));
    }
    CHECK_EQ(outline_machine_code(m), 0U);
}

// Two copies of a 6-byte run would cost two 5-byte calls plus a 7-byte function: no gain.
ALPINE_TEST(x86_outliner, skips_unprofitable_runs) {
    mir::module m;
    for (int n = 0; n < 2; ++n) {
        std::string name = "q" + std::to_string(n);
        m.symbol(name);
        auto f = std::make_unique<mir::function>(name);
        f->add_block("entry");
        f->blocks()[0].instrs = {make(op::mov, {def64(rax), operand::immediate(n, 4)}),
                                 make(op::add, {use_def64(rax), use64(rsi)}),
                                 make(op::xor_, {use_def64(rax), use64(rdx)}),
                                 make(op::mov, {def64(rcx), operand::immediate(n, 4)}),
                                 make(op::ret, {})};
        m.functions.push_back(std::move(f));
    }
    CHECK_EQ(outline_machine_code(m), 0U);
}

// A call inside a called outlined function would find rsp 8 bytes off its 16-byte alignment, so
// calls stay put unless the run ends in ret.
ALPINE_TEST(x86_outliner, keeps_calls_in_place) {
    mir::module m;
    u32 callee = m.symbol("callee");
    for (int n = 0; n < 4; ++n) {
        std::string name = "c" + std::to_string(n);
        m.symbol(name);
        auto f = std::make_unique<mir::function>(name);
        f->add_block("entry");
        auto& code = f->blocks()[0].instrs;
        code.push_back(make(op::mov, {def64(rax), operand::immediate(n, 4)}));
        for (int k = 0; k < 3; ++k) {
            code.push_back(make(op::mov, {def64(rdi), use64(rax)}));
            code.push_back(make(op::call, {operand::symbol_ref(callee)}));
        }
        code.push_back(make(op::mov, {def64(rcx), operand::immediate(n, 4)}));
        code.push_back(make(op::ret, {}));
        m.functions.push_back(std::move(f));
    }
    CHECK_EQ(outline_machine_code(m), 0U);
}
