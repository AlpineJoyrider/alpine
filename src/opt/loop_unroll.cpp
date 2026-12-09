// Loop unrolling, for loops whose trip count is a known constant (see scalar_evolution):
//
// - Full unrolling: the body is copied once per trip and the copies are chained, so the loop
//   disappears; constant propagation then usually folds the induction variables away. Only
//   when trips times size stays within a budget.
// - Partial unrolling (O3): the body is copied k times, for the largest k of 8, 4 or 2 that
//   divides the trip count and fits the budget. Only the last copy keeps the exit test: the
//   others cannot exit there, since the count is a multiple of k.
//
// Exits other than the latch are kept in every copy. Values used after the loop are first
// routed through parameters of the exit blocks (loop-closed SSA), so each copy passes its own.

#include "edges.hpp"
#include "loop_utils.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"
#include "alpine/opt/scev.hpp"

#include <string>
#include <unordered_set>

namespace alpine::opt {

namespace {

/// Most trips a loop may have to be unrolled fully.
constexpr u64 max_full_trips = 64;

class loop_unroll final : public function_pass {
public:
    loop_unroll(usize budget, bool partial) : budget_(budget), partial_(partial) {}

    [[nodiscard]] std::string_view name() const override { return "loop-unroll"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        bool changed = detail::canonicalize_loops(f);
        done_.clear();
        for (usize round = 0; round < 64; ++round) {
            lil::dominator_tree dom(f);
            loop_info loops(f, dom);
            bool unrolled = false;
            for (loop* l : loops.innermost_first()) {
                if (unroll(*l, dom)) {
                    unrolled = true;
                    break;
                }
            }
            if (!unrolled) {
                break;
            }
            changed = true;
            detail::canonicalize_loops(f);
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    usize budget_;
    bool partial_;
    /// Headers of loops already unrolled partially, so they are not unrolled again.
    std::unordered_set<const lil::basic_block*> done_;

    bool unroll(const loop& l, const lil::dominator_tree& dom) {
        if (!l.children().empty() || done_.contains(l.header())) {
            return false;
        }
        scalar_evolution se(l);
        std::optional<u64> trips = se.trip_count(max_full_trips * 64);
        if (!trips) {
            return false;
        }
        usize size = 0;
        for (lil::basic_block* b : l.blocks()) {
            for (const lil::instruction& i : b->instructions()) {
                if (i.op() == lil::opcode::alloca) {
                    return false;
                }
                ++size;
            }
        }
        u64 copies = 0;
        bool full = *trips <= max_full_trips && *trips * size <= budget_;
        if (full) {
            copies = *trips;
        } else if (partial_) {
            for (u64 k : {8, 4, 2}) {
                if (*trips % k == 0 && k * size <= budget_) {
                    copies = k;
                    break;
                }
            }
        }
        if (copies == 0) {
            return false;
        }
        if (!detail::form_lcssa(l, dom)) {
            return false;
        }
        lil::basic_block* head = l.header();
        lil::basic_block* latch = se.latch();
        // Version 0 is the loop itself; the others are copies of it.
        std::vector<lil::basic_block*> heads{head};
        std::vector<lil::basic_block*> latches{latch};
        for (u64 v = 1; v < copies; ++v) {
            detail::loop_copy copy = detail::clone_loop(l, ".unroll" + std::to_string(v));
            heads.push_back(copy.blocks.at(head));
            latches.push_back(copy.blocks.at(latch));
        }
        for (u64 v = 0; v < copies; ++v) {
            lil::instruction* term = latches[v]->terminator();
            std::vector<detail::edge> edges = detail::edges_of(*term);
            detail::edge back;
            detail::edge out;
            for (detail::edge& e : edges) {
                (e.block == heads[v] ? back : out) = e;
            }
            bool last = v + 1 == copies;
            std::vector<detail::edge> replacement;
            if (!last) {
                back.block = heads[v + 1];
                replacement = {back};
            } else if (full) {
                replacement = {out};
            } else {
                back.block = heads[0];
                replacement = edges;
                for (detail::edge& e : replacement) {
                    if (e.block == heads[v]) {
                        e = back;
                    }
                }
            }
            detail::replace_terminator(term, replacement);
        }
        if (!full) {
            done_.insert(head);
        }
        return true;
    }
};

} // namespace

std::unique_ptr<function_pass> create_loop_unroll(usize budget, bool partial) {
    return std::make_unique<loop_unroll>(budget, partial);
}

} // namespace alpine::opt
