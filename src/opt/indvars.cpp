// Induction variable simplification and loop deletion, for loops whose trip count is a known
// constant (see scalar_evolution):
//
// - A value the loop passes out through its exit that is an affine function of an induction
//   variable with a constant start is computed directly after the loop instead: the
//   variable's value on the last trip is start + (trips - 1) * step.
// - A loop that then has no effect (no stores, calls, volatile loads, divisions that may trap
//   or allocas) and whose values nothing after it uses is deleted: the preheader jumps
//   straight to the exit. The known trip count shows that the loop ends, so deleting it does
//   not remove an infinite loop.

#include "edges.hpp"
#include "loop_utils.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"
#include "alpine/opt/scev.hpp"

namespace alpine::opt {

namespace {

/// Loops are stepped through at most this many trips to find their trip count.
constexpr u64 max_trips = 1u << 16;

class indvars final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "indvars"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        bool changed = detail::canonicalize_loops(f);
        for (usize round = 0; round < 64; ++round) {
            lil::dominator_tree dom(f);
            loop_info loops(f, dom);
            bool any = false;
            for (loop* l : loops.innermost_first()) {
                if (simplify(*l, dom)) {
                    any = true;
                    break; // deleting a loop changes the nest
                }
            }
            if (!any) {
                break;
            }
            changed = true;
            detail::canonicalize_loops(f);
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    /// Replaces exit values and deletes the loop if it became dead. Returns whether the
    /// function changed.
    bool simplify(const loop& l, const lil::dominator_tree& dom) {
        scalar_evolution se(l);
        std::optional<u64> trips = se.trip_count(max_trips);
        if (!trips || !detail::form_lcssa(l, dom)) {
            return false;
        }
        lil::basic_block* exit = se.exit();
        lil::instruction* term = se.latch()->terminator();
        std::span<const lil::use> outgoing;
        for (usize t = 0; t < term->target_count(); ++t) {
            if (term->target(t) == exit) {
                outgoing = term->target_args(t);
            }
        }
        lil::module& m = *exit->parent()->parent();
        bool changed = false;
        for (usize n = 0; n < exit->params().size(); ++n) {
            lil::block_param* p = exit->param(n);
            if (!p->has_uses()) {
                continue;
            }
            for (const induction& iv : se.inductions()) {
                if (iv.init->kind() != lil::value_kind::constant_int) {
                    continue;
                }
                std::optional<affine> a = se.evaluate(outgoing[n].get(), iv);
                if (!a) {
                    continue;
                }
                u32 width = iv.param->ty()->integer_width();
                apint last = static_cast<const lil::constant_int*>(iv.init)->get().add(
                    iv.step.mul(apint(width, *trips - 1)));
                apint constant = a->scale.mul(last).add(a->constant);
                lil::builder b(m);
                b.set_insert_point(exit->instructions().front());
                lil::value* v = b.int_const(p->ty(), constant);
                for (const auto& [term_value, coefficient] : a->terms) {
                    lil::value* t = term_value;
                    if (!coefficient.is_one()) {
                        t = b.mul(t, b.int_const(p->ty(), coefficient));
                    }
                    v = constant.is_zero() && v->kind() == lil::value_kind::constant_int
                            ? t
                            : b.add(v, t);
                }
                p->replace_all_uses_with(v);
                changed = true;
                break;
            }
        }
        if (!deletable(l, exit)) {
            return changed;
        }
        lil::basic_block* pre = l.preheader();
        std::vector<lil::value*> args;
        for (lil::block_param* p : exit->params()) {
            args.push_back(m.get_poison(p->ty()));
        }
        lil::builder b(m);
        lil::instruction* jump = pre->terminator();
        b.set_insert_point(jump);
        b.set_location(jump->location());
        b.jmp({exit, args});
        jump->erase_from_parent();
        return true;
    }

    /// Whether the loop has no effect and nothing after it uses its values.
    static bool deletable(const loop& l, const lil::basic_block* exit) {
        for (const lil::block_param* p : exit->params()) {
            if (p->has_uses()) {
                return false;
            }
        }
        for (lil::basic_block* b : l.blocks()) {
            for (const lil::instruction& i : b->instructions()) {
                if ((has_side_effects(i) && !i.is_terminator()) || i.op() == lil::opcode::alloca) {
                    return false;
                }
            }
        }
        return true;
    }
};

} // namespace

std::unique_ptr<function_pass> create_indvars() {
    return std::make_unique<indvars>();
}

} // namespace alpine::opt
