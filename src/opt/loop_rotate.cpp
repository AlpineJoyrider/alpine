// Loop rotation: turns a loop that tests its condition at the top into one that tests it at
// the bottom, guarded by a copy of the test in front of the loop:
//
//     pre: jmp head(init)                pre:   <head's code>(init); br c, body(..), exit(..)
//     head(x): <code>; br c, body, exit  body(..): ...
//     body: ...; jmp latch               latch: ...; <head's code>(next); br c, body(..), exit(..)
//     latch: ...; jmp head(next)
//
// Each iteration then runs one branch instead of two, and the first block of the loop runs
// whenever the loop is entered, so LICM can move its loads out. The header's code is copied
// twice, so it must be small and free of side effects (loads are fine: each copy runs exactly
// where the original would have). Values the header defines become
// parameters of the body and of the exit, which each of the two copies passes.

#include "edges.hpp"
#include "loop_utils.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <unordered_map>

namespace alpine::opt {

namespace {

/// Headers with more instructions than this are not copied.
constexpr usize max_header_size = 16;

class loop_rotate final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "loop-rotate"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        done_.clear();
        bool changed = detail::canonicalize_loops(f);
        // Each rotation changes the CFG, so the loop nest is computed again after each one.
        for (usize round = 0; round < 10000; ++round) {
            lil::dominator_tree dom(f);
            loop_info loops(f, dom);
            bool rotated = false;
            for (loop* l : loops.innermost_first()) {
                if (rotate(*l, dom)) {
                    rotated = true;
                    break;
                }
            }
            if (!rotated) {
                break;
            }
            changed = true;
            detail::canonicalize_loops(f);
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    /// Headers already rotated, so a rotated loop whose new header also tests at the top is
    /// not rotated forever.
    std::unordered_map<const lil::basic_block*, bool> done_;

    bool rotate(const loop& l, const lil::dominator_tree& dom) {
        lil::basic_block* head = l.header();
        lil::basic_block* pre = l.preheader();
        if (pre == nullptr || l.latches().size() != 1 || done_[head]) {
            return false;
        }
        lil::basic_block* latch = l.latches()[0];
        lil::instruction* back = latch->terminator();
        lil::instruction* test = head->terminator();
        if (latch == head || back->op() != lil::opcode::jmp || test->op() != lil::opcode::br ||
            pre->terminator()->op() != lil::opcode::jmp) {
            return false;
        }
        // One target stays in the loop, the other leaves it.
        lil::basic_block* body = test->target(0);
        lil::basic_block* exit = test->target(1);
        if (!l.contains(body)) {
            std::swap(body, exit);
        }
        if (!l.contains(body) || l.contains(exit) || body == head || exit == head) {
            return false;
        }
        auto preds = lil::predecessors(*head->parent());
        if (preds[body].size() != 1) {
            return false;
        }
        usize size = 0;
        for (const lil::instruction& i : head->instructions()) {
            if (&i != test && (has_side_effects(i) || i.op() == lil::opcode::alloca)) {
                return false;
            }
            ++size;
        }
        if (size > max_header_size) {
            return false;
        }

        // The header's values that are used outside it: each use must be under the body or
        // under the exit, which then receive the value as a parameter.
        std::vector<lil::value*> values(head->params().begin(), head->params().end());
        for (lil::instruction& i : head->instructions()) {
            if (&i != test) {
                values.push_back(&i);
            }
        }
        struct routed {
            lil::value* value;
            bool to_body = false;
            bool to_exit = false;
        };
        std::vector<routed> routes;
        for (lil::value* v : values) {
            routed r{v};
            for (lil::use* u = v->first_use(); u != nullptr; u = u->next_use()) {
                lil::basic_block* user = u->user()->parent();
                if (user == head) {
                    continue;
                }
                if (dom.dominates(body, user)) {
                    r.to_body = true;
                } else if (dom.dominates(exit, user)) {
                    r.to_exit = true;
                } else {
                    return false;
                }
            }
            if (r.to_exit && preds[exit].size() != 1) {
                return false; // the exit's other predecessors could not pass the value
            }
            routes.push_back(r);
        }

        // New parameters, appended after the existing ones.
        std::unordered_map<lil::value*, lil::block_param*> body_param;
        std::unordered_map<lil::value*, lil::block_param*> exit_param;
        for (const routed& r : routes) {
            if (r.to_body) {
                body_param[r.value] = body->add_param(r.value->ty(), r.value->name());
            }
            if (r.to_exit) {
                exit_param[r.value] = exit->add_param(r.value->ty(), r.value->name());
            }
        }
        for (const routed& r : routes) {
            std::vector<lil::use*> uses;
            for (lil::use* u = r.value->first_use(); u != nullptr; u = u->next_use()) {
                uses.push_back(u);
            }
            for (lil::use* u : uses) {
                lil::basic_block* user = u->user()->parent();
                if (user == head) {
                    continue;
                }
                u->set(dom.dominates(body, user) ? body_param[r.value] : exit_param[r.value]);
            }
        }

        // The header's code, with its parameters bound to the arguments of the jump that
        // replaces it, at the end of the preheader and of the latch.
        for (lil::basic_block* from : {pre, latch}) {
            lil::instruction* jump = from->terminator();
            std::unordered_map<const lil::value*, lil::value*> map;
            for (usize n = 0; n < head->params().size(); ++n) {
                map[head->param(n)] = jump->operand(n);
            }
            auto mapped = [&](lil::value* v) {
                auto it = map.find(v);
                return it == map.end() ? v : it->second;
            };
            lil::builder b(*head->parent()->parent());
            b.set_insert_point(jump);
            for (lil::instruction& i : head->instructions()) {
                if (&i == test) {
                    break;
                }
                map[&i] = b.clone(i, mapped, [](lil::basic_block* x) { return x; });
            }
            std::vector<detail::edge> edges = detail::edges_of(*test);
            for (detail::edge& e : edges) {
                for (lil::value*& a : e.args) {
                    a = mapped(a);
                }
                for (const routed& r : routes) {
                    if (e.block == body && r.to_body) {
                        e.args.push_back(mapped(r.value));
                    }
                    if (e.block == exit && r.to_exit) {
                        e.args.push_back(mapped(r.value));
                    }
                }
            }
            b.set_location(test->location());
            lil::instruction* br = b.br(mapped(test->operand(0)), {edges[0].block, edges[0].args},
                                        {edges[1].block, edges[1].args});
            br->set_location(test->location());
            jump->erase_from_parent();
        }
        detail::delete_block(head);
        done_[body] = true;
        return true;
    }
};

} // namespace

std::unique_ptr<function_pass> create_loop_rotate() {
    return std::make_unique<loop_rotate>();
}

} // namespace alpine::opt
