// Machine code clean-up after register allocation (O1 and up).
//
// Peephole rules, within a block:
// - `mov r, a` then `add r, k` (or `sub r, k`, or `add r, b`) becomes `lea r, [a + k]`
//   (`[a + b]`) when nothing reads the flags that the add would have set.
// - `mov r, 0` becomes `xor r32, r32` (shorter) when nothing reads the flags before they are
//   set again.
//
// Block placement:
// - Fall-through becomes explicit, jumps to blocks that only jump go straight to the final
//   target, and blocks that nothing reaches are removed.
// - Blocks are then laid out in chains from the entry: after each block comes its jump target
//   when that is not placed yet, preferring the one with fewer predecessors (an edge block,
//   which then needs no jump of its own), and on a tie the one that came next. Other blocks
//   keep their order.
// layout_branches, during frame lowering, then deletes the jumps to the next block.

#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <algorithm>
#include <optional>
#include <vector>

namespace alpine::x86 {

namespace {

using mir::operand;
using mir::operand_kind;
using mir::reg;

bool reads_flags(op o) {
    return o == op::adc || o == op::sbb || o == op::jcc || o == op::setcc || o == op::cmovcc;
}

/// Instructions that neither read nor write the flags, as far as this pass is concerned.
/// Shifts count here: a shift by zero leaves the flags as they were, so they cannot be
/// relied on to set them.
bool flags_neutral(op o) {
    switch (o) {
    case op::mov:
    case op::movzx:
    case op::movsx:
    case op::lea:
    case op::movq:
    case op::push:
    case op::pop:
    case op::nop:
    case op::not_:
    case op::cqo:
    case op::addf:
    case op::subf:
    case op::mulf:
    case op::divf:
    case op::cvtsi2f:
    case op::cvttf2si:
    case op::cvtf2f:
    case op::shl:
    case op::shr:
    case op::sar:
    case op::shld:
    case op::shrd:
        return true;
    default:
        return false;
    }
}

/// Whether the flags are dead after instruction k of the block: the next instruction that
/// touches them sets them without reading them (or is a call, jump or return; instruction
/// selection never keeps flags live across blocks or calls), or the block ends.
bool flags_dead_after(const std::vector<mir::instr>& code, usize k) {
    for (usize n = k + 1; n < code.size(); ++n) {
        auto o = static_cast<op>(code[n].op);
        if (reads_flags(o)) {
            return false;
        }
        if (!flags_neutral(o)) {
            return true;
        }
    }
    return true;
}

bool is_reg(const operand& o, u8 size) {
    return o.kind == operand_kind::reg_ref && o.size == size && !is_xmm(o.r);
}

void peephole(mir::block& b, const compile_options& options) {
    auto& code = b.instrs;
    for (usize k = 0; k < code.size(); ++k) {
        mir::instr& i = code[k];
        auto o = static_cast<op>(i.op);
        // mov r, a; add r, k  ->  lea r, [a + k]
        if (o == op::mov && k + 1 < code.size() && i.ops.size() == 2 && is_reg(i.ops[0], 8) &&
            is_reg(i.ops[1], 8) && i.ops[0].r != i.ops[1].r && i.implicit_defs.empty()) {
            mir::instr& next = code[k + 1];
            auto n = static_cast<op>(next.op);
            if ((n == op::add || n == op::sub) && next.ops.size() == 2 && is_reg(next.ops[0], 8) &&
                next.ops[0].r == i.ops[0].r && flags_dead_after(code, k + 1)) {
                const operand& rhs = next.ops[1];
                mir::memory m;
                m.base = i.ops[1].r;
                bool ok = false;
                if (rhs.kind == operand_kind::imm && rhs.imm >= INT32_MIN + 1 &&
                    rhs.imm <= INT32_MAX) {
                    m.disp = static_cast<i32>(n == op::add ? rhs.imm : -rhs.imm);
                    ok = true;
                } else if (n == op::add && is_reg(rhs, 8) && rhs.r != rsp && rhs.r != i.ops[0].r) {
                    m.index = rhs.r;
                    ok = true;
                }
                if (ok) {
                    reg r = i.ops[0].r;
                    i = make(op::lea, {operand::def_reg(r, 8), operand::mem_ref(m, 8)});
                    code.erase(code.begin() + static_cast<std::ptrdiff_t>(k + 1));
                    continue;
                }
            }
        }
        // mov r, 0  ->  xor r32, r32
        if (o == op::mov && i.ops.size() == 2 && i.ops[0].kind == operand_kind::reg_ref &&
            !is_xmm(i.ops[0].r) && (i.ops[0].size == 8 || i.ops[0].size == 4) &&
            i.ops[1].kind == operand_kind::imm && i.ops[1].imm == 0 && flags_dead_after(code, k)) {
            reg r = i.ops[0].r;
            i = make(op::xor_, {operand::def_reg(r, 4), operand::use_reg(r, 4)});
            continue;
        }
        // At Oz: mov r, k  ->  push k; pop r, for k in a signed byte: 3 bytes (4 for r8 to
        // r15) instead of 5 to 7. Nothing lives below rsp, and the pair leaves it unchanged.
        // A 32-bit mov zero-extends, so only non-negative constants qualify for it.
        if (options.min_size && o == op::mov && i.ops.size() == 2 &&
            i.ops[0].kind == operand_kind::reg_ref && mir::is_physical(i.ops[0].r) &&
            !is_xmm(i.ops[0].r) && i.ops[0].r != rsp && i.ops[1].kind == operand_kind::imm &&
            i.ops[1].imm >= (i.ops[0].size == 8 ? -128 : 0) && i.ops[1].imm <= 127 &&
            (i.ops[0].size == 8 || i.ops[0].size == 4) && i.implicit_defs.empty()) {
            reg r = i.ops[0].r;
            i64 k_value = i.ops[1].imm;
            i = make(op::push, {operand::immediate(k_value, 1)});
            code.insert(code.begin() + static_cast<std::ptrdiff_t>(k + 1),
                        make(op::pop, {operand::def_reg(r, 8)}));
            ++k;
        }
    }
}

bool ends_block(const mir::instr& i) {
    auto o = static_cast<op>(i.op);
    return o == op::jmp || o == op::ret || o == op::ud2;
}

/// The target of a block operand of a jump.
std::optional<u32> jump_target(const mir::instr& i) {
    auto o = static_cast<op>(i.op);
    if ((o == op::jmp || o == op::jcc) && i.ops.size() == 1 &&
        i.ops[0].kind == operand_kind::block) {
        return static_cast<u32>(i.ops[0].imm);
    }
    return std::nullopt;
}

void place_blocks(mir::function& f) {
    auto& blocks = f.blocks();
    usize nb = blocks.size();
    if (nb < 2) {
        return;
    }
    // Explicit fall-through.
    for (usize b = 0; b < nb; ++b) {
        auto& code = blocks[b].instrs;
        if ((code.empty() || !ends_block(code.back())) && b + 1 < nb) {
            code.push_back(make(op::jmp, {operand::block_ref(static_cast<u32>(b + 1))}));
        }
    }
    // Jumps to blocks that only jump go to the final target.
    auto only_jumps = [&](u32 b) -> std::optional<u32> {
        const auto& code = blocks[b].instrs;
        if (code.size() == 1 && static_cast<op>(code[0].op) == op::jmp) {
            return jump_target(code[0]);
        }
        return std::nullopt;
    };
    for (mir::block& block : blocks) {
        for (mir::instr& i : block.instrs) {
            if (auto t = jump_target(i)) {
                u32 to = *t;
                for (usize hops = 0; hops < nb; ++hops) {
                    auto next = only_jumps(to);
                    if (!next || *next == to) {
                        break;
                    }
                    to = *next;
                }
                i.ops[0].imm = to;
            }
        }
    }
    // Reachability and predecessor counts.
    std::vector<std::vector<u32>> succ(nb);
    for (usize b = 0; b < nb; ++b) {
        for (const mir::instr& i : blocks[b].instrs) {
            if (auto t = jump_target(i)) {
                succ[b].push_back(*t);
            }
        }
    }
    std::vector<bool> reached(nb, false);
    std::vector<u32> stack{0};
    reached[0] = true;
    while (!stack.empty()) {
        u32 b = stack.back();
        stack.pop_back();
        for (u32 s : succ[b]) {
            if (!reached[s]) {
                reached[s] = true;
                stack.push_back(s);
            }
        }
    }
    std::vector<u32> preds(nb, 0);
    for (usize b = 0; b < nb; ++b) {
        if (reached[b]) {
            for (u32 s : succ[b]) {
                ++preds[s];
            }
        }
    }
    // Chains.
    std::vector<u32> order;
    std::vector<bool> placed(nb, false);
    auto follow = [&](u32 b) -> std::optional<u32> {
        const auto& code = blocks[b].instrs;
        if (code.empty() || static_cast<op>(code.back().op) != op::jmp) {
            return std::nullopt;
        }
        std::optional<u32> jumped = jump_target(code.back());
        std::optional<u32> branched;
        if (code.size() >= 2 && static_cast<op>(code[code.size() - 2].op) == op::jcc) {
            branched = jump_target(code[code.size() - 2]);
        }
        // Fewer predecessors first; on a tie, the block that came next in the original order.
        auto rank = [&](u32 c) { return std::pair{preds[c], c == b + 1 ? 0 : 1}; };
        std::optional<u32> best;
        for (std::optional<u32> c : {jumped, branched}) {
            if (c && !placed[*c] && (!best || rank(*c) < rank(*best))) {
                best = c;
            }
        }
        return best;
    };
    for (usize start = 0; start < nb; ++start) {
        if (placed[start] || !reached[start]) {
            continue;
        }
        for (std::optional<u32> b = static_cast<u32>(start); b; b = follow(*b)) {
            placed[*b] = true;
            order.push_back(*b);
        }
    }
    std::vector<u32> index(nb, 0);
    for (usize n = 0; n < order.size(); ++n) {
        index[order[n]] = static_cast<u32>(n);
    }
    std::vector<mir::block> laid_out;
    laid_out.reserve(order.size());
    for (u32 b : order) {
        laid_out.push_back(std::move(blocks[b]));
    }
    for (mir::block& block : laid_out) {
        for (mir::instr& i : block.instrs) {
            for (operand& o : i.ops) {
                if (o.kind == operand_kind::block) {
                    o.imm = index[static_cast<usize>(o.imm)];
                }
            }
        }
    }
    blocks = std::move(laid_out);
}

} // namespace

void optimize_machine_code(mir::function& f, const compile_options& options) {
    for (mir::block& b : f.blocks()) {
        peephole(b, options);
    }
    place_blocks(f);
}

} // namespace alpine::x86
