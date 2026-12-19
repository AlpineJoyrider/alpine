// Builds a HIL syntax tree in C++ instead of writing HIL text, then checks, prints, lowers and
// interprets it. A frontend that already has its own AST can generate this tree directly and
// still get HIL's type checking and lowering. See docs/api.md.
//
//     build_hil
//
// The tree is the program:
//
//     export i32 clamp_add(i32 a, i32 b, i32 limit) {
//         i32 sum = a +% b;
//         if (sum > limit) {
//             return limit;
//         }
//         return sum;
//     }

#include "alpine/context.hpp"
#include "alpine/hil/ast.hpp"
#include "alpine/hil/checker.hpp"
#include "alpine/hil/lower.hpp"
#include "alpine/hil/printer.hpp"
#include "alpine/lil/interpreter.hpp"
#include "alpine/lil/printer.hpp"
#include "alpine/lil/verifier.hpp"

#include <cstdio>

namespace {

using namespace alpine;

/// A named type such as i32. Every node is allocated in the module's arena with make().
hil::type_expr* named_type(hil::module& m, std::string_view name) {
    auto* t = m.make<hil::type_expr>();
    t->kind = hil::type_expr_kind::named;
    t->name = m.intern(name);
    return t;
}

hil::expr* name(hil::module& m, std::string_view n) {
    return m.make<hil::name_expr>(source_location{}, m.intern(n));
}

hil::variable_decl* param(hil::module& m, std::string_view n, std::string_view type) {
    auto* p = m.make<hil::variable_decl>(source_location{}, m.intern(n), hil::variable_kind::param);
    p->type_syntax = named_type(m, type);
    return p;
}

void build(hil::module& m) {
    source_location none; // no source text: diagnostics print without a position
    auto* f = m.make<hil::function_decl>(none, m.intern("clamp_add"));
    f->is_export = true;
    f->return_syntax = named_type(m, "i32");
    f->params = {param(m, "a", "i32"), param(m, "b", "i32"), param(m, "limit", "i32")};

    // i32 sum = a +% b;
    auto* sum = m.make<hil::variable_decl>(none, m.intern("sum"), hil::variable_kind::local);
    sum->type_syntax = named_type(m, "i32");
    sum->init =
        m.make<hil::binary_expr>(none, hil::binary_op::add_wrap, name(m, "a"), name(m, "b"));

    // if (sum > limit) { return limit; }
    auto* then_block = m.make<hil::block_stmt>(none);
    then_block->stmts.push_back(m.make<hil::return_stmt>(none, name(m, "limit")));
    auto* test =
        m.make<hil::binary_expr>(none, hil::binary_op::gt, name(m, "sum"), name(m, "limit"));

    f->body = m.make<hil::block_stmt>(none);
    f->body->stmts = {
        m.make<hil::declaration_stmt>(none, sum),
        m.make<hil::if_stmt>(none, test, then_block, nullptr),
        m.make<hil::return_stmt>(none, name(m, "sum")),
    };
    m.decls.push_back(f);
}

} // namespace

int main() {
    hil::module tree("clamp", *triple::parse("x86_64-linux"));
    build(tree);

    // The checker resolves names and types and fills in the tree's checker fields.
    diagnostic_engine diags;
    if (!hil::check(tree, diags)) {
        std::fputs(diags.render().c_str(), stderr);
        return 1;
    }
    std::fputs(hil::print(tree).c_str(), stdout);

    context ctx;
    std::unique_ptr<lil::module> m = hil::lower(tree, ctx);
    if (!lil::verify(*m, diags)) {
        std::fputs(diags.render().c_str(), stderr);
        return 1;
    }
    std::fputs(lil::print(*m).c_str(), stdout);

    lil::interpreter interp(*m);
    lil::rt_value args[] = {lil::rt_value::of(apint(32, 30)), lil::rt_value::of(apint(32, 20)),
                            lil::rt_value::of(apint(32, 42))};
    auto result = interp.call(*m->find_function("clamp_add"), args);
    if (!result) {
        std::fprintf(stderr, "runtime error: %s\n", result.error().c_str());
        return 1;
    }
    std::printf("clamp_add(30, 20, 42) = %s\n", result->bits.to_string(10, true).c_str());
    return result->bits.low_u64() == 42 ? 0 : 1;
}
