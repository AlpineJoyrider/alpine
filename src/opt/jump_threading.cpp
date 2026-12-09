// Jump threading: when a block's branch condition is known on an edge into the block, that
// edge goes to a copy of the block that jumps straight to the right successor. The typical
// case is a block that joins two paths and branches on a value one of them passes as a
// constant, such as the flag of a short-circuit `&&` or `||`, or a loop exit test after a
// path that already decided it.
//
// The block is copied once per threaded edge, so it must be small and free of side effects,
// and none of its values may be used outside it (its copies would not dominate those uses).

#include "edges.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/lil/dominators.hpp"
#include "alpine/opt/fold.hpp"
#include "alpine/opt/passes.hpp"

#include <algorithm>
#include <string>
#include <unordered_map>

namespace alpine::opt {

namespace {

/// Blocks with more instructions than this (besides the branch) are not copied.
constexpr usize max_block_size = 6;

class jump_threading final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "jump-threading"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        bool changed = false;
        std::vector<lil::basic_block*> blocks;
        for (lil::basic_block& b : f.blocks()) {
            blocks.push_back(&b);
        }
        for (lil::basic_block* b : blocks) {
            changed |= thread(f, b);
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    static bool thread(lil::function& f, lil::basic_block* b) {
        lil::instruction* term = b->terminator();
        if (b == f.entry() || term == nullptr || term->op() != lil::opcode::br ||
            term->target(0) == b || term->target(1) == b) {
            return false;
        }
        usize size = 0;
        for (lil::instruction& i : b->instructions()) {
            if (&i == term) {
                break;
            }
            if (has_side_effects(i) || i.op() == lil::opcode::load ||
                i.op() == lil::opcode::alloca || ++size > max_block_size) {
                return false;
            }
        }
        // Values of the block used outside it.
        auto used_outside = [&](const lil::value* v) {
            for (const lil::use* u = v->first_use(); u != nullptr; u = u->next_use()) {
                if (u->user()->parent() != b) {
                    return true;
                }
            }
            return false;
        };
        for (const lil::block_param* p : b->params()) {
            if (used_outside(p)) {
                return false;
            }
        }
        for (const lil::instruction& i : b->instructions()) {
            if (used_outside(&i)) {
                return false;
            }
        }

        lil::module& m = *f.parent();
        bool changed = false;
        auto preds = lil::predecessors(f);
        std::vector<lil::basic_block*> distinct;
        for (lil::basic_block* p : preds[b]) {
            if (std::find(distinct.begin(), distinct.end(), p) == distinct.end()) {
                distinct.push_back(p);
            }
        }
        for (lil::basic_block* p : distinct) {
            std::vector<detail::edge> edges = detail::edges_of(*p->terminator());
            bool threaded = false;
            for (detail::edge& e : edges) {
                if (e.block != b) {
                    continue;
                }
                // Evaluate the block with this edge's arguments.
                std::unordered_map<const lil::value*, lil::value*> known;
                for (usize n = 0; n < e.args.size(); ++n) {
                    known[b->param(n)] = e.args[n];
                }
                auto value_of = [&](lil::value* v) {
                    auto it = known.find(v);
                    return it == known.end() ? v : it->second;
                };
                for (lil::instruction& i : b->instructions()) {
                    if (&i == term) {
                        break;
                    }
                    std::vector<lil::value*> ops;
                    for (const lil::use& u : i.operands()) {
                        ops.push_back(value_of(u.get()));
                    }
                    if (lil::value* c = fold(i, ops, m)) {
                        known[&i] = c;
                    }
                }
                lil::value* c = value_of(term->operand(0));
                if (c->kind() != lil::value_kind::constant_int) {
                    continue; // unknown, or poison: branching on poison is undefined
                }
                usize taken = static_cast<const lil::constant_int*>(c)->get().is_zero() ? 1 : 0;
                // A copy of the block for this edge, ending in a jump to the successor.
                lil::basic_block* copy = f.create_block(std::string(b->name()) + ".thread");
                f.blocks().remove(copy);
                f.blocks().insert_before(b, copy);
                std::unordered_map<const lil::value*, lil::value*> map;
                for (usize n = 0; n < e.args.size(); ++n) {
                    map[b->param(n)] = e.args[n];
                }
                auto mapped = [&](lil::value* v) {
                    auto it = map.find(v);
                    return it == map.end() ? v : it->second;
                };
                lil::builder bld(m);
                bld.set_insert_point(copy);
                for (lil::instruction& i : b->instructions()) {
                    if (&i == term) {
                        break;
                    }
                    map[&i] = bld.clone(i, mapped, [](lil::basic_block* x) { return x; });
                }
                std::vector<lil::value*> args;
                for (const lil::use& u : term->target_args(taken)) {
                    args.push_back(mapped(u.get()));
                }
                bld.set_location(term->location());
                bld.jmp({term->target(taken), args});
                e.block = copy;
                e.args.clear();
                threaded = true;
            }
            if (threaded) {
                detail::replace_terminator(p->terminator(), edges);
                changed = true;
            }
        }
        return changed;
    }
};

} // namespace

std::unique_ptr<function_pass> create_jump_threading() {
    return std::make_unique<jump_threading>();
}

} // namespace alpine::opt
