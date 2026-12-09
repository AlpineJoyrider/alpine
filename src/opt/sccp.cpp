// Sparse conditional constant propagation (Wegman and Zadeck). Block parameters play the role
// of phi nodes: a parameter is the meet of the arguments on its executable incoming edges.

#include "alpine/opt/fold.hpp"
#include "alpine/opt/passes.hpp"

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

/// The lattice: unknown (not yet reached) < constant < overdefined. Poison is a constant
/// that meets any other constant as that constant, since poison may be refined to any value.
struct cell {
    enum class state : u8 { unknown, constant, overdefined };
    state s = state::unknown;
    lil::value* c = nullptr;
};

bool is_poison(const lil::value* v) {
    return v->kind() == lil::value_kind::constant_poison;
}

class sccp final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "sccp"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        m_ = f.parent();
        cells_.clear();
        executable_.clear();
        block_work_.clear();
        value_work_.clear();

        mark_block(f.entry());
        while (!block_work_.empty() || !value_work_.empty()) {
            while (!value_work_.empty()) {
                lil::value* v = value_work_.back();
                value_work_.pop_back();
                for (const lil::use* u = v->first_use(); u != nullptr; u = u->next_use()) {
                    lil::instruction* user = u->user();
                    if (executable_.contains(user->parent())) {
                        visit(*user);
                    }
                }
            }
            while (!block_work_.empty()) {
                lil::basic_block* b = block_work_.back();
                block_work_.pop_back();
                for (lil::instruction& i : b->instructions()) {
                    visit(i);
                }
            }
        }
        return rewrite(f) ? preserved_analyses::none().preserve_cfg() : preserved_analyses::all();
    }

private:
    lil::module* m_ = nullptr;
    std::unordered_map<const lil::value*, cell> cells_;
    std::unordered_set<const lil::basic_block*> executable_;
    std::vector<lil::basic_block*> block_work_;
    std::vector<lil::value*> value_work_;

    cell get(lil::value* v) {
        switch (v->kind()) {
        case lil::value_kind::constant_int:
        case lil::value_kind::constant_null:
        case lil::value_kind::constant_poison:
            return {cell::state::constant, v};
        case lil::value_kind::instruction:
        case lil::value_kind::block_param:
            return cells_[v];
        default:
            return {cell::state::overdefined, nullptr};
        }
    }

    /// Lowers v's cell by meeting it with `with`; queues v's users when it changes.
    void meet(lil::value* v, cell with) {
        cell& cur = cells_[v];
        cell next = cur;
        if (with.s == cell::state::unknown || cur.s == cell::state::overdefined) {
            return;
        }
        if (with.s == cell::state::overdefined) {
            next = with;
        } else if (cur.s == cell::state::unknown) {
            next = with;
        } else if (cur.c == with.c || is_poison(with.c)) {
            return;
        } else if (is_poison(cur.c)) {
            next = with;
        } else {
            next = {cell::state::overdefined, nullptr};
        }
        if (next.s != cur.s || next.c != cur.c) {
            cur = next;
            value_work_.push_back(v);
        }
    }

    void mark_block(lil::basic_block* b) {
        if (executable_.insert(b).second) {
            block_work_.push_back(b);
        }
    }

    /// Takes edge t of terminator term: the target becomes executable, and its parameters
    /// meet the edge's arguments.
    void take_edge(const lil::instruction& term, usize t) {
        lil::basic_block* target = term.target(t);
        auto args = term.target_args(t);
        for (usize a = 0; a < args.size(); ++a) {
            meet(target->param(a), get(args[a].get()));
        }
        mark_block(target);
    }

    void visit(lil::instruction& i) {
        if (i.is_terminator()) {
            visit_terminator(i);
            return;
        }
        if (i.ty()->is_void()) {
            return;
        }
        if (cells_[&i].s == cell::state::overdefined) {
            return;
        }
        // Operations fold cannot evaluate are overdefined.
        switch (lil::category(i.op())) {
        case lil::opcode_category::int_binary:
        case lil::opcode_category::int_compare:
        case lil::opcode_category::cast:
        case lil::opcode_category::select:
        case lil::opcode_category::freeze:
            break;
        default:
            meet(&i, {cell::state::overdefined, nullptr});
            return;
        }
        std::vector<lil::value*> ops;
        bool unknown = false;
        bool overdefined = false;
        for (usize n = 0; n < i.operand_count(); ++n) {
            cell c = get(i.operand(n));
            unknown = unknown || c.s == cell::state::unknown;
            overdefined = overdefined || c.s == cell::state::overdefined;
            ops.push_back(c.c);
        }
        if (i.op() == lil::opcode::select) {
            // A known condition picks one arm, whatever the other is.
            cell cond = get(i.operand(0));
            if (cond.s == cell::state::constant && !is_poison(cond.c)) {
                bool taken = !static_cast<lil::constant_int*>(cond.c)->get().is_zero();
                meet(&i, get(i.operand(taken ? 1 : 2)));
                return;
            }
        }
        if (unknown) {
            return;
        }
        if (overdefined) {
            meet(&i, {cell::state::overdefined, nullptr});
            return;
        }
        lil::value* r = fold(i, ops, *m_);
        meet(&i, r != nullptr ? cell{cell::state::constant, r}
                              : cell{cell::state::overdefined, nullptr});
    }

    void visit_terminator(lil::instruction& term) {
        switch (term.op()) {
        case lil::opcode::jmp:
            take_edge(term, 0);
            return;
        case lil::opcode::br: {
            cell c = get(term.operand(0));
            if (c.s == cell::state::unknown || (c.s == cell::state::constant && is_poison(c.c))) {
                return; // not yet known, or undefined behavior: no edge
            }
            if (c.s == cell::state::constant) {
                bool taken = !static_cast<lil::constant_int*>(c.c)->get().is_zero();
                take_edge(term, taken ? 0 : 1);
                return;
            }
            take_edge(term, 0);
            take_edge(term, 1);
            return;
        }
        case lil::opcode::switch_: {
            cell c = get(term.operand(0));
            if (c.s == cell::state::unknown || (c.s == cell::state::constant && is_poison(c.c))) {
                return;
            }
            if (c.s == cell::state::constant) {
                const apint& v = static_cast<lil::constant_int*>(c.c)->get();
                for (usize k = 0; k < term.case_count(); ++k) {
                    if (term.case_value(k)->get() == v) {
                        take_edge(term, k + 1);
                        return;
                    }
                }
                take_edge(term, 0);
                return;
            }
            for (usize t = 0; t < term.target_count(); ++t) {
                take_edge(term, t);
            }
            return;
        }
        default:
            return;
        }
    }

    /// Replaces every value proven constant. Branches on now-constant conditions are left for
    /// simplify-cfg, which also deletes the blocks that never run.
    bool rewrite(lil::function& f) {
        bool changed = false;
        std::vector<lil::instruction*> dead;
        for (lil::basic_block& b : f.blocks()) {
            if (!executable_.contains(&b)) {
                continue;
            }
            for (lil::block_param* p : b.params()) {
                cell c = cells_[p];
                if (c.s == cell::state::constant && p->has_uses()) {
                    p->replace_all_uses_with(c.c);
                    changed = true;
                }
            }
            for (lil::instruction& i : b.instructions()) {
                cell c = cells_[&i];
                if (c.s != cell::state::constant) {
                    continue;
                }
                if (i.has_uses()) {
                    i.replace_all_uses_with(c.c);
                    changed = true;
                }
                if (!has_side_effects(i)) {
                    dead.push_back(&i);
                }
            }
        }
        for (lil::instruction* i : dead) {
            i->erase_from_parent();
            changed = true;
        }
        return changed;
    }
};

} // namespace

std::unique_ptr<function_pass> create_sccp() {
    return std::make_unique<sccp>();
}

} // namespace alpine::opt
