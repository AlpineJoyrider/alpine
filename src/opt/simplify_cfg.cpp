#include "edges.hpp"

#include "alpine/lil/dominators.hpp"
#include "alpine/opt/passes.hpp"

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

using detail::edge;
using detail::edges_of;
using detail::replace_terminator;
using detail::same_edge;

class simplify_cfg final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "simplify-cfg"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        f_ = &f;
        bool changed = false;
        for (bool again = true; again;) {
            again = false;
            again |= fold_terminators();
            again |= remove_unreachable_blocks();
            again |= forward_empty_blocks();
            again |= remove_unreachable_blocks();
            again |= merge_blocks();
            changed |= again;
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    lil::function* f_ = nullptr;

    /// br and switch on constants, and br whose two edges are the same, become jmp.
    bool fold_terminators() {
        bool changed = false;
        for (lil::basic_block& block : f_->blocks()) {
            lil::instruction* term = block.terminator();
            if (term == nullptr) {
                continue;
            }
            std::vector<edge> edges = edges_of(*term);
            if (term->op() == lil::opcode::br) {
                lil::value* c = term->operand(0);
                if (c->kind() == lil::value_kind::constant_int) {
                    bool taken = !static_cast<lil::constant_int*>(c)->get().is_zero();
                    replace_terminator(term, {edges[taken ? 0 : 1]});
                    changed = true;
                } else if (same_edge(edges[0], edges[1])) {
                    replace_terminator(term, {edges[0]});
                    changed = true;
                }
            } else if (term->op() == lil::opcode::switch_) {
                lil::value* c = term->operand(0);
                if (c->kind() == lil::value_kind::constant_int) {
                    const apint& v = static_cast<lil::constant_int*>(c)->get();
                    usize chosen = 0;
                    for (usize i = 0; i < term->case_count(); ++i) {
                        if (term->case_value(i)->get() == v) {
                            chosen = i + 1;
                            break;
                        }
                    }
                    replace_terminator(term, {edges[chosen]});
                    changed = true;
                } else {
                    bool all_same = true;
                    for (const edge& e : edges) {
                        all_same = all_same && same_edge(e, edges[0]);
                    }
                    if (all_same) {
                        replace_terminator(term, {edges[0]});
                        changed = true;
                    }
                }
            }
        }
        return changed;
    }

    bool remove_unreachable_blocks() {
        std::unordered_set<lil::basic_block*> seen;
        std::vector<lil::basic_block*> stack{f_->entry()};
        seen.insert(f_->entry());
        while (!stack.empty()) {
            lil::basic_block* b = stack.back();
            stack.pop_back();
            for (lil::basic_block* s : lil::successors(b)) {
                if (seen.insert(s).second) {
                    stack.push_back(s);
                }
            }
        }
        std::vector<lil::basic_block*> dead;
        for (lil::basic_block& block : f_->blocks()) {
            if (!seen.contains(&block)) {
                dead.push_back(&block);
            }
        }
        // Values in dead blocks are used only by dead blocks: drop every operand first.
        for (lil::basic_block* block : dead) {
            for (lil::instruction& inst : block->instructions()) {
                for (usize i = 0; i < inst.operand_count(); ++i) {
                    inst.set_operand(i, nullptr);
                }
            }
        }
        for (lil::basic_block* block : dead) {
            while (lil::instruction* inst = block->instructions().back()) {
                inst->erase_from_parent();
            }
            f_->blocks().remove(block);
        }
        return !dead.empty();
    }

    /// A block with no parameters whose only instruction is jmp T(args).
    [[nodiscard]] lil::basic_block* forwarding_target(lil::basic_block* b) const {
        if (b == f_->entry() || !b->params().empty()) {
            return nullptr;
        }
        lil::instruction* term = b->terminator();
        if (term == nullptr || term->op() != lil::opcode::jmp ||
            &*b->instructions().begin() != term || term->target(0) == b ||
            term->target(0) == f_->entry()) {
            return nullptr;
        }
        return term->target(0);
    }

    /// Edges into an empty forwarding block go straight to its destination. The arguments of the
    /// final jmp dominate the forwarding block, so they also dominate every predecessor.
    bool forward_empty_blocks() {
        bool changed = false;
        for (lil::basic_block& block : f_->blocks()) {
            lil::instruction* term = block.terminator();
            if (term == nullptr || term->target_count() == 0) {
                continue;
            }
            std::vector<edge> edges = edges_of(*term);
            bool retarget = false;
            for (edge& e : edges) {
                // Follow the chain, stopping at a cycle of empty blocks.
                std::unordered_set<lil::basic_block*> visited{e.block};
                lil::basic_block* last = nullptr;
                lil::basic_block* at = e.block;
                while (lil::basic_block* next = forwarding_target(at)) {
                    if (!visited.insert(next).second) {
                        last = nullptr;
                        break;
                    }
                    last = at;
                    at = next;
                }
                if (last == nullptr) {
                    continue;
                }
                e = edges_of(*last->terminator())[0];
                retarget = true;
            }
            if (retarget) {
                replace_terminator(term, edges);
                changed = true;
            }
        }
        return changed;
    }

    /// A block whose only predecessor ends in an unconditional jump to it joins that predecessor.
    bool merge_blocks() {
        std::unordered_map<lil::basic_block*, usize> incoming;
        for (lil::basic_block& block : f_->blocks()) {
            if (lil::instruction* term = block.terminator()) {
                for (usize t = 0; t < term->target_count(); ++t) {
                    ++incoming[term->target(t)];
                }
            }
        }
        bool changed = false;
        std::vector<lil::basic_block*> order;
        for (lil::basic_block& block : f_->blocks()) {
            order.push_back(&block);
        }
        std::unordered_set<lil::basic_block*> removed;
        for (lil::basic_block* p : order) {
            if (removed.contains(p)) {
                continue;
            }
            while (true) {
                lil::instruction* term = p->terminator();
                if (term == nullptr || term->op() != lil::opcode::jmp) {
                    break;
                }
                lil::basic_block* b = term->target(0);
                if (b == p || b == f_->entry() || incoming[b] != 1) {
                    break;
                }
                std::vector<lil::value*> args = edges_of(*term)[0].args;
                term->erase_from_parent();
                for (usize i = 0; i < args.size(); ++i) {
                    b->param(i)->replace_all_uses_with(args[i]);
                }
                p->splice_from(*b);
                f_->blocks().remove(b);
                removed.insert(b);
                changed = true;
            }
        }
        return changed;
    }
};

} // namespace

std::unique_ptr<function_pass> create_simplify_cfg() {
    return std::make_unique<simplify_cfg>();
}

} // namespace alpine::opt
