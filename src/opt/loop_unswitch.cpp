// Loop unswitching: a loop that branches on a condition the loop does not change is copied,
// and the preheader picks the copy for the condition's value. In each copy the condition is
// a constant, so SCCP and CFG simplification delete the branch and the code it skips.
//
// Copying grows the code, so only small loops are unswitched, a few per function. Values of
// the loop used after it are first routed through parameters of the exit blocks
// (loop-closed SSA), so that both copies can pass them.

#include "loop_utils.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <string>
#include <unordered_map>
#include <unordered_set>

namespace alpine::opt {

namespace {

/// Loops with more instructions than this are not copied.
constexpr usize max_loop_size = 64;
/// At most this many loops are unswitched in one function.
constexpr usize max_unswitches = 4;

class loop_unswitch final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "loop-unswitch"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        bool changed = detail::canonicalize_loops(f);
        for (usize count = 0; count < max_unswitches; ++count) {
            lil::dominator_tree dom(f);
            loop_info loops(f, dom);
            bool done = false;
            for (loop* l : loops.innermost_first()) {
                if (unswitch(*l, dom)) {
                    done = true;
                    break;
                }
            }
            if (!done) {
                break;
            }
            changed = true;
            detail::canonicalize_loops(f);
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    static bool unswitch(const loop& l, const lil::dominator_tree& dom) {
        lil::basic_block* pre = l.preheader();
        if (pre == nullptr || pre->terminator()->op() != lil::opcode::jmp) {
            return false;
        }
        usize size = 0;
        lil::value* condition = nullptr;
        for (lil::basic_block* b : l.blocks()) {
            for (const lil::instruction& i : b->instructions()) {
                ++size;
                if (i.op() == lil::opcode::alloca) {
                    return false;
                }
            }
            const lil::instruction* t = b->terminator();
            lil::value* c = t->op() == lil::opcode::br ? t->operand(0) : nullptr;
            if (condition == nullptr && c != nullptr && !c->is_constant() &&
                !detail::defined_in(c, l) && t->target(0) != t->target(1)) {
                condition = c;
            }
        }
        if (condition == nullptr || size > max_loop_size || !detail::form_lcssa(l, dom)) {
            return false;
        }

        lil::function& f = *pre->parent();
        lil::module& m = *f.parent();
        std::unordered_map<const lil::basic_block*, lil::basic_block*> blocks;
        std::unordered_map<const lil::value*, lil::value*> values;
        for (lil::basic_block* b : l.blocks()) {
            lil::basic_block* copy = f.create_block(std::string(b->name()) + ".unswitched");
            blocks[b] = copy;
            for (lil::block_param* p : b->params()) {
                values[p] = copy->add_param(p->ty(), p->name());
            }
        }
        auto map_value = [&](lil::value* v) {
            auto it = values.find(v);
            return it == values.end() ? v : it->second;
        };
        auto map_block = [&](lil::basic_block* b) {
            auto it = blocks.find(b);
            return it == blocks.end() ? b : it->second;
        };
        lil::builder bld(m);
        // Blocks in reverse post-order, so definitions are copied before their uses.
        for (lil::basic_block* b : l.blocks()) {
            bld.set_insert_point(blocks[b]);
            for (lil::instruction& i : b->instructions()) {
                values[&i] = bld.clone(i, map_value, map_block);
            }
        }
        // In the original the condition is true, in the copy false.
        std::unordered_set<const lil::basic_block*> copies;
        for (const auto& [original, copy] : blocks) {
            copies.insert(copy);
        }
        std::vector<lil::use*> uses;
        for (lil::use* u = condition->first_use(); u != nullptr; u = u->next_use()) {
            uses.push_back(u);
        }
        for (lil::use* u : uses) {
            lil::basic_block* user = u->user()->parent();
            if (l.contains(user)) {
                u->set(m.get_bool(true));
            } else if (copies.contains(user)) {
                u->set(m.get_bool(false));
            }
        }
        lil::instruction* jump = pre->terminator();
        std::vector<lil::value*> args;
        for (const lil::use& u : jump->operands()) {
            args.push_back(u.get());
        }
        bld.set_insert_point(jump);
        bld.set_location(jump->location());
        bld.br(condition, {l.header(), args}, {blocks[l.header()], args});
        jump->erase_from_parent();
        return true;
    }
};

} // namespace

std::unique_ptr<function_pass> create_loop_unswitch() {
    return std::make_unique<loop_unswitch>();
}

} // namespace alpine::opt
