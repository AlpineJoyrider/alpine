#include "../framework/test.hpp"

#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <initializer_list>
#include <string>

using namespace alpine;
using namespace alpine::x86;
using mir::operand;

// The machine scheduler starts loads and long chains early, and keeps every register, flags
// and memory dependence.

namespace {

/// The block after scheduling, as "op dest" for each instruction.
std::string scheduled(std::initializer_list<mir::instr> code) {
    mir::function f("f");
    f.add_block("entry");
    f.blocks()[0].instrs = code;
    schedule_machine_code(f);
    std::string result;
    for (const mir::instr& i : f.blocks()[0].instrs) {
        result += result.empty() ? "" : ", ";
        result += op_name(static_cast<op>(i.op));
        if (!i.ops.empty() && i.ops[0].kind == mir::operand_kind::reg_ref) {
            result += " " + register_name(i.ops[0].r, 8);
        } else if (!i.ops.empty() && i.ops[0].kind == mir::operand_kind::mem) {
            const mir::memory& m = i.ops[0].mem;
            result += m.base == mir::no_reg ? " [frame " + std::to_string(m.frame) + "]"
                                            : " [" + register_name(m.base, 8) + "]";
        }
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
operand at(mir::reg base) {
    mir::memory m;
    m.base = base;
    return operand::mem_ref(m, 8);
}
operand frame(i32 index) {
    mir::memory m;
    m.frame = index;
    return operand::mem_ref(m, 8);
}

} // namespace

ALPINE_TEST(x86_scheduler, loads_and_long_chains_start_first) {
    // The load feeds an add, so it starts first; the multiply's three cycles come next, and
    // the independent add fills a cycle while the load finishes.
    CHECK_EQ(
        scheduled({make(op::add, {use_def64(rcx), use64(rdx)}),
                   make(op::imul, {use_def64(rsi), use64(rdi)}),
                   make(op::mov, {def64(rax), at(rbx)}),
                   make(op::add, {use_def64(rax), operand::immediate(1, 4)}), make(op::ret, {})}),
        "mov rax, imul rsi, add rcx, add rax, ret");
}

ALPINE_TEST(x86_scheduler, registers_keep_their_order) {
    // rax is read, then written: the load into it moves up, but not above the read.
    CHECK_EQ(scheduled({make(op::mov, {def64(rcx), use64(rax)}),
                        make(op::add, {use_def64(rcx), use64(rdx)}),
                        make(op::mov, {def64(rax), at(rbx)}), make(op::ret, {})}),
             "mov rcx, mov rax, add rcx, ret");
}

ALPINE_TEST(x86_scheduler, flags_stay_between_writer_and_reader) {
    // The add sets flags nobody reads, so it may move, but not between the cmp and the setcc
    // that reads its flags; the load moves to the front.
    std::string s = scheduled({make(op::cmp, {use64(rdi), use64(rsi)}),
                               make_cond(op::setcc, cond::l, {operand::def_reg(rcx, 1)}),
                               make(op::add, {use_def64(rdx), operand::immediate(1, 4)}),
                               make(op::mov, {def64(rax), at(rbx)}), make(op::ret, {})});
    CHECK_EQ(s.substr(0, 7), "mov rax");
    CHECK(s.find("cmp rdi, setcc rcx") != std::string::npos);
    // The branch after the region reads the flags of the compare: the add, which needs the
    // load and so would come late, stays before the compare.
    CHECK_EQ(scheduled({make(op::mov, {def64(rax), at(rbx)}),
                        make(op::add, {use_def64(rdx), use64(rax)}),
                        make(op::cmp, {use64(rdi), use64(rsi)}),
                        make_cond(op::jcc, cond::l, {operand::block_ref(0)})}),
             "mov rax, add rdx, cmp rdi, jcc");
}

ALPINE_TEST(x86_scheduler, memory_order_is_kept_where_it_may_matter) {
    // A store through rdi and a load through rsi may overlap: the load stays after the store.
    CHECK_EQ(scheduled({make(op::mov, {at(rdi), use64(rcx)}), make(op::mov, {def64(rax), at(rsi)}),
                        make(op::add, {use_def64(rax), use64(rdx)}), make(op::ret, {})}),
             "mov [rdi], mov rax, add rax, ret");
    // An add to memory writes it too.
    CHECK_EQ(scheduled({make(op::add, {at(rdi), use64(rcx)}), make(op::mov, {def64(rax), at(rsi)}),
                        make(op::add, {use_def64(rax), use64(rdx)}), make(op::ret, {})}),
             "add [rdi], mov rax, add rax, ret");
    // Different stack slots never overlap: the load moves ahead of the store.
    CHECK_EQ(
        scheduled({make(op::mov, {frame(0), use64(rcx)}), make(op::mov, {def64(rax), frame(1)}),
                   make(op::add, {use_def64(rax), use64(rdx)}), make(op::ret, {})}),
        "mov rax, mov [frame 0], add rax, ret");
}

ALPINE_TEST(x86_scheduler, calls_end_regions) {
    // Nothing moves across the call, even the load that could start early.
    CHECK_EQ(scheduled({make(op::add, {use_def64(rcx), use64(rdx)}),
                        make(op::call, {operand::symbol_ref(0)}),
                        make(op::mov, {def64(rax), at(rbx)}), make(op::ret, {})}),
             "add rcx, call, mov rax, ret");
}
