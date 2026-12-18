#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/verifier.hpp"
#include "alpine/x86/codegen.hpp"

#include <string>

using namespace alpine;
using namespace alpine::x86;

namespace {

struct loaded {
    context ctx;
    source_manager sources;
    diagnostic_engine diags{&sources};
    std::unique_ptr<lil::module> m;

    explicit loaded(std::string_view text) {
        u32 file = sources.add_buffer("test.lil", std::string(text));
        m = lil::parse(ctx, sources, file, diags);
        if (m != nullptr && !lil::verify(*m, diags)) {
            m = nullptr;
        }
    }
};

/// Whether any instruction of m still has a vector type the backend cannot select.
bool has_illegal_vectors(const lil::module& m) {
    bool avx2 = m.cpu().avx2();
    auto illegal = [&](const lil::type* t) { return t->is_vector() && !is_legal_vector(t, avx2); };
    for (const lil::function* f : m.functions()) {
        for (const lil::basic_block& b : f->blocks()) {
            for (const lil::block_param* p : b.params()) {
                if (illegal(p->ty())) {
                    return true;
                }
            }
            for (const lil::instruction& i : b.instructions()) {
                if (illegal(i.ty())) {
                    return true;
                }
            }
        }
    }
    return false;
}

} // namespace

// Every illegal value becomes lanes, and internal signatures carry arrays instead.
ALPINE_TEST(x86_scalarize, splits_values_and_signatures) {
    loaded in(R"(
target "x86_64-linux-gnu"
func @twice(<3 x i16> %v) -> <3 x i16> {
entry:
    %r = add <3 x i16> %v, %v
    ret %r
}
export func @f(ptr %p, i64 %n) -> i16 {
entry:
    %v = load <3 x i16>, %p, align 2
    jmp loop(0, %v)
loop(i64 %i, <3 x i16> %acc):
    %t = call <3 x i16> @twice(<3 x i16> %acc)
    %i2 = add i64 %i, 1
    %done = icmp.uge i64 %i2, %n
    br %done, exit, loop(%i2, %t)
exit:
    %e = extractelement <3 x i16> %t, i64 %n
    ret %e
}
)");
    REQUIRE(in.m != nullptr);
    auto r = scalarize_vectors(*in.m);
    REQUIRE(r.has_value());
    CHECK(*r > 0);
    CHECK(!has_illegal_vectors(*in.m));
    CHECK(lil::verify(*in.m, in.diags));
    const lil::function* twice = in.m->find_function("twice");
    REQUIRE(twice != nullptr);
    CHECK(twice->arg(0)->ty()->is_array());
    CHECK(twice->return_type()->is_array());
}

// With AVX2, a 256-bit vector is legal but cannot be passed: internal functions take arrays.
ALPINE_TEST(x86_scalarize, carries_ymm_arguments_of_internal_functions) {
    loaded in(R"(
target "x86_64-linux-gnu"
cpu "x86-64-v3"
func @g(<8 x i32> %v) -> <8 x i32> {
entry:
    %r = add <8 x i32> %v, %v
    ret %r
}
export func @f(ptr %p) {
entry:
    %v = load <8 x i32>, %p
    %r = call <8 x i32> @g(<8 x i32> %v)
    store <8 x i32> %r, %p
    ret
}
)");
    REQUIRE(in.m != nullptr);
    REQUIRE(scalarize_vectors(*in.m).has_value());
    CHECK(lil::verify(*in.m, in.diags));
    CHECK(in.m->find_function("g")->arg(0)->ty()->is_array());
    CHECK(select_instructions(*in.m, {}).has_value());
}

// Functions other modules can call keep the C calling convention, which has no rule for
// such vectors.
ALPINE_TEST(x86_scalarize, rejects_illegal_vectors_across_modules) {
    loaded exported(R"(
target "x86_64-linux-gnu"
export func @f(<3 x i8> %v) {
entry:
    ret
}
)");
    REQUIRE(exported.m != nullptr);
    auto e = scalarize_vectors(*exported.m);
    REQUIRE(!e.has_value());
    CHECK(e.error().find("cannot pass <3 x i8>") != std::string::npos);

    loaded external(R"(
target "x86_64-linux-gnu"
extern func @g(<3 x i8>)
export func @f(ptr %p) {
entry:
    %v = load <3 x i8>, %p
    call void @g(<3 x i8> %v)
    ret
}
)");
    REQUIRE(external.m != nullptr);
    auto x = scalarize_vectors(*external.m);
    REQUIRE(!x.has_value());
    CHECK(x.error().find("in a call to '@g'") != std::string::npos);

    loaded address(R"(
target "x86_64-linux-gnu"
func @g(<5 x i32> %v) {
entry:
    ret
}
export func @f(ptr %p) {
entry:
    store ptr @g, %p
    ret
}
)");
    REQUIRE(address.m != nullptr);
    auto a = scalarize_vectors(*address.m);
    REQUIRE(!a.has_value());
    CHECK(a.error().find("whose address is taken") != std::string::npos);
}
