// Parses LIL text, adds a pass of its own to a textual pipeline, and runs the result in the
// interpreter with an external function supplied from C++. See docs/api.md.
//
//     custom_pass

#include "alpine/context.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/interpreter.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/printer.hpp"
#include "alpine/lil/verifier.hpp"
#include "alpine/opt/passes.hpp"

#include <cstdio>
#include <string>

namespace {

using namespace alpine;

constexpr const char* source = R"(
extern func @report(i64) -> i64

func @scale(i64 %x) -> i64 {
entry:
    %a = mul i64 %x, 8
    %b = add i64 %a, 0
    ret %b
}

export func @main(i64 %n) -> i64 {
entry:
    %s = call i64 @scale(i64 %n)
    %r = call i64 @report(i64 %s)
    ret %r
}
)";

/// A function pass that turns `mul x, 2^k` into `shl x, k`. (instcombine already does this; it
/// stands in for a frontend's own rewrite.)
class mul_to_shift final : public opt::function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "mul-to-shift"; }

    opt::preserved_analyses run(lil::function& f, opt::analysis_manager& am) override {
        // Analyses come from the manager, cached until a pass invalidates them.
        const lil::dominator_tree& dom = am.get<opt::dominators>(f);
        (void)dom;

        bool changed = false;
        lil::module& m = *f.parent();
        for (lil::basic_block& block : f.blocks()) {
            for (lil::instruction& i : block.instructions()) {
                if (i.op() != lil::opcode::mul || i.flags() != 0 ||
                    i.operand(1)->kind() != lil::value_kind::constant_int) {
                    continue;
                }
                const apint& c = static_cast<const lil::constant_int*>(i.operand(1))->get();
                if (!c.is_power_of_two()) {
                    continue;
                }
                // Build the replacement just before i, then point every use of i at it.
                lil::builder b(m);
                b.set_insert_point(&i);
                lil::value* amount = b.int_const(i.ty(), c.count_trailing_zeros());
                lil::instruction* shift = b.binary(lil::opcode::shl, i.operand(0), amount);
                i.replace_all_uses_with(shift);
                changed = true;
                // i is now dead; the dce pass later in the pipeline deletes it.
            }
        }
        // Instructions changed but no block or edge did: CFG analyses stay valid.
        return changed ? opt::preserved_analyses::none().preserve_cfg()
                       : opt::preserved_analyses::all();
    }
};

} // namespace

int main() {
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer("demo.lil", source);
    std::unique_ptr<lil::module> m = lil::parse(ctx, sources, file, diags);
    if (m == nullptr || !lil::verify(*m, diags)) {
        std::fputs(diags.render().c_str(), stderr);
        return 1;
    }

    // Our pass first, then a textual pipeline: here only the passes we want, by name.
    opt::pass_manager passes;
    passes.add(std::make_unique<mul_to_shift>());
    auto rest = opt::parse_pipeline("instcombine,dce");
    if (!rest) {
        std::fprintf(stderr, "%s\n", rest.error().c_str());
        return 1;
    }
    passes.set_verify_each(true); // name the pass that breaks the module, if one does
    if (auto r = passes.run(*m); !r) {
        std::fprintf(stderr, "%s\n", r.error().c_str());
        return 1;
    }
    if (auto r = rest->run(*m); !r) {
        std::fprintf(stderr, "%s\n", r.error().c_str());
        return 1;
    }
    std::fputs(lil::print(*m).c_str(), stdout);

    // Run @main(5). @report is supplied by the host program.
    lil::interpreter interp(*m);
    interp.register_external(
        "report",
        [](lil::interpreter&,
           std::span<const lil::rt_value> args) -> std::expected<lil::rt_value, std::string> {
            std::printf("report(%s)\n", args[0].bits.to_string(10, true).c_str());
            return args[0];
        });
    lil::rt_value n = lil::rt_value::of(apint(64, 5));
    auto result = interp.call(*m->find_function("main"), std::span(&n, 1));
    if (!result) {
        std::fprintf(stderr, "runtime error: %s\n", result.error().c_str());
        return 1;
    }
    return result->bits.low_u64() == 40 ? 0 : 1;
}
