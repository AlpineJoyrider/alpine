#include "../framework/test.hpp"

#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <initializer_list>
#include <string>
#include <vector>

using namespace alpine;
using namespace alpine::x86;
using mir::operand;

// The machine-code peephole rewrites only where the flags it would change are dead.

namespace {

std::string ops_after(std::initializer_list<mir::instr> code) {
    mir::function f("f");
    u32 b = f.add_block("entry");
    for (const mir::instr& i : code) {
        f.blocks()[b].instrs.push_back(i);
    }
    optimize_machine_code(f);
    std::string result;
    for (const mir::instr& i : f.blocks()[0].instrs) {
        result += result.empty() ? "" : " ";
        result += op_name(static_cast<op>(i.op));
    }
    return result;
}

operand use64(mir::reg r) {
    return operand::use_reg(r, 8);
}
operand def64(mir::reg r) {
    return operand::def_reg(r, 8);
}
operand use_def64(mir::reg r) {
    return operand::use_def_reg(r, 8);
}

} // namespace

ALPINE_TEST(x86_peephole, add_becomes_lea_when_flags_are_dead) {
    CHECK_EQ(
        ops_after({make(op::mov, {def64(rax), use64(rcx)}),
                   make(op::add, {use_def64(rax), operand::immediate(5, 4)}), make(op::ret, {})}),
        "lea ret");
    CHECK_EQ(ops_after({make(op::mov, {def64(rax), use64(rcx)}),
                        make(op::add, {use_def64(rax), use64(rdx)}), make(op::ret, {})}),
             "lea ret");
}

ALPINE_TEST(x86_peephole, add_stays_when_its_flags_are_read) {
    CHECK_EQ(ops_after({make(op::mov, {def64(rax), use64(rcx)}),
                        make(op::add, {use_def64(rax), operand::immediate(5, 4)}),
                        make(op::adc, {use_def64(rdx), use64(rsi)}), make(op::ret, {})}),
             "mov add adc ret");
}

ALPINE_TEST(x86_peephole, zero_becomes_xor_only_when_flags_are_dead) {
    CHECK_EQ(ops_after({make(op::mov, {def64(rax), operand::immediate(0, 4)}), make(op::ret, {})}),
             "xor ret");
    CHECK_EQ(ops_after({make(op::cmp, {use64(rdi), use64(rsi)}),
                        make(op::mov, {def64(rax), operand::immediate(0, 4)}),
                        make_cond(op::cmovcc, cond::l, {use_def64(rax), use64(rdi)}),
                        make(op::ret, {})}),
             "cmp mov cmovcc ret");
}

// Block 1 falls through into block 2, but block placement puts 0, 3, 2 first: the fall-through
// has to become an explicit jump, or block 1 would run off into whatever follows it.
ALPINE_TEST(x86_peephole, placement_keeps_fall_through) {
    mir::function f("f");
    for (const char* name : {"entry", "one", "exit", "two"}) {
        f.add_block(name);
    }
    auto& b = f.blocks();
    b[0].instrs = {make(op::cmp, {use64(rdi), use64(rsi)}),
                   make_cond(op::jcc, cond::l, {operand::block_ref(1)}),
                   make(op::jmp, {operand::block_ref(3)})};
    b[1].instrs = {make(op::mov, {def64(rax), operand::immediate(1, 4)})};
    b[2].instrs = {make(op::ret, {})};
    b[3].instrs = {make(op::mov, {def64(rax), operand::immediate(2, 4)}),
                   make(op::cmp, {use64(rdi), use64(rdx)}),
                   make_cond(op::jcc, cond::e, {operand::block_ref(1)}),
                   make(op::jmp, {operand::block_ref(2)})};
    optimize_machine_code(f);
    std::string order;
    for (const mir::block& block : f.blocks()) {
        order += order.empty() ? "" : " ";
        order += block.name;
    }
    CHECK_EQ(order, "entry two exit one");
    const mir::block& one = f.blocks().back();
    CHECK_EQ(one.instrs.size(), 2U);
    CHECK(static_cast<op>(one.instrs.back().op) == op::jmp);
    CHECK_EQ(one.instrs.back().ops[0].imm, 2);
}
