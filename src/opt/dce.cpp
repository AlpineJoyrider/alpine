#include "edges.hpp"

#include "alpine/opt/passes.hpp"

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

/// Mark and sweep: instructions with side effects are live, and so is everything they use.
/// An edge argument is live only when the parameter it is passed to is live, so dead cycles
/// through block parameters (such as a loop variable that nothing reads) are removed too.
class dce final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "dce"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        live_.clear();
        work_.clear();
        incoming_.clear();
        for (lil::basic_block& b : f.blocks()) {
            if (lil::instruction* term = b.terminator()) {
                for (usize t = 0; t < term->target_count(); ++t) {
                    incoming_[term->target(t)].push_back({term, t});
                }
            }
        }
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& i : b.instructions()) {
                if (has_side_effects(i)) {
                    mark(&i);
                }
            }
        }
        while (!work_.empty()) {
            lil::value* v = work_.back();
            work_.pop_back();
            if (v->kind() == lil::value_kind::block_param) {
                auto* p = static_cast<lil::block_param*>(v);
                for (const auto& [term, t] : incoming_[p->parent()]) {
                    mark(term->target_args(t)[p->index()].get());
                }
                continue;
            }
            auto* i = static_cast<lil::instruction*>(v);
            usize count = i->is_terminator() && i->target_count() > 0
                              ? i->target_info(0).first_arg // operands before the edge arguments
                              : i->operand_count();
            for (usize n = 0; n < count; ++n) {
                mark(i->operand(n));
            }
        }
        return sweep(f) ? preserved_analyses::none().preserve_cfg() : preserved_analyses::all();
    }

private:
    std::unordered_set<const lil::value*> live_;
    std::vector<lil::value*> work_;
    std::unordered_map<const lil::basic_block*, std::vector<std::pair<lil::instruction*, usize>>>
        incoming_;

    void mark(lil::value* v) {
        if (v == nullptr || (v->kind() != lil::value_kind::instruction &&
                             v->kind() != lil::value_kind::block_param)) {
            return;
        }
        if (live_.insert(v).second) {
            work_.push_back(v);
        }
    }

    bool sweep(lil::function& f) {
        // Dead parameters, by block: drop their arguments from every edge first.
        std::unordered_map<const lil::basic_block*, std::vector<bool>> dead_params;
        for (lil::basic_block& b : f.blocks()) {
            for (lil::block_param* p : b.params()) {
                if (!live_.contains(p)) {
                    std::vector<bool>& d = dead_params[&b];
                    d.resize(b.params().size(), false);
                    d[p->index()] = true;
                }
            }
        }
        if (!dead_params.empty()) {
            for (lil::basic_block& b : f.blocks()) {
                lil::instruction* term = b.terminator();
                if (term == nullptr) {
                    continue;
                }
                std::vector<detail::edge> edges = detail::edges_of(*term);
                bool rebuild = false;
                for (detail::edge& e : edges) {
                    auto it = dead_params.find(e.block);
                    if (it == dead_params.end()) {
                        continue;
                    }
                    std::vector<lil::value*> kept;
                    for (usize a = 0; a < e.args.size(); ++a) {
                        if (!it->second[a]) {
                            kept.push_back(e.args[a]);
                        }
                    }
                    e.args = std::move(kept);
                    rebuild = true;
                }
                if (rebuild) {
                    live_.insert(detail::replace_terminator(term, edges));
                }
            }
        }
        // Dead instructions are used only by other dead instructions now.
        std::vector<lil::instruction*> dead;
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& i : b.instructions()) {
                if (!live_.contains(&i)) {
                    dead.push_back(&i);
                }
            }
        }
        for (lil::instruction* i : dead) {
            for (usize n = 0; n < i->operand_count(); ++n) {
                i->set_operand(n, nullptr);
            }
        }
        for (lil::instruction* i : dead) {
            i->erase_from_parent();
        }
        for (auto& [block, positions] : dead_params) {
            auto* b = const_cast<lil::basic_block*>(block);
            for (usize n = positions.size(); n-- > 0;) {
                if (positions[n]) {
                    b->erase_param(n);
                }
            }
        }
        return !dead.empty() || !dead_params.empty();
    }
};

} // namespace

std::unique_ptr<function_pass> create_dce() {
    return std::make_unique<dce>();
}

} // namespace alpine::opt
