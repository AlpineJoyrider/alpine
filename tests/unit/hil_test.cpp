#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/hil/checker.hpp"
#include "alpine/hil/lower.hpp"
#include "alpine/hil/parser.hpp"
#include "alpine/hil/printer.hpp"
#include "alpine/lil/interpreter.hpp"

#include <memory>
#include <optional>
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

namespace {

/// Runs f(a, b) in the interpreter: the result, or nothing when it trapped.
std::optional<apint> run_binary(lil::interpreter& interp, const lil::function& f, const apint& a,
                                const apint& b) {
    lil::rt_value args[] = {lil::rt_value::of(a), lil::rt_value::of(b)};
    auto result = interp.call(f, args);
    if (!result) {
        return std::nullopt;
    }
    return result->bits;
}

} // namespace

// Under safety=checks, + - * trap exactly when the result does not fit: every 8-bit value
// against the values near the edges of the range (the widening check), and edge values at
// 72 bits (the division check). The wrapping forms never trap.
ALPINE_TEST(hil_lower, overflow_checks_are_exact) {
    struct op_info {
        const char* name;
        const char* symbol;
    };
    const op_info ops[] = {{"add", "+"}, {"sub", "-"}, {"mul", "*"}};
    const char* types[] = {"i8", "u8", "i72", "u72"};
    std::string source;
    for (const char* t : types) {
        for (const op_info& op : ops) {
            source += std::string("export ") + t + " " + op.name + "_" + t + "(" + t + " a, " + t +
                      " b) { return a " + op.symbol + " b; }\n";
            source += std::string("export ") + t + " " + op.name + "_wrap_" + t + "(" + t + " a, " +
                      t + " b) { return a " + op.symbol + "% b; }\n";
        }
    }
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer("overflow.hil", source);
    hil::lower_options options;
    options.safety = hil::safety::checks;
    auto m = hil::compile(ctx, sources, file, diags, options);
    REQUIRE(m != nullptr);
    lil::interpreter interp(*m);

    auto values_of = [](u32 width) {
        std::vector<apint> values;
        if (width == 8) {
            for (u32 v = 0; v < 256; ++v) {
                values.emplace_back(8, v);
            }
            return values;
        }
        for (u64 v : {u64{0}, u64{1}, u64{2}, u64{3}, u64{1} << 35, u64{1} << 36,
                      (u64{1} << 36) + 1, u64{0xffffffffff}}) {
            values.push_back(apint(width, v));
            values.push_back(apint(width, v).neg());
        }
        values.push_back(apint::signed_min(width));
        values.push_back(apint::signed_max(width));
        values.push_back(apint::signed_min(width).add(apint(width, 1)));
        return values;
    };
    u64 checked = 0;
    for (const char* t : types) {
        bool is_signed = t[0] == 'i';
        u32 width = t[1] == '8' ? 8 : 72;
        std::vector<apint> values = values_of(width);
        std::vector<apint> others;
        for (const apint& v : values) {
            u64 low = v.low_u64() & 0xff;
            if (width != 8 || low < 6 || (low > 123 && low < 133) || low > 250 || low % 37 == 0) {
                others.push_back(v);
            }
        }
        for (const op_info& op : ops) {
            const lil::function* f = m->find_function(std::string(op.name) + "_" + t);
            const lil::function* wrap = m->find_function(std::string(op.name) + "_wrap_" + t);
            REQUIRE(f != nullptr && wrap != nullptr);
            for (const apint& a : values) {
                for (const apint& b : others) {
                    std::string_view name = op.name;
                    bool overflows =
                        name == "add"
                            ? (is_signed ? a.add_overflows_signed(b) : a.add_overflows_unsigned(b))
                        : name == "sub"
                            ? (is_signed ? a.sub_overflows_signed(b) : a.sub_overflows_unsigned(b))
                            : (is_signed ? a.mul_overflows_signed(b) : a.mul_overflows_unsigned(b));
                    apint expected = name == "add" ? a.add(b) : name == "sub" ? a.sub(b) : a.mul(b);
                    std::optional<apint> r = run_binary(interp, *f, a, b);
                    CHECK_EQ(r.has_value(), !overflows);
                    if (r) {
                        CHECK(r->eq(expected));
                    }
                    std::optional<apint> w = run_binary(interp, *wrap, a, b);
                    CHECK(w.has_value() && w->eq(expected));
                    ++checked;
                }
            }
        }
    }
    CHECK(checked > 10000);
}
