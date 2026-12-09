// A small inliner: calls to small function definitions are replaced by a copy of the body.
//
// Functions are visited callees first (a post-order of the call graph), so a callee's own
// small calls are already inlined when it is measured. Direct recursion is never inlined, and
// call sites created by inlining are not inlined again in the same run, so the pass always
// ends. Internal functions left without uses are deleted.

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

lil::function* direct_callee(const lil::instruction& call) {
    lil::value* callee = call.callee();
    if (callee->kind() != lil::value_kind::function) {
        return nullptr;
    }
    auto* f = static_cast<lil::function*>(callee);
    // The call site must match the definition exactly (not a variadic or mismatched call).
    return f->is_declaration() || call.aux_type() != f->signature() ? nullptr : f;
}

/// Whether a call to f can be inlined: its result must fit in a block parameter.
bool inlinable(const lil::function& f) {
    const lil::type* r = f.return_type();
    return r->is_void() || r->is_first_class();
}

usize instruction_count(const lil::function& f) {
    usize n = 0;
    for (const lil::basic_block& b : f.blocks()) {
        n += b.instructions().size();
    }
    return n;
}

class inliner final : public module_pass {
public:
    explicit inliner(usize threshold) : threshold_(threshold) {}

    [[nodiscard]] std::string_view name() const override { return "inline"; }

    preserved_analyses run(lil::module& m, analysis_manager& am) override {
        m_ = &m;
        bool changed = false;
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
            for (lil::instruction* call : calls) {
                lil::function* callee = direct_callee(*call);
                if (callee != nullptr && callee != f && inlinable(*callee) &&
                    instruction_count(*callee) <= threshold_) {
                    inline_call(*f, *call, *callee);
                    changed_here = true;
                }
            }
            if (changed_here) {
                am.invalidate(*f, preserved_analyses::none());
                changed = true;
            }
        }
        // Internal functions that are no longer called or referenced. Global initializers
        // refer to functions without being uses.
        std::unordered_set<const lil::value*> in_initializers;
        for (lil::global_variable* g : m.globals()) {
            if (g->init().which == lil::initializer::kind::constant) {
                in_initializers.insert(g->init().constant);
            }
        }
        std::vector<lil::function*> unused;
        for (lil::function* f : m.functions()) {
            if (f->linkage() == lil::linkage::internal && !f->is_declaration() && !f->has_uses() &&
                !in_initializers.contains(f)) {
                unused.push_back(f);
            }
        }
        for (lil::function* f : unused) {
            am.invalidate(*f, preserved_analyses::none());
            m.erase_function(f);
            changed = true;
        }
        // The analyses of every changed function were invalidated above.
        (void)changed;
        return preserved_analyses::all();
    }

private:
    usize threshold_;
    lil::module* m_ = nullptr;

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
        if (!callee.return_type()->is_void()) {
            result = after->add_param(callee.return_type(), call.name());
        }

        std::unordered_map<const lil::value*, lil::value*> values;
        for (usize a = 0; a < callee.args().size(); ++a) {
            values.emplace(callee.arg(a), call.call_arg(a));
        }
        std::unordered_map<const lil::basic_block*, lil::basic_block*> blocks;
        for (lil::basic_block& b : callee.blocks()) {
            lil::basic_block* copy = caller.create_block(prefix + std::string(b.name()));
            copy->set_location(b.location());
            for (lil::block_param* p : b.params()) {
                values.emplace(p, copy->add_param(p->ty(), p->name()));
            }
            blocks.emplace(&b, copy);
        }
        // Copies are made block by block, so an operand may not have its copy yet: operands
        // are mapped once everything is copied.
        std::vector<std::pair<lil::instruction*, const lil::instruction*>> copies;
        lil::builder b(*m_);
        lil::instruction* hoist_point = caller.entry()->instructions().front();
        for (lil::basic_block& block : callee.blocks()) {
            lil::basic_block* copy = blocks.at(&block);
            for (lil::instruction& i : block.instructions()) {
                if (i.op() == lil::opcode::ret) {
                    b.set_insert_point(copy);
                    b.set_location(i.location());
                    std::vector<lil::value*> args;
                    if (i.operand_count() > 0) {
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

std::unique_ptr<module_pass> create_inliner(usize threshold) {
    return std::make_unique<inliner>(threshold);
}

} // namespace alpine::opt
