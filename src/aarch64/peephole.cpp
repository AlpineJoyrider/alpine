// Machine code clean-up after register allocation (O1 and up).
//
// Peephole rules, within a block:
// - A compare with zero, or a test of one bit, right before the b.eq or b.ne that ends the
//   block becomes one cbz, cbnz, tbz or tbnz. Instruction selection never keeps the flags
//   live into another block, so the flags are dead after the branch.
// - A load from the stack slot (or other address) that the instruction before stored to
//   becomes a move from the stored register, or nothing.
//
// Size (Os and Oz): the returns of a function that has a frame share one epilogue.
//
// Block placement, as on x86-64: fall-through becomes explicit, branches to blocks that only
// jump go straight to the final target, blocks that nothing reaches are removed, and blocks
// are laid out in chains from the entry (after each block, its jump target when that is not
// placed yet, preferring the one with fewer predecessors). layout_branches, during frame
// lowering, then deletes the jumps to the next block.

#include "alpine/aarch64/aarch64.hpp"
#include "alpine/aarch64/codegen.hpp"

#include <algorithm>
#include <bit>
#include <optional>
#include <vector>

namespace alpine::aarch64 {

namespace {

using mir::operand;
using mir::operand_kind;
using mir::reg;

bool writes_flags(op o) {
    switch (o) {
    case op::cmp:
    case op::cmn:
    case op::adds:
    case op::subs:
    case op::adcs:
    case op::sbcs:
    case op::ands:
    case op::tst:
    case op::fcmp:
    case op::bl:
    case op::blr:
        return true;
    default:
        return false;
    }
}

bool reads_flags(op o) {
    switch (o) {
    case op::bcc:
    case op::csel:
    case op::cset:
    case op::fcsel:
    case op::adc:
    case op::sbc:
    case op::adcs:
    case op::sbcs:
        return true;
    default:
        return false;
    }
}

bool defines(const mir::instr& i, reg r) {
    for (const operand& o : i.ops) {
        if (o.kind == operand_kind::reg_ref && o.def && o.r == r) {
            return true;
        }
    }
    return std::ranges::find(i.implicit_defs, r) != i.implicit_defs.end();
}

bool is_block_jump(const mir::instr& i) {
    return static_cast<op>(i.op) == op::b && i.ops.size() == 1 &&
           i.ops[0].kind == operand_kind::block;
}

/// cmp r, #0 or tst r, #(one bit), then b.eq or b.ne ending the block (before a final b),
/// becomes cbz, cbnz, tbz or tbnz.
void fuse_zero_tests(std::vector<mir::instr>& code) {
    for (usize k = 0; k < code.size(); ++k) {
        mir::instr& branch = code[k];
        auto c = static_cast<cond>(branch.cond);
        if (static_cast<op>(branch.op) != op::bcc || (c != cond::eq && c != cond::ne)) {
            continue;
        }
        bool ends = k + 1 == code.size() || (k + 2 == code.size() && is_block_jump(code[k + 1]));
        if (!ends) {
            continue;
        }
        // The instruction that set the flags.
        std::optional<usize> setter;
        for (usize j = k; j-- > 0;) {
            auto o = static_cast<op>(code[j].op);
            if (writes_flags(o)) {
                setter = j;
                break;
            }
            if (reads_flags(o)) {
                break;
            }
        }
        if (!setter) {
            continue;
        }
        const mir::instr& test = code[*setter];
        auto o = static_cast<op>(test.op);
        if ((o != op::cmp && o != op::tst) || test.ops.size() != 2 ||
            test.ops[0].kind != operand_kind::reg_ref || test.ops[1].kind != operand_kind::imm ||
            is_fpr(test.ops[0].r)) {
            continue;
        }
        reg r = test.ops[0].r;
        bool changed = false;
        for (usize j = *setter + 1; j < k; ++j) {
            changed = changed || defines(code[j], r);
        }
        if (changed) {
            continue;
        }
        operand target = branch.ops.back();
        operand tested = operand::use_reg(r, test.ops[0].size);
        auto mask = static_cast<u64>(test.ops[1].imm);
        if (test.ops[0].size == 4) {
            mask &= 0xffffffff;
        }
        bool zero = c == cond::eq;
        if (o == op::cmp && mask == 0) {
            branch = make(zero ? op::cbz : op::cbnz, {tested, target});
        } else if (o == op::tst && std::has_single_bit(mask)) {
            operand bit = operand::immediate(std::countr_zero(mask), 1);
            branch = make(zero ? op::tbz : op::tbnz, {tested, bit, target});
        } else {
            continue;
        }
        code.erase(code.begin() + static_cast<std::ptrdiff_t>(*setter));
        --k;
    }
}

bool same_memory(const mir::memory& a, const mir::memory& b) {
    return a.base == b.base && a.index == b.index && a.scale == b.scale && a.disp == b.disp &&
           a.symbol == b.symbol && a.frame == b.frame && !a.got && !b.got;
}

/// str a, [m] then ldr b, [m] of 4 or 8 bytes: b gets a by a move (or nothing, when b is a).
void forward_stores(std::vector<mir::instr>& code) {
    for (usize k = 1; k < code.size(); ++k) {
        const mir::instr& store = code[k - 1];
        mir::instr& load = code[k];
        if (static_cast<op>(store.op) != op::str || static_cast<op>(load.op) != op::ldr ||
            store.ops.size() != 2 || load.ops.size() != 2 ||
            store.ops[1].kind != operand_kind::mem || load.ops[1].kind != operand_kind::mem ||
            !same_memory(store.ops[1].mem, load.ops[1].mem)) {
            continue;
        }
        const operand& from = store.ops[0];
        const operand& to = load.ops[0];
        if (from.size != to.size || (from.size != 4 && from.size != 8) ||
            is_fpr(from.r) != is_fpr(to.r)) {
            continue;
        }
        if (from.r == to.r) {
            code.erase(code.begin() + static_cast<std::ptrdiff_t>(k));
            --k;
            continue;
        }
        load =
            make(op::mov, {operand::def_reg(to.r, to.size), operand::use_reg(from.r, from.size)});
    }
}

/// Os and Oz: every ret but one becomes a branch to a block holding the one ret, so the
/// epilogue that frame lowering puts before each ret is there once.
void share_epilogue(mir::function& f) {
    usize returns = 0;
    for (const mir::block& b : f.blocks()) {
        for (const mir::instr& i : b.instrs) {
            returns += static_cast<op>(i.op) == op::ret ? 1 : 0;
        }
    }
    if (returns < 2 || !needs_frame(f)) {
        return;
    }
    std::vector<reg> uses;
    auto shared = f.add_block(f.name() + ".return");
    for (mir::block& b : f.blocks()) {
        for (mir::instr& i : b.instrs) {
            if (static_cast<op>(i.op) == op::ret) {
                for (reg r : i.implicit_uses) {
                    if (std::ranges::find(uses, r) == uses.end()) {
                        uses.push_back(r);
                    }
                }
                i = make(op::b, {operand::block_ref(shared)});
            }
        }
    }
    mir::instr ret = make(op::ret, {});
    ret.implicit_uses = std::move(uses);
    f.blocks()[shared].instrs.push_back(std::move(ret));
}

bool ends_block(const mir::instr& i) {
    auto o = static_cast<op>(i.op);
    return o == op::b || o == op::ret || o == op::brk;
}

bool is_conditional(op o) {
    return o == op::bcc || o == op::cbz || o == op::cbnz || o == op::tbz || o == op::tbnz;
}

/// The block a branch goes to.
std::optional<u32> jump_target(const mir::instr& i) {
    auto o = static_cast<op>(i.op);
    if ((o == op::b || is_conditional(o)) && !i.ops.empty() &&
        i.ops.back().kind == operand_kind::block) {
        return static_cast<u32>(i.ops.back().imm);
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
            code.push_back(make(op::b, {operand::block_ref(static_cast<u32>(b + 1))}));
        }
    }
    // Branches to blocks that only jump go to the final target.
    auto only_jumps = [&](u32 b) -> std::optional<u32> {
        const auto& code = blocks[b].instrs;
        if (code.size() == 1 && is_block_jump(code[0])) {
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
                i.ops.back().imm = to;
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
        if (code.empty() || !is_block_jump(code.back())) {
            return std::nullopt;
        }
        std::optional<u32> jumped = jump_target(code.back());
        std::optional<u32> branched;
        if (code.size() >= 2 && is_conditional(static_cast<op>(code[code.size() - 2].op))) {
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
        forward_stores(b.instrs);
        fuse_zero_tests(b.instrs);
    }
    if (options.size) {
        share_epilogue(f);
    }
    place_blocks(f);
}

} // namespace alpine::aarch64
