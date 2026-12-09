#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/lil/interpreter.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/verifier.hpp"

using namespace alpine;
using namespace alpine::lil;

namespace {

struct loaded {
    context ctx;
    source_manager sources;
    diagnostic_engine diags{&sources};
    std::unique_ptr<module> m;

    explicit loaded(std::string_view text) {
        u32 file = sources.add_buffer("test.lil", std::string(text));
        m = parse(ctx, sources, file, diags);
        if (m != nullptr && !verify(*m, diags)) {
            m = nullptr;
        }
    }

    std::expected<rt_value, std::string> call(std::string_view name,
                                              std::vector<rt_value> args = {}) {
        interpreter interp(*m);
        return interp.call(*m->find_function(name), args);
    }
};

} // namespace

ALPINE_TEST(interpreter, wide_integers) {
    loaded l(R"(
func @square(i128 %x) -> i128 {
entry:
    %y = mul i128 %x, %x
    ret %y
}
)");
    REQUIRE(l.m != nullptr);
    apint big = *apint::parse("18446744073709551621", 128); // 2^64 + 5, so the square wraps
    auto r = l.call("square", {rt_value::of(big)});
    REQUIRE(r.has_value());
    CHECK_EQ(r->bits.to_string(), std::string("184467440737095516185"));
}

ALPINE_TEST(interpreter, detects_out_of_bounds) {
    loaded l(R"(
func @f() -> i32 {
entry:
    %p = alloca [4 x i32]
    %q = ptradd %p, i64 16
    %v = load i32, %q
    ret %v
}
)");
    REQUIRE(l.m != nullptr);
    auto r = l.call("f");
    REQUIRE(!r.has_value());
    CHECK(r.error().find("out-of-bounds") != std::string::npos);
}

ALPINE_TEST(interpreter, uninitialized_memory_is_poison) {
    loaded l(R"(
func @f() -> i32 {
entry:
    %p = alloca i32
    %v = load i32, %p
    ret %v
}
)");
    REQUIRE(l.m != nullptr);
    auto r = l.call("f");
    REQUIRE(r.has_value());
    CHECK(r->poison);
}

ALPINE_TEST(interpreter, function_pointers_and_globals) {
    loaded l(R"(
global @table : ptr = @twice
const @message : [3 x i8] = c"hi\00"

func @twice(i32 %x) -> i32 {
entry:
    %y = add i32 %x, %x
    ret %y
}

func @main() -> i32 {
entry:
    %fp = load ptr, @table
    %r = call i32 %fp(i32 21)
    %c = load i8, @message
    %w = zext i8 %c to i32
    %s = add i32 %r, %w
    ret %s
}
)");
    REQUIRE(l.m != nullptr);
    auto r = l.call("main");
    REQUIRE(r.has_value());
    CHECK_EQ(r->bits.low_u64(), u64{42 + 'h'});
}

ALPINE_TEST(interpreter, writes_to_constants_fail) {
    loaded l(R"(
const @k : i32 = 7

func @main() {
entry:
    store i32 1, @k
    ret
}
)");
    REQUIRE(l.m != nullptr);
    auto r = l.call("main");
    REQUIRE(!r.has_value());
    CHECK(r.error().find("constant memory") != std::string::npos);
}

ALPINE_TEST(interpreter, use_after_return_fails) {
    loaded l(R"(
func @leak() -> ptr {
entry:
    %p = alloca i32
    store i32 1, %p
    ret %p
}

func @main() -> i32 {
entry:
    %p = call ptr @leak()
    %v = load i32, %p
    ret %v
}
)");
    REQUIRE(l.m != nullptr);
    auto r = l.call("main");
    REQUIRE(!r.has_value());
    CHECK(r.error().find("after its function returned") != std::string::npos);
}

ALPINE_TEST(interpreter, float_conversions) {
    loaded l(R"(
func @f(i64 %x) -> f64 {
entry:
    %d = sitofp i64 %x to f64
    %h = fmul f64 %d, 0.5
    ret %h
}

func @g(f64 %x) -> i8 {
entry:
    %i = fptosi f64 %x to i8
    ret %i
}
)");
    REQUIRE(l.m != nullptr);
    auto r = l.call("f", {rt_value::of(apint::from_i64(64, -7))});
    REQUIRE(r.has_value());
    CHECK_EQ(decode_float(float_format::f64, r->bits), -3.5);
    auto in_range = l.call("g", {rt_value::of(encode_float(float_format::f64, -128.9))});
    REQUIRE(in_range.has_value());
    CHECK_EQ(in_range->bits.to_string(10, true), std::string("-128"));
    auto out_of_range = l.call("g", {rt_value::of(encode_float(float_format::f64, 128.0))});
    REQUIRE(out_of_range.has_value());
    CHECK(out_of_range->poison);
}
