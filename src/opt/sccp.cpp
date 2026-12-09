// Sparse conditional constant propagation (Wegman and Zadeck). Block parameters play the role
// of phi nodes: a parameter is the meet of the arguments on its executable incoming edges.
//
// "ipsccp" runs the same solver over the whole module: for functions whose every call is
// visible, a parameter is the meet of the arguments of the calls that run, and the result of a
// call is the meet of the values its callee returns. It starts optimistic (nothing reached) and
// solves functions in rounds until the parameters and results stop changing.

#include "call_graph.hpp"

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

/// The meet of two cells.
cell meet_cells(cell a, cell b) {
    if (b.s == cell::state::unknown || a.s == cell::state::overdefined) {
        return a;
    }
    if (a.s == cell::state::unknown || b.s == cell::state::overdefined) {
        return b;
    }
    if (a.c == b.c || is_poison(b.c)) {
        return a;
    }
    if (is_poison(a.c)) {
        return b;
    }
    return {cell::state::overdefined, nullptr};
}

/// What the solver knows about values outside the function it solves.
struct interprocedural {
    /// The cell of each parameter of a function whose calls are all known; other arguments
    /// are overdefined.
    std::unordered_map<const lil::argument*, cell> arguments;
    /// The cell of the result of each function whose calls are all known; other calls are
    /// overdefined.
    std::unordered_map<const lil::function*, cell> results;
};

/// Solves one function.
class solver {
public:
    explicit solver(const interprocedural* ip = nullptr) : ip_(ip) {}

    void solve(lil::function& f) {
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
    }

    [[nodiscard]] bool executable(const lil::basic_block* b) const {
        return executable_.contains(b);
    }

    cell get(lil::value* v) {
        switch (v->kind()) {
        case lil::value_kind::constant_int:
        case lil::value_kind::constant_null:
        case lil::value_kind::constant_poison:
            return {cell::state::constant, v};
        case lil::value_kind::instruction:
        case lil::value_kind::block_param:
            return cells_[v];
        case lil::value_kind::argument:
            if (ip_ != nullptr) {
                auto it = ip_->arguments.find(static_cast<lil::argument*>(v));
                if (it != ip_->arguments.end()) {
                    return it->second;
                }
            }
            return {cell::state::overdefined, nullptr};
        default:
            return {cell::state::overdefined, nullptr};
        }
    }

    /// Replaces every value proven constant. Branches on now-constant conditions are left for
    /// simplify-cfg, which also deletes the blocks that never run.
    bool rewrite(lil::function& f) {
        bool changed = false;
        if (ip_ != nullptr) {
            for (lil::argument* a : f.args()) {
                cell c = get(a);
                if (c.s == cell::state::constant && a->has_uses()) {
                    a->replace_all_uses_with(c.c);
                    changed = true;
                }
            }
        }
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

private:
    const interprocedural* ip_;
    lil::module* m_ = nullptr;
    std::unordered_map<const lil::value*, cell> cells_;
    std::unordered_set<const lil::basic_block*> executable_;
    std::vector<lil::basic_block*> block_work_;
    std::vector<lil::value*> value_work_;

    /// Lowers v's cell by meeting it with `with`; queues v's users when it changes.
    void meet(lil::value* v, cell with) {
        cell& cur = cells_[v];
        cell next = meet_cells(cur, with);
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
        if (i.op() == lil::opcode::call && ip_ != nullptr) {
            lil::function* callee = detail::direct_callee(i);
            auto it = callee != nullptr ? ip_->results.find(callee) : ip_->results.end();
            meet(&i,
                 it != ip_->results.end() ? it->second : cell{cell::state::overdefined, nullptr});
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
};

class sccp final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "sccp"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        solver s;
        s.solve(f);
        return s.rewrite(f) ? preserved_analyses::none().preserve_cfg() : preserved_analyses::all();
    }
};

class ipsccp final : public module_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "ipsccp"; }

    preserved_analyses run(lil::module& m, analysis_manager& am) override {
        std::unordered_set<const lil::value*> refs = detail::referenced_by_initializers(m);
        interprocedural ip;
        std::vector<lil::function*> defined;
        for (lil::function* f : m.functions()) {
            if (f->is_declaration()) {
                continue;
            }
            defined.push_back(f);
            if (detail::all_calls_known(*f, refs)) {
                for (lil::argument* a : f->args()) {
                    ip.arguments[a] = {};
                }
                ip.results[f] = {};
            }
        }
        if (ip.results.empty()) {
            return preserved_analyses::all();
        }
        // Each round solves every function with the current parameter and result cells, then
        // recomputes them from the calls and returns that run. The cells only move down the
        // lattice, two steps at most, so the rounds end.
        usize max_rounds = 2 * (ip.arguments.size() + ip.results.size()) + 2;
        bool stable = false;
        for (usize round = 0; round < max_rounds && !stable; ++round) {
            interprocedural next;
            for (const auto& [a, c] : ip.arguments) {
                next.arguments[a] = {};
            }
            for (const auto& [f, c] : ip.results) {
                next.results[f] = {};
            }
            for (lil::function* f : defined) {
                solver s(&ip);
                s.solve(*f);
                collect(*f, s, next);
            }
            stable = same(ip, next);
            ip = std::move(next);
        }
        if (!stable) {
            return preserved_analyses::all();
        }
        bool changed = false;
        for (lil::function* f : defined) {
            solver s(&ip);
            s.solve(*f);
            if (s.rewrite(*f)) {
                am.invalidate(*f, preserved_analyses::none().preserve_cfg());
                changed = true;
            }
        }
        (void)changed; // each changed function's analyses were invalidated above
        return preserved_analyses::all();
    }

private:
    /// Meets the arguments of f's calls that run into their callees' parameters, and f's
    /// returned values into its result.
    static void collect(lil::function& f, solver& s, interprocedural& next) {
        auto result = next.results.find(&f);
        for (lil::basic_block& b : f.blocks()) {
            if (!s.executable(&b)) {
                continue;
            }
            for (lil::instruction& i : b.instructions()) {
                if (i.op() == lil::opcode::ret && result != next.results.end()) {
                    cell c = i.operand_count() > 0 ? s.get(i.operand(0))
                                                   : cell{cell::state::overdefined, nullptr};
                    result->second = meet_cells(result->second, c);
                }
                if (i.op() != lil::opcode::call) {
                    continue;
                }
                lil::function* callee = detail::direct_callee(i);
                if (callee == nullptr || !next.results.contains(callee)) {
                    continue;
                }
                for (usize a = 0; a < i.call_arg_count(); ++a) {
                    cell& p = next.arguments[callee->arg(a)];
                    p = meet_cells(p, s.get(i.call_arg(a)));
                }
            }
        }
    }

    static bool same(const interprocedural& a, const interprocedural& b) {
        auto eq = [](const cell& x, const cell& y) { return x.s == y.s && x.c == y.c; };
        for (const auto& [k, c] : a.arguments) {
            if (!eq(c, b.arguments.at(k))) {
                return false;
            }
        }
        for (const auto& [k, c] : a.results) {
            if (!eq(c, b.results.at(k))) {
                return false;
            }
        }
        return true;
    }
};

} // namespace

std::unique_ptr<function_pass> create_sccp() {
    return std::make_unique<sccp>();
}

std::unique_ptr<module_pass> create_ipsccp() {
    return std::make_unique<ipsccp>();
}

} // namespace alpine::opt
