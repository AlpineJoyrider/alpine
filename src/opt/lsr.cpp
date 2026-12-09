// Loop strength reduction: values that grow by a constant amount on every trip become
// induction variables of their own, so the loop adds instead of multiplying.
//
// - An address `ptradd base, offset`, where base is loop-invariant and offset is an affine
//   function of an induction variable (scale * iv + invariant), becomes a pointer that starts
//   at base + scale * start + invariant in the preheader and moves by scale * step each trip.
//   Addresses with the same base whose offsets differ only by a constant (as unrolled loops'
//   do) share one pointer, plus a constant offset that the backend folds into the address.
// - A multiplication or shift that is an affine function of an induction variable becomes an
//   integer variable that grows by scale * step, shared the same way.
//
// Only innermost loops are reduced, at most four new variables each. The computations the new
// variables replace are left for DCE. All arithmetic wraps, like
// the original's would (where the original had nsw or nuw, its overflow was poison, so any
// value refines it).

#include "edges.hpp"
#include "loop_utils.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"
#include "alpine/opt/scev.hpp"

namespace alpine::opt {

namespace {

/// At most this many new variables per loop, to bound register pressure.
constexpr usize max_new_variables = 4;

class lsr final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "loop-strength-reduce"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        bool cfg = detail::canonicalize_loops(f);
        lil::dominator_tree dom(f);
        loop_info loops(f, dom);
        bool changed = false;
        // Only innermost loops: they run most, and the new variables of an outer loop would
        // stay live across its inner loops.
        for (loop* l : loops.innermost_first()) {
            if (l->children().empty()) {
                changed |= reduce(*l);
            }
        }
        if (cfg) {
            return preserved_analyses::none();
        }
        return changed ? preserved_analyses::none().preserve_cfg() : preserved_analyses::all();
    }

private:
    struct variable {
        const induction* iv;
        lil::value* base; ///< For pointers; null for integers.
        affine function;
        lil::block_param* param;
    };

    static bool reduce(const loop& l) {
        scalar_evolution se(l);
        if (!se.canonical() || se.inductions().empty()) {
            return false;
        }
        std::vector<variable> made;
        bool changed = false;
        // Addresses first: their offsets are often built from the multiplications that the
        // second round would otherwise replace on their own.
        for (bool addresses : {true, false}) {
            for (lil::basic_block* b : l.blocks()) {
                for (lil::instruction* i = b->instructions().front(); i != nullptr;) {
                    lil::instruction* next = i->next_node();
                    if ((i->op() == lil::opcode::ptradd) == addresses) {
                        changed |= consider(se, *i, made);
                    }
                    i = next;
                }
            }
        }
        return changed;
    }

    static bool consider(const scalar_evolution& se, lil::instruction& i,
                         std::vector<variable>& made) {
        const loop& l = se.the_loop();
        lil::value* base = nullptr;
        lil::value* subject = nullptr;
        if (i.op() == lil::opcode::ptradd) {
            base = i.operand(0);
            subject = i.operand(1);
            // Only an offset that is computed in the loop is worth replacing.
            if (detail::defined_in(base, l) || subject->kind() != lil::value_kind::instruction ||
                !detail::defined_in(subject, l)) {
                return false;
            }
        } else if (i.op() == lil::opcode::mul || i.op() == lil::opcode::shl) {
            subject = &i;
        } else {
            return false;
        }
        for (const induction& iv : se.inductions()) {
            std::optional<affine> a = se.evaluate(subject, iv);
            if (!a || a->scale.is_zero()) {
                continue;
            }
            for (const variable& v : made) {
                if (v.iv == &iv && v.base == base && v.function.scale == a->scale &&
                    v.function.same_terms(*a)) {
                    apint delta = a->constant.sub(v.function.constant);
                    lil::value* r = v.param;
                    if (!delta.is_zero()) {
                        lil::builder b(*l.header()->parent()->parent());
                        b.set_insert_point(&i);
                        lil::value* d = b.int_const(iv.param->ty(), delta);
                        r = base != nullptr ? b.ptradd(v.param, d) : b.add(v.param, d);
                    }
                    i.replace_all_uses_with(r);
                    return true;
                }
            }
            if (made.size() >= max_new_variables) {
                return false;
            }
            lil::block_param* p = create(se, iv, base, *a, i.ty(), i.name());
            made.push_back({&iv, base, *a, p});
            i.replace_all_uses_with(p);
            return true;
        }
        return false;
    }

    /// Adds a header parameter that holds base + f(iv) (or f(iv) without a base).
    static lil::block_param* create(const scalar_evolution& se, const induction& iv,
                                    lil::value* base, const affine& f, const lil::type* t,
                                    std::string_view name) {
        const loop& l = se.the_loop();
        lil::basic_block* head = l.header();
        lil::basic_block* pre = l.preheader();
        lil::basic_block* latch = se.latch();
        lil::module& m = *head->parent()->parent();
        const lil::type* int_type = iv.param->ty();
        lil::builder b(m);

        // The start, in the preheader.
        b.set_insert_point(pre->terminator());
        lil::value* start = b.int_const(int_type, f.constant);
        auto add = [&](lil::value* acc, lil::value* term) -> lil::value* {
            if (acc->kind() == lil::value_kind::constant_int &&
                static_cast<lil::constant_int*>(acc)->get().is_zero()) {
                return term;
            }
            return b.add(acc, term);
        };
        auto times = [&](lil::value* v, const apint& k) -> lil::value* {
            return k.is_one() ? v : b.mul(v, b.int_const(int_type, k));
        };
        if (iv.init->kind() == lil::value_kind::constant_int) {
            apint init = static_cast<const lil::constant_int*>(iv.init)->get();
            start = b.int_const(int_type, f.constant.add(init.mul(f.scale)));
        } else {
            start = add(start, times(iv.init, f.scale));
        }
        for (const auto& [v, k] : f.terms) {
            start = add(start, times(v, k));
        }
        if (base != nullptr) {
            bool zero = start->kind() == lil::value_kind::constant_int &&
                        static_cast<lil::constant_int*>(start)->get().is_zero();
            start = zero ? base : b.ptradd(base, start);
        }

        // The next value, at the end of the latch.
        lil::block_param* p = head->add_param(t, name);
        // Before the exit test's compare, if it is right before the branch, so the backend
        // can still fuse the two.
        lil::instruction* position = latch->terminator();
        if (position->op() == lil::opcode::br && position->prev_node() != nullptr &&
            position->operand(0) == position->prev_node()) {
            position = position->prev_node();
        }
        b.set_insert_point(position);
        lil::value* stride = b.int_const(int_type, f.scale.mul(iv.step));
        lil::value* next = base != nullptr ? b.ptradd(p, stride) : b.add(p, stride);

        for (auto [from, value] : {std::pair{pre, start}, std::pair{latch, next}}) {
            std::vector<detail::edge> edges = detail::edges_of(*from->terminator());
            for (detail::edge& e : edges) {
                if (e.block == head) {
                    e.args.push_back(value);
                }
            }
            detail::replace_terminator(from->terminator(), edges);
        }
        return p;
    }
};

} // namespace

std::unique_ptr<function_pass> create_lsr() {
    return std::make_unique<lsr>();
}

} // namespace alpine::opt
