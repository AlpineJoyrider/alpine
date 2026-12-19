#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/verifier.hpp"
#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <algorithm>
#include <string>
#include <vector>

using namespace alpine;
using namespace alpine::x86;
using mir::operand;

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

/// The operations of a function's instructions, in order.
std::vector<op> ops_of(const mir::function& f) {
    std::vector<op> out;
    for (const mir::block& b : f.blocks()) {
        for (const mir::instr& i : b.instrs) {
            out.push_back(static_cast<op>(i.op));
        }
    }
    return out;
}

bool has_ymm_operand(const mir::function& f) {
    return std::ranges::any_of(f.blocks(), [](const mir::block& b) {
        return std::ranges::any_of(b.instrs, [](const mir::instr& i) {
            return std::ranges::any_of(i.ops, [](const operand& o) { return o.size == 32; });
        });
    });
}

constexpr std::string_view add_vectors = R"(
target "x86_64-linux-gnu"
cpu "x86-64-v3"
extern func @g()

func @f(ptr %p) {
entry:
    %a = load <8 x i32>, %p
    %b = add <8 x i32> %a, %a
    store <8 x i32> %b, %p
    call void @g()
    ret
}
)";

} // namespace

// With AVX2, 256-bit vectors are legal and selected into ymm registers; without, they are not.
ALPINE_TEST(x86_avx, legal_vectors) {
    loaded l(add_vectors);
    REQUIRE(l.m != nullptr);
    const lil::type* v8i32 = l.m->types().vector(l.m->types().i32(), 8);
    const lil::type* v4i64 = l.m->types().vector(l.m->types().i64(), 4);
    const lil::type* v8i1 = l.m->types().vector(l.m->types().i1(), 8);
    const lil::type* v16i1 = l.m->types().vector(l.m->types().i1(), 16);
    const lil::type* v32i1 = l.m->types().vector(l.m->types().i1(), 32);
    CHECK(!is_legal_vector(v8i32));
    CHECK(is_legal_vector(v8i32, true));
    CHECK(is_legal_vector(v4i64, true));
    CHECK(is_legal_vector(v8i1, true));
    CHECK(is_legal_vector(v16i1, true));
    CHECK(!is_legal_vector(v32i1, true)); // masks stay 128 bits wide
}

// A function with ymm registers clears their high halves before calls and returns.
ALPINE_TEST(x86_avx, vzeroupper_before_calls_and_returns) {
    loaded l(add_vectors);
    REQUIRE(l.m != nullptr);
    auto machine = select_instructions(*l.m, {});
    REQUIRE(machine.has_value());
    mir::function& f = *machine->functions[0];
    CHECK(has_ymm_operand(f));
    REQUIRE(allocate_registers_linear(f).has_value());
    lower_frame(f);
    std::vector<op> ops = ops_of(f);
    usize calls = 0;
    usize returns = 0;
    for (usize n = 0; n < ops.size(); ++n) {
        if (ops[n] == op::call || ops[n] == op::ret) {
            calls += ops[n] == op::call ? 1 : 0;
            returns += ops[n] == op::ret ? 1 : 0;
            REQUIRE(n >= 1);
            // Before a call directly; before a return ahead of the epilogue.
            bool cleared = ops[n - 1] == op::vzeroupper;
            for (usize k = n; k-- > 0 && !cleared && ops[n] == op::ret;) {
                if (ops[k] == op::vzeroupper) {
                    cleared = true;
                } else if (ops[k] != op::mov && ops[k] != op::pop && ops[k] != op::lea) {
                    break;
                }
            }
            CHECK(cleared);
        }
    }
    CHECK_EQ(calls, 1U);
    CHECK_EQ(returns, 1U);

    // Without ymm registers, nothing changes.
    loaded plain(R"(
target "x86_64-linux-gnu"
func @h(ptr %p) {
entry:
    %a = load <4 x i32>, %p
    %b = add <4 x i32> %a, %a
    store <4 x i32> %b, %p
    ret
}
)");
    REQUIRE(plain.m != nullptr);
    auto other = select_instructions(*plain.m, {});
    REQUIRE(other.has_value());
    mir::function& h = *other->functions[0];
    CHECK(!has_ymm_operand(h));
    REQUIRE(allocate_registers_linear(h).has_value());
    lower_frame(h);
    std::vector<op> plain_ops = ops_of(h);
    CHECK(std::ranges::find(plain_ops, op::vzeroupper) == plain_ops.end());
}

// ymm arguments and results travel in ymm registers, so vzeroupper must not run before the
// call or return that carries them.
ALPINE_TEST(x86_avx, passes_ymm_arguments_and_results) {
    loaded result(R"(
target "x86_64-linux-gnu"
cpu "x86-64-v3"
func @f(<8 x i32> %v) -> <8 x i32> {
entry:
    %r = add <8 x i32> %v, %v
    ret %r
}
)");
    REQUIRE(result.m != nullptr);
    auto r = select_instructions(*result.m, {});
    REQUIRE(r.has_value());
    mir::function& f = *r->functions[0];
    CHECK(has_ymm_operand(f));
    REQUIRE(allocate_registers_linear(f).has_value());
    lower_frame(f);
    std::vector<op> f_ops = ops_of(f);
    CHECK(std::ranges::find(f_ops, op::vzeroupper) == f_ops.end());

    loaded call(R"(
target "x86_64-linux-gnu"
cpu "x86-64-v3"
extern func @g(<4 x i64>)
func @f(ptr %p) {
entry:
    %v = load <4 x i64>, %p
    call void @g(<4 x i64> %v)
    ret
}
)");
    REQUIRE(call.m != nullptr);
    auto c = select_instructions(*call.m, {});
    REQUIRE(c.has_value());
    mir::function& h = *c->functions[0];
    REQUIRE(allocate_registers_linear(h).has_value());
    lower_frame(h);
    std::vector<op> h_ops = ops_of(h);
    auto at = std::ranges::find(h_ops, op::call);
    REQUIRE(at != h_ops.end());
    CHECK(at == h_ops.begin() || *(at - 1) != op::vzeroupper);
}
