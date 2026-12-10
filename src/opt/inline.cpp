// The inliner: calls to function definitions are replaced by a copy of the body when the
// callee is cheap enough.
//
// Functions are visited callees first (a post-order of the call graph), so a callee's own
// calls are already inlined when it is measured. Direct recursion and `noinline` functions are
// never inlined, and call
// sites created by inlining are not inlined again in the same run, so the pass always ends.
// Internal functions left without uses are deleted.
//
// Without the cost model (O1, and the "inline" pass), a callee is inlined when it has at most
// `threshold` instructions. With it, a call's cost is the callee's size (allocas and jumps are
// free, calls count three) minus what inlining saves at that call: the call itself and its
// arguments, and, for each argument that is a constant, its uses in the callee, more for the
// compares and branches it decides. An internal callee whose only use is this call is
// deleted afterwards, so it is measured against the larger `single_call_threshold`. Callers
// stop growing at `max_caller_size` instructions.
//
// A callee that returns an aggregate (which a block parameter cannot hold) returns through a
// stack slot in the caller: each `ret v` stores v there, and the continuation loads it.

#include "call_graph.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

using detail::direct_callee;

usize instruction_count(const lil::function& f) {
    usize n = 0;
    for (const lil::basic_block& b : f.blocks()) {
        n += b.instructions().size();
    }
    return n;
}

/// The size of f for the cost model.
usize weighted_size(const lil::function& f) {
    usize n = 0;
    for (const lil::basic_block& b : f.blocks()) {
        for (const lil::instruction& i : b.instructions()) {
            switch (i.op()) {
            case lil::opcode::alloca:
            case lil::opcode::jmp:
                break;
            case lil::opcode::call:
                n += 3;
                break;
            default:
                n += 1;
                break;
            }
        }
    }
    return n;
}

/// Whether v decides a branch: it is a branch condition, or a compare that is one.
bool decides_branch(const lil::value* v) {
    for (const lil::use* u = v->first_use(); u != nullptr; u = u->next_use()) {
        const lil::instruction* user = u->user();
        if (user->op() == lil::opcode::br || user->op() == lil::opcode::switch_) {
            return true;
        }
        if (lil::category(user->op()) == lil::opcode_category::int_compare &&
            decides_branch(user)) {
            return true;
        }
    }
    return false;
}

/// What inlining the call saves besides the callee's size.
usize savings(const lil::instruction& call, const lil::function& callee) {
    usize saved = 3 + call.call_arg_count();
    for (usize a = 0; a < call.call_arg_count(); ++a) {
        const lil::value* v = call.call_arg(a);
        if (!v->is_constant()) {
            continue;
        }
        const lil::argument* param = callee.arg(a);
        saved += param->use_count();
        if (decides_branch(param)) {
            saved += 4;
        }
    }
    return saved;
}

class inliner final : public module_pass {
public:
    explicit inliner(inline_params params) : params_(params) {}

    [[nodiscard]] std::string_view name() const override {
        return params_.cost_model ? "inline-cost" : "inline";
    }

    preserved_analyses run(lil::module& m, analysis_manager& am) override {
        m_ = &m;
        std::unordered_set<const lil::value*> refs = detail::referenced_by_initializers(m);
        for (lil::function* f : post_order(m)) {
            if (f->is_declaration()) {
                continue;
            }
            std::vector<lil::instruction*> calls;
            for (lil::basic_block& b : f->blocks()) {
                for (lil::instruction& i : b.instructions()) {
                    if (i.op() == lil::opcode::call) {
                        calls.push_back(&i);
                    }
                }
            }
            bool changed_here = false;
            usize size = instruction_count(*f);
            for (lil::instruction* call : calls) {
                lil::function* callee = direct_callee(*call);
                if (callee == nullptr || callee == f || callee->is_noinline() ||
                    !worth_it(*call, *callee, size, refs)) {
                    continue;
                }
                size += instruction_count(*callee);
                inline_call(*f, *call, *callee);
                changed_here = true;
            }
            if (changed_here) {
                am.invalidate(*f, preserved_analyses::none());
            }
        }
        // Internal functions that are no longer called or referenced. Global initializers
        // refer to functions without being uses.
        std::vector<lil::function*> unused;
        for (lil::function* f : m.functions()) {
            if (f->linkage() == lil::linkage::internal && !f->is_declaration() && !f->has_uses() &&
                !refs.contains(f)) {
                unused.push_back(f);
            }
        }
        for (lil::function* f : unused) {
            am.invalidate(*f, preserved_analyses::none());
            m.erase_function(f);
        }
        // The analyses of every changed function were invalidated above.
        return preserved_analyses::all();
    }

private:
    inline_params params_;
    lil::module* m_ = nullptr;

    bool worth_it(const lil::instruction& call, const lil::function& callee, usize caller_size,
                  const std::unordered_set<const lil::value*>& refs) const {
        if (!params_.cost_model) {
            return callee.return_type()->is_void() || callee.return_type()->is_first_class()
                       ? instruction_count(callee) <= params_.threshold
                       : false;
        }
        usize size = weighted_size(callee);
        if (caller_size + instruction_count(callee) > params_.max_caller_size) {
            return false;
        }
        usize saved = savings(call, callee);
        usize cost = size > saved ? size - saved : 0;
        bool single = callee.use_count() == 1 && detail::all_calls_known(callee, refs);
        return cost <= std::max(params_.threshold, single ? params_.single_call_threshold : 0);
    }

    /// Function definitions, callees before callers (cycles are broken arbitrarily).
    static std::vector<lil::function*> post_order(lil::module& m) {
        std::vector<lil::function*> order;
        std::unordered_set<lil::function*> seen;
        struct frame {
            lil::function* f;
            std::vector<lil::function*> callees;
            usize next = 0;
        };
        for (lil::function* root : m.functions()) {
            if (!seen.insert(root).second) {
                continue;
            }
            std::vector<frame> stack;
            stack.push_back({root, callees_of(*root)});
            while (!stack.empty()) {
                frame& top = stack.back();
                if (top.next < top.callees.size()) {
                    lil::function* c = top.callees[top.next++];
                    if (seen.insert(c).second) {
                        stack.push_back({c, callees_of(*c)});
                    }
                    continue;
                }
                order.push_back(top.f);
                stack.pop_back();
            }
        }
        return order;
    }

    static std::vector<lil::function*> callees_of(lil::function& f) {
        std::vector<lil::function*> callees;
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& i : b.instructions()) {
                if (i.op() == lil::opcode::call) {
                    if (lil::function* c = direct_callee(i)) {
                        callees.push_back(c);
                    }
                }
            }
        }
        return callees;
    }

    /// Replaces call (in caller) with a copy of callee's body:
    ///
    ///   before:  ... %r = call @g(args) ...rest
    ///   after:   ... jmp g.entry          g's blocks, with `ret v` as `jmp after(v)`
    ///            after(%r'): ...rest
    ///
    /// Allocas from the callee's entry block move to the caller's entry block, so they are
    /// allocated once and mem2reg can promote them.
    void inline_call(lil::function& caller, lil::instruction& call, lil::function& callee) {
        lil::basic_block* before = call.parent();
        std::string prefix = std::string(callee.name()) + ".";
        lil::basic_block* after = caller.create_block(prefix + "ret");
        after->set_location(call.location());
        // Everything after the call moves to the continuation block.
        if (lil::instruction* next = next_of(call)) {
            before->move_tail_to(next, *after);
        }
        lil::value* result = nullptr;
        // An aggregate result goes through a slot in the caller's entry block.
        lil::value* slot = nullptr;
        lil::builder b(*m_);
        const lil::type* rt = callee.return_type();
        if (!rt->is_void() && rt->is_first_class()) {
            result = after->add_param(rt, call.name());
        } else if (!rt->is_void()) {
            b.set_insert_point(caller.entry()->instructions().front());
            b.set_location(call.location());
            slot = b.alloca_(rt, 0, prefix + "result");
        }

        std::unordered_map<const lil::value*, lil::value*> values;
        for (usize a = 0; a < callee.args().size(); ++a) {
            values.emplace(callee.arg(a), call.call_arg(a));
        }
        std::unordered_map<const lil::basic_block*, lil::basic_block*> blocks;
        for (lil::basic_block& block : callee.blocks()) {
            lil::basic_block* copy = caller.create_block(prefix + std::string(block.name()));
            copy->set_location(block.location());
            for (lil::block_param* p : block.params()) {
                values.emplace(p, copy->add_param(p->ty(), p->name()));
            }
            blocks.emplace(&block, copy);
        }
        // Copies are made block by block, so an operand may not have its copy yet: operands
        // are mapped once everything is copied.
        std::vector<std::pair<lil::instruction*, const lil::instruction*>> copies;
        lil::instruction* hoist_point = caller.entry()->instructions().front();
        for (lil::basic_block& block : callee.blocks()) {
            lil::basic_block* copy = blocks.at(&block);
            for (lil::instruction& i : block.instructions()) {
                if (i.op() == lil::opcode::ret) {
                    b.set_insert_point(copy);
                    b.set_location(i.location());
                    std::vector<lil::value*> args;
                    if (slot != nullptr) {
                        lil::instruction* st = b.store(i.operand(0), slot);
                        copies.emplace_back(st, nullptr);
                    } else if (i.operand_count() > 0) {
                        args.push_back(i.operand(0));
                    }
                    lil::instruction* j = b.jmp({after, args});
                    copies.emplace_back(j, &i);
                    continue;
                }
                bool hoist = i.op() == lil::opcode::alloca && &block == callee.entry();
                if (hoist) {
                    b.set_insert_point(hoist_point);
                } else {
                    b.set_insert_point(copy);
                }
                lil::instruction* c = b.clone(
                    i, [](lil::value* v) { return v; },
                    [&](lil::basic_block* t) { return blocks.at(t); });
                values.emplace(&i, c);
                copies.emplace_back(c, &i);
            }
        }
        // Map operands (now that every value has its copy).
        for (auto& [copy, original] : copies) {
            for (usize n = 0; n < copy->operand_count(); ++n) {
                lil::value* v = copy->operand(n);
                if (v == nullptr) {
                    continue;
                }
                if (auto it = values.find(v); it != values.end()) {
                    copy->set_operand(n, it->second);
                }
            }
        }
        // Into the copy, and the result out of it.
        b.set_insert_point(before);
        b.set_location(call.location());
        b.jmp({blocks.at(callee.entry()), {}});
        if (slot != nullptr) {
            if (after->instructions().empty()) {
                b.set_insert_point(after);
            } else {
                b.set_insert_point(after->instructions().front());
            }
            b.set_location(call.location());
            result = b.load(rt, slot);
        }
        if (result != nullptr) {
            call.replace_all_uses_with(result);
        }
        call.erase_from_parent();
    }

    static lil::instruction* next_of(lil::instruction& i) {
        lil::basic_block* b = i.parent();
        bool found = false;
        for (lil::instruction& x : b->instructions()) {
            if (found) {
                return &x;
            }
            found = &x == &i;
        }
        return nullptr;
    }
};

} // namespace

std::unique_ptr<module_pass> create_inliner(inline_params params) {
    return std::make_unique<inliner>(params);
}

} // namespace alpine::opt
