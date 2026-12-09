// Promotes stack slots to SSA values: the classic SSA construction (Cytron et al.), with block
// parameters in place of phi nodes, placed only where the value is live (pruned SSA).

#include "edges.hpp"

#include "alpine/lil/dominators.hpp"
#include "alpine/opt/passes.hpp"

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

/// An alloca in the entry block holding a first-class value, used only by plain loads and
/// stores of exactly its type.
bool promotable(const lil::instruction& a) {
    const lil::type* t = a.aux_type();
    if (a.op() != lil::opcode::alloca || !t->is_first_class()) {
        return false;
    }
    for (const lil::use* u = a.first_use(); u != nullptr; u = u->next_use()) {
        const lil::instruction* user = u->user();
        if (user->has_flag(lil::flag::volatile_)) {
            return false;
        }
        if (user->op() == lil::opcode::load) {
            if (user->ty() != t) {
                return false;
            }
        } else if (user->op() == lil::opcode::store) {
            // The slot is the address, never the stored value.
            if (user->operand(0) == &a || user->operand(1) != &a || user->operand(0)->ty() != t) {
                return false;
            }
        } else {
            return false;
        }
    }
    return true;
}

class mem2reg final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "mem2reg"; }

    preserved_analyses run(lil::function& f, analysis_manager& am) override {
        std::vector<lil::instruction*> slots;
        for (lil::instruction& i : f.entry()->instructions()) {
            if (i.op() == lil::opcode::alloca && promotable(i)) {
                slots.push_back(&i);
            }
        }
        if (slots.empty()) {
            return preserved_analyses::all();
        }
        f_ = &f;
        dom_ = &am.get<dominators>(f);
        slot_index_.clear();
        for (usize s = 0; s < slots.size(); ++s) {
            slot_index_.emplace(slots[s], s);
        }
        compute_tree();
        new_params_.clear();
        for (usize s = 0; s < slots.size(); ++s) {
            place_params(slots[s], s);
        }
        rename(slots);
        return preserved_analyses::none().preserve_cfg();
    }

private:
    lil::function* f_ = nullptr;
    const lil::dominator_tree* dom_ = nullptr;
    std::unordered_map<const lil::instruction*, usize> slot_index_;
    std::unordered_map<lil::basic_block*, std::vector<lil::basic_block*>> children_;
    std::unordered_map<lil::basic_block*, std::vector<lil::basic_block*>> frontier_;
    std::unordered_map<const lil::basic_block*, std::vector<lil::basic_block*>> preds_;
    /// The parameters each block gained: (slot, parameter), in parameter order.
    std::unordered_map<lil::basic_block*, std::vector<std::pair<usize, lil::block_param*>>>
        new_params_;

    void compute_tree() {
        children_.clear();
        frontier_.clear();
        preds_ = lil::predecessors(*f_);
        for (lil::basic_block* b : dom_->reverse_post_order()) {
            if (lil::basic_block* parent = dom_->idom(b)) {
                children_[parent].push_back(b);
            }
        }
        // Dominance frontiers (Cooper, Harvey and Kennedy).
        for (lil::basic_block* b : dom_->reverse_post_order()) {
            std::unordered_set<lil::basic_block*> distinct;
            for (lil::basic_block* p : preds_[b]) {
                if (dom_->reachable(p)) {
                    distinct.insert(p);
                }
            }
            if (distinct.size() < 2) {
                continue;
            }
            for (lil::basic_block* p : distinct) {
                for (lil::basic_block* runner = p; runner != nullptr && runner != dom_->idom(b);
                     runner = dom_->idom(runner)) {
                    std::vector<lil::basic_block*>& df = frontier_[runner];
                    if (df.empty() || df.back() != b) {
                        df.push_back(b);
                    }
                }
            }
        }
    }

    /// Adds block parameters for one slot at the iterated dominance frontier of its stores,
    /// limited to blocks where the slot's value is live on entry.
    void place_params(lil::instruction* slot, usize index) {
        std::unordered_set<lil::basic_block*> defs;
        std::unordered_set<lil::basic_block*> live_in;
        std::vector<lil::basic_block*> work;
        // A block that loads before any store needs the incoming value.
        std::unordered_set<lil::basic_block*> use_blocks;
        for (const lil::use* u = slot->first_use(); u != nullptr; u = u->next_use()) {
            lil::basic_block* b = u->user()->parent();
            (u->user()->op() == lil::opcode::store ? defs : use_blocks).insert(b);
        }
        for (lil::basic_block* b : use_blocks) {
            for (lil::instruction& i : b->instructions()) {
                if (i.op() == lil::opcode::store && i.operand(1) == slot) {
                    break;
                }
                if (i.op() == lil::opcode::load && i.operand(0) == slot) {
                    if (live_in.insert(b).second) {
                        work.push_back(b);
                    }
                    break;
                }
            }
        }
        while (!work.empty()) {
            lil::basic_block* b = work.back();
            work.pop_back();
            for (lil::basic_block* p : preds_[b]) {
                if (!defs.contains(p) && live_in.insert(p).second) {
                    work.push_back(p);
                }
            }
        }
        std::unordered_set<lil::basic_block*> has_param;
        std::vector<lil::basic_block*> def_work(defs.begin(), defs.end());
        while (!def_work.empty()) {
            lil::basic_block* d = def_work.back();
            def_work.pop_back();
            for (lil::basic_block* join : frontier_[d]) {
                if (!live_in.contains(join) || !has_param.insert(join).second) {
                    continue;
                }
                lil::block_param* p = join->add_param(slot->aux_type(), slot->name());
                new_params_[join].emplace_back(index, p);
                if (!defs.contains(join)) {
                    def_work.push_back(join);
                }
            }
        }
    }

    /// Walks the dominator tree, replacing loads with the slot's current value, and passing
    /// the current values to the new block parameters on every edge.
    void rename(const std::vector<lil::instruction*>& slots) {
        lil::module& m = *f_->parent();
        std::vector<lil::value*> initial;
        for (lil::instruction* s : slots) {
            initial.push_back(m.get_poison(s->aux_type()));
        }
        std::vector<lil::instruction*> dead;
        struct frame {
            lil::basic_block* block;
            std::vector<lil::value*> current;
        };
        std::vector<frame> stack{{f_->entry(), initial}};
        // Unreachable blocks keep a consistent shape: they see undefined (poison) values.
        for (lil::basic_block& b : f_->blocks()) {
            if (!dom_->reachable(&b)) {
                stack.push_back({&b, initial});
            }
        }
        while (!stack.empty()) {
            frame fr = std::move(stack.back());
            stack.pop_back();
            lil::basic_block* b = fr.block;
            for (const auto& [s, p] : new_params_[b]) {
                fr.current[s] = p;
            }
            for (lil::instruction& i : b->instructions()) {
                if (i.op() == lil::opcode::load) {
                    if (auto it = slot_index_.find(as_instruction(i.operand(0)));
                        it != slot_index_.end()) {
                        i.replace_all_uses_with(fr.current[it->second]);
                        dead.push_back(&i);
                    }
                } else if (i.op() == lil::opcode::store) {
                    if (auto it = slot_index_.find(as_instruction(i.operand(1)));
                        it != slot_index_.end()) {
                        fr.current[it->second] = i.operand(0);
                        dead.push_back(&i);
                    }
                }
            }
            lil::instruction* term = b->terminator();
            std::vector<detail::edge> edges = detail::edges_of(*term);
            bool grows = false;
            for (detail::edge& e : edges) {
                for (const auto& [s, p] : new_params_[e.block]) {
                    e.args.push_back(fr.current[s]);
                    grows = true;
                }
            }
            if (grows) {
                detail::replace_terminator(term, edges);
            }
            if (dom_->reachable(b)) {
                for (lil::basic_block* child : children_[b]) {
                    stack.push_back({child, fr.current});
                }
            }
        }
        // Latest first, so a store goes before a load whose result it stored.
        for (auto it = dead.rbegin(); it != dead.rend(); ++it) {
            (*it)->erase_from_parent();
        }
        for (lil::instruction* s : slots) {
            s->erase_from_parent();
        }
    }

    static const lil::instruction* as_instruction(const lil::value* v) {
        return v != nullptr && v->kind() == lil::value_kind::instruction
                   ? static_cast<const lil::instruction*>(v)
                   : nullptr;
    }
};

} // namespace

std::unique_ptr<function_pass> create_mem2reg() {
    return std::make_unique<mem2reg>();
}

} // namespace alpine::opt
