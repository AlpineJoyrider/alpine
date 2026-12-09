#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/interpreter.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/printer.hpp"
#include "alpine/lil/verifier.hpp"

using namespace alpine;
using namespace alpine::lil;

namespace {

/// Builds: func @factorial(i64 %n) -> i64 with a loop that carries two block parameters.
function* build_factorial(module& m) {
    type_table& t = m.types();
    const type* params[] = {t.i64()};
    function* f = m.create_function("factorial", t.function(t.i64(), params), linkage::external);
    f->arg(0)->set_name("n");
    basic_block* entry = f->create_block("entry");
    basic_block* loop = f->create_block("loop");
    basic_block* done = f->create_block("done");
    block_param* i = loop->add_param(t.i64(), "i");
    block_param* acc = loop->add_param(t.i64(), "acc");
    block_param* result = done->add_param(t.i64(), "result");

    builder b(m);
    b.set_insert_point(entry);
    value* start[] = {b.int_const(t.i64(), 1), b.int_const(t.i64(), 1)};
    b.jmp({loop, start});

    b.set_insert_point(loop);
    instruction* finished = b.icmp(int_predicate::sgt, i, f->arg(0), "finished");
    instruction* next_acc = b.mul(acc, i);
    instruction* next_i = b.add(i, b.int_const(t.i64(), 1), flag::nsw);
    value* again[] = {next_i, next_acc};
    value* out[] = {acc};
    b.br(finished, {done, out}, {loop, again});

    b.set_insert_point(done);
    b.ret(result);
    return f;
}

} // namespace

ALPINE_TEST(lil_builder, factorial_verifies_prints_and_runs) {
    context ctx;
    lil::module m(ctx, "demo", *triple::parse("x86_64-linux-gnu"));
    function* f = build_factorial(m);

    diagnostic_engine diags;
    CHECK(verify(m, diags));
    CHECK_EQ(diags.render(), std::string());

    std::string text = print(m);
    CHECK(text.find("loop(i64 %i, i64 %acc):") != std::string::npos);
    CHECK(text.find("%finished = icmp.sgt i64 %i, %n") != std::string::npos);
    CHECK(text.find("br %finished, done(%acc), loop(%1, %0)") != std::string::npos);

    interpreter interp(m);
    rt_value arg = rt_value::of(apint(64, 20));
    auto r = interp.call(*f, std::span(&arg, 1));
    REQUIRE(r.has_value());
    CHECK_EQ(r->bits.low_u64(), u64{2432902008176640000});
}

ALPINE_TEST(lil_builder, printed_text_parses_back) {
    context ctx;
    lil::module m(ctx, "demo", *triple::parse("x86_64-linux-gnu"));
    build_factorial(m);
    std::string text = print(m);

    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer("printed.lil", text);
    auto parsed = parse(ctx, sources, file, diags);
    REQUIRE(parsed != nullptr);
    CHECK(verify(*parsed, diags));
    CHECK_EQ(print(*parsed), text);
}

ALPINE_TEST(lil_verifier, reports_type_errors_with_function_name) {
    context ctx;
    lil::module m(ctx, "bad");
    type_table& t = m.types();
    function* f = m.create_function("f", t.function(t.i32(), {}), linkage::external);
    builder b(m);
    b.set_insert_point(f->create_block("entry"));
    instruction* sum = b.add(b.int_const(t.i32(), 1), b.int_const(t.i64(), 2));
    b.ret(sum);

    diagnostic_engine diags;
    CHECK(!verify(m, diags));
    CHECK(
        diags.render().find("in function '@f': 'add': right operand has type i64, expected i32") !=
        std::string::npos);
}

ALPINE_TEST(lil_verifier, rejects_missing_terminator_and_bad_dominance) {
    context ctx;
    lil::module m(ctx, "bad");
    type_table& t = m.types();
    const type* params[] = {t.i1()};
    function* f = m.create_function("f", t.function(t.i32(), params), linkage::external);
    basic_block* entry = f->create_block("entry");
    basic_block* left = f->create_block("left");
    basic_block* right = f->create_block("right");
    basic_block* join = f->create_block("join");
    builder b(m);
    b.set_insert_point(entry);
    b.br(f->arg(0), {left}, {right});
    b.set_insert_point(left);
    instruction* only_left = b.add(b.int_const(t.i32(), 1), b.int_const(t.i32(), 2));
    b.jmp({join});
    b.set_insert_point(right);
    b.jmp({join});
    b.set_insert_point(join);
    b.ret(only_left); // left does not dominate join

    diagnostic_engine diags;
    CHECK(!verify(m, diags));
    CHECK(diags.render().find("does not dominate this use") != std::string::npos);
}

ALPINE_TEST(lil_ir, replace_all_uses) {
    context ctx;
    lil::module m(ctx, "rauw");
    type_table& t = m.types();
    const type* params[] = {t.i32(), t.i32()};
    function* f = m.create_function("f", t.function(t.i32(), params), linkage::external);
    builder b(m);
    b.set_insert_point(f->create_block("entry"));
    instruction* x = b.add(f->arg(0), f->arg(1));
    instruction* y = b.mul(x, x);
    b.ret(y);
    CHECK_EQ(x->use_count(), usize{2});
    x->replace_all_uses_with(f->arg(0));
    CHECK_EQ(x->use_count(), usize{0});
    CHECK_EQ(f->arg(0)->use_count(), usize{3});
    x->erase_from_parent();
    CHECK_EQ(f->entry()->instructions().size(), usize{2});
    diagnostic_engine diags;
    CHECK(verify(m, diags));
}
