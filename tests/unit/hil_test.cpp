#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/hil/checker.hpp"
#include "alpine/hil/lower.hpp"
#include "alpine/hil/parser.hpp"
#include "alpine/hil/printer.hpp"
#include "alpine/lil/interpreter.hpp"

#include <memory>
#include <string>

using namespace alpine;

namespace {

struct parsed {
    source_manager sources;
    diagnostic_engine diags{&sources};
    std::unique_ptr<hil::module> m;
};

std::unique_ptr<parsed> parse(std::string text) {
    auto p = std::make_unique<parsed>();
    u32 file = p->sources.add_buffer("test.hil", std::move(text));
    p->m = hil::parse(p->sources, file, p->diags);
    return p;
}

const hil::function_decl* find_function(const hil::module& m, std::string_view name) {
    for (const hil::decl* d : m.decls) {
        if (d->kind == hil::decl_kind::function && d->name == name) {
            return static_cast<const hil::function_decl*>(d);
        }
    }
    return nullptr;
}

} // namespace

ALPINE_TEST(hil_types, are_unique) {
    hil::type_table t;
    CHECK(t.integer(32, true) == t.integer(32, true));
    CHECK(t.integer(32, true) != t.integer(32, false));
    CHECK(t.usize() != t.integer(64, false));
    CHECK_EQ(t.usize()->width(), u32{64});
    const hil::type* p = t.pointer(t.integer(8, false), true, true);
    CHECK(p == t.pointer(t.integer(8, false), true, true));
    CHECK_EQ(p->to_string(), std::string("?^const u8"));
    const hil::type* params[] = {t.integer(32, true), p};
    const hil::type* f = t.function(t.boolean(), params);
    CHECK(f == t.function(t.boolean(), params));
    CHECK_EQ(t.pointer(f)->to_string(), std::string("^fun(i32, ?^const u8) -> bool"));
    CHECK_EQ(t.array(t.floating(float_format::bf16), 4)->to_string(), std::string("[4]bf16"));
    hil::type_table narrow(32);
    CHECK_EQ(narrow.isize()->width(), u32{32});
}

ALPINE_TEST(hil_parser, names_and_keywords) {
    CHECK(hil::is_primitive_type_name("u1"));
    CHECK(hil::is_primitive_type_name("i65535"));
    CHECK(!hil::is_primitive_type_name("i65536"));
    CHECK(!hil::is_primitive_type_name("i0"));
    CHECK(!hil::is_primitive_type_name("i08"));
    CHECK(!hil::is_primitive_type_name("int"));
    CHECK(hil::is_primitive_type_name("bf16"));
    CHECK(hil::is_keyword("fun"));
    CHECK(hil::is_keyword("as"));
    CHECK(!hil::is_keyword("main"));
}

ALPINE_TEST(hil_parser, precedence) {
    auto p = parse("i32 f(i32 a, i32 b) { return a + b * 2 << 1 == 3 || a < b && !(b > 0); }");
    REQUIRE(p->m != nullptr);
    const hil::function_decl* f = find_function(*p->m, "f");
    REQUIRE(f != nullptr);
    const hil::expr* e = f->body->stmts[0]->as<hil::return_stmt>().value;
    // ((a + ((b * 2) << 1)) == 3) || ((a < b) && !(b > 0))
    REQUIRE(e->kind == hil::expr_kind::binary);
    CHECK(e->as<hil::binary_expr>().op == hil::binary_op::logical_or);
    const hil::expr* eq = e->as<hil::binary_expr>().lhs;
    CHECK(eq->as<hil::binary_expr>().op == hil::binary_op::eq);
    const hil::expr* sum = eq->as<hil::binary_expr>().lhs;
    CHECK(sum->as<hil::binary_expr>().op == hil::binary_op::add);
    CHECK(sum->as<hil::binary_expr>().rhs->as<hil::binary_expr>().op == hil::binary_op::shl);
    CHECK(e->as<hil::binary_expr>().rhs->as<hil::binary_expr>().op == hil::binary_op::logical_and);
}

ALPINE_TEST(hil_parser, reports_the_first_syntax_error) {
    auto p = parse("i32 f() { return 1 }");
    CHECK(p->m == nullptr);
    REQUIRE(p->diags.error_count() == 1);
    CHECK(p->diags.all()[0].message.find("expected ';'") != std::string::npos);
}

ALPINE_TEST(hil_checker, fills_in_types) {
    auto p = parse("struct P { u8 a; i64 b; }\n"
                   "i64 f(^P p, u8 x) { return p.b + (x + 1) as i64; }");
    REQUIRE(p->m != nullptr);
    REQUIRE(hil::check(*p->m, p->diags));
    const hil::function_decl* f = find_function(*p->m, "f");
    CHECK_EQ(f->ty->to_string(), std::string("fun(^P, u8) -> i64"));
    const auto& sum = f->body->stmts[0]->as<hil::return_stmt>().value->as<hil::binary_expr>();
    CHECK_EQ(sum.ty->to_string(), std::string("i64"));
    const auto& field = sum.lhs->as<hil::field_expr>();
    CHECK(field.through_pointer);
    CHECK_EQ(field.field_index, u32{1});
    const auto& cast = sum.rhs->as<hil::cast_expr>();
    // The literal 1 takes the type of x.
    CHECK_EQ(cast.operand->ty->to_string(), std::string("u8"));
    CHECK_EQ(cast.operand->as<hil::binary_expr>().rhs->ty->to_string(), std::string("u8"));
}

ALPINE_TEST(hil_checker, keeps_going_after_errors) {
    auto p = parse("void f() { i32 a = true; u8 b = 300; c = 1; }");
    REQUIRE(p->m != nullptr);
    CHECK(!hil::check(*p->m, p->diags));
    CHECK_EQ(p->diags.error_count(), usize{3});
}

ALPINE_TEST(hil_printer, round_trips) {
    std::string source = "struct S {\n    ?^S next;\n}\n\n"
                         "export i32 f(i32 a) {\n    return -(a + 1) * 2 as i32;\n}\n";
    auto p = parse(source);
    REQUIRE(p->m != nullptr);
    CHECK_EQ(hil::print(*p->m), source);
}

ALPINE_TEST(hil_lower, runs_in_the_interpreter) {
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer("gcd.hil", "export u64 gcd(u64 a, u64 b) {\n"
                                             "    while (b != 0) {\n"
                                             "        u64 t = a % b;\n"
                                             "        a = b;\n"
                                             "        b = t;\n"
                                             "    }\n"
                                             "    return a;\n"
                                             "}\n");
    auto m = hil::compile(ctx, sources, file, diags);
    REQUIRE(m != nullptr);
    lil::function* gcd = m->find_function("gcd");
    REQUIRE(gcd != nullptr);
    lil::interpreter interp(*m);
    lil::rt_value args[] = {lil::rt_value::of(apint(64, 1071)), lil::rt_value::of(apint(64, 462))};
    auto result = interp.call(*gcd, args);
    REQUIRE(result.has_value());
    CHECK_EQ(result->bits.low_u64(), u64{21});
}
