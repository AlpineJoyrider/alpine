// Dead argument elimination, for functions whose every call is visible (internal, address
// never taken): parameters the body never uses are removed from the function and from its
// calls, and a result no call uses is dropped (the function returns void). The arguments the
// calls passed, and the values the function returned, are then often dead too.

#include "call_graph.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

class deadargelim final : public module_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "deadargelim"; }

    preserved_analyses run(lil::module& m, analysis_manager& am) override {
        std::unordered_set<const lil::value*> refs = detail::referenced_by_initializers(m);
        for (lil::function* f : m.functions()) {
            if (detail::all_calls_known(*f, refs) && !f->signature()->is_variadic()) {
                simplify(m, *f, am);
            }
        }
        // The analyses of every changed function were invalidated.
        return preserved_analyses::all();
    }

private:
    static void simplify(lil::module& m, lil::function& f, analysis_manager& am) {
        std::vector<lil::instruction*> calls = detail::calls_of(f);
        std::vector<usize> keep;
        std::vector<const lil::type*> params;
        for (lil::argument* a : f.args()) {
            if (a->has_uses()) {
                keep.push_back(a->index());
                params.push_back(a->ty());
            }
        }
        bool drop_result = !f.return_type()->is_void();
        for (lil::instruction* call : calls) {
            drop_result = drop_result && !call->has_uses();
        }
        if (keep.size() == f.args().size() && !drop_result) {
            return;
        }
        const lil::type* ret = drop_result ? m.types().void_type() : f.return_type();
        f.change_signature(m.types().function(ret, params), keep);
        lil::builder b(m);
        if (drop_result) {
            for (lil::basic_block& block : f.blocks()) {
                lil::instruction* term = block.terminator();
                if (term != nullptr && term->op() == lil::opcode::ret) {
                    b.set_insert_point(term);
                    b.set_location(term->location());
                    b.ret();
                    term->erase_from_parent();
                }
            }
        }
        am.invalidate(f, preserved_analyses::none().preserve_cfg());
        for (lil::instruction* call : calls) {
            std::vector<lil::value*> args;
            for (usize k : keep) {
                args.push_back(call->call_arg(k));
            }
            b.set_insert_point(call);
            b.set_location(call->location());
            lil::instruction* replacement =
                b.call(f.signature(), &f, args, call->flags(), drop_result ? "" : call->name());
            if (!drop_result) {
                call->replace_all_uses_with(replacement);
            }
            call->erase_from_parent();
            am.invalidate(*replacement->parent()->parent(),
                          preserved_analyses::none().preserve_cfg());
        }
    }
};

} // namespace

std::unique_ptr<module_pass> create_deadargelim() {
    return std::make_unique<deadargelim>();
}

} // namespace alpine::opt
