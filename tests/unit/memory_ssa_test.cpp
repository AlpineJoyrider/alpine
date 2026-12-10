#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/verifier.hpp"
#include "alpine/opt/memory_ssa.hpp"

using namespace alpine;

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

/// A loop that stores to @a and calls out, with loads of @a and @b, and a branch after it.
constexpr std::string_view loop_function = R"(
global @a : i64 = 0
global @b : i64 = 0
extern func @g()

func @f(i64 %n, i1 %c) -> i64 {
entry:
    store i64 1, @a
    jmp loop(0)
loop(i64 %i):
    %x = load i64, @b
    %y = load i64, @a
    %s = add i64 %x, %y
    store i64 %s, @a
    %i1 = add i64 %i, 1
    %more = icmp.ult i64 %i1, %n
    br %more, loop(%i1), after
after:
    br %c, call, join
call:
    call void @g()
    jmp join
join:
    %z = load i64, @a
    ret %z
}
)";

lil::instruction* find(lil::function& f, std::string_view name) {
    for (lil::basic_block& b : f.blocks()) {
        for (lil::instruction& i : b.instructions()) {
            if (i.name() == name) {
                return &i;
            }
        }
    }
    return nullptr;
}

} // namespace

ALPINE_TEST(memory_ssa, versions_and_phis) {
    loaded l(loop_function);
    REQUIRE(l.m != nullptr);
    lil::function& f = *l.m->find_function("f");
    lil::dominator_tree dom(f);
    opt::memory_ssa mssa(f, dom);
    CHECK(mssa.print() == R"(func @f(i64 %n, i1 %c) -> i64 {
entry:
    ; 3 = def(entry)
    store i64 1, @a
    jmp loop(0)
loop(i64 %i):
    ; 1 = phi(entry: 3, loop: 4)
    ; use(1)
    %x = load i64, @b
    ; use(1)
    %y = load i64, @a
    %s = add i64 %x, %y
    ; 4 = def(1)
    store i64 %s, @a
    %i1 = add i64 %i, 1
    %more = icmp.ult i64 %i1, %n
    br %more, loop(%i1), after
after:
    br %c, call, join
call:
    ; 5 = def(4)
    call void @g()
    jmp join
join:
    ; 2 = phi(after: 4, call: 5)
    ; use(2)
    %z = load i64, @a
    ; use(2)
    ret %z
}
)");
    // Users and the version at each block's end.
    opt::memory_access* store = mssa.access_of(find(f, "s")->next_node());
    REQUIRE(store != nullptr);
    CHECK(store->is_def());
    CHECK(mssa.at_end(find(f, "s")->parent()) == store);
    CHECK(store->users().size() == 3); // the two phis and the call
    CHECK(mssa.entry()->users().size() == 1);
}

ALPINE_TEST(memory_ssa, clobbering_walks_through_phis) {
    loaded l(loop_function);
    REQUIRE(l.m != nullptr);
    lil::function& f = *l.m->find_function("f");
    lil::dominator_tree dom(f);
    opt::memory_ssa mssa(f, dom);
    opt::alias_analysis aa(f);
    auto clobber = [&](std::string_view load) {
        lil::instruction* i = find(f, load);
        opt::memory_access* use = mssa.access_of(i);
        return mssa.clobbering(use->defining(), opt::alias_analysis::location_of(*i), aa);
    };
    // Nothing in the loop or before it writes @b: memory as the function found it.
    CHECK(clobber("x") == mssa.entry());
    // @a is stored before the loop and in it: the phi.
    CHECK(clobber("y") == mssa.phi_of(find(f, "y")->parent()));
    // After the loop and the call, versions differ on the two paths: the join's phi.
    CHECK(clobber("z") == mssa.phi_of(find(f, "z")->parent()));
}

ALPINE_TEST(memory_ssa, clobbering_stops_where_a_moving_address_changes) {
    // Within a trip the store is 8 bytes past the load, but the pointer moves 8 bytes a trip,
    // so the load reads what the previous trip stored: the walk must not pass the phi.
    loaded l(R"(
global @a : [8 x i64] = zeroinit

func @f(i64 %n) {
entry:
    jmp loop(@a, 0)
loop(ptr %b, i64 %k):
    %x = load i64, %b
    %q = ptradd %b, i64 8
    store i64 %x, %q
    %k1 = add i64 %k, 1
    %more = icmp.ult i64 %k1, %n
    br %more, loop(%q, %k1), done
done:
    ret
}
)");
    REQUIRE(l.m != nullptr);
    lil::function& f = *l.m->find_function("f");
    lil::dominator_tree dom(f);
    opt::memory_ssa mssa(f, dom);
    opt::alias_analysis aa(f);
    lil::instruction* x = find(f, "x");
    CHECK(mssa.clobbering(mssa.access_of(x)->defining(), opt::alias_analysis::location_of(*x),
                          aa) == mssa.phi_of(x->parent()));
    CHECK(!mssa.fixed_over(x->operand(0), x->parent()));
}

ALPINE_TEST(memory_ssa, clobbering_stops_where_the_address_changes) {
    // The address depends on the loop's variable, so a walk through the loop's phi would
    // compare it with stores of other trips: it stops at the phi.
    loaded l(R"(
global @a : [8 x i64] = zeroinit

func @f(i64 %n) {
entry:
    jmp loop(0)
loop(i64 %i):
    %o = shl i64 %i, 3
    %p = ptradd @a, i64 %o
    %x = load i64, %p
    %q = ptradd %p, i64 8
    store i64 %x, %q
    %i1 = add i64 %i, 1
    %more = icmp.ult i64 %i1, %n
    br %more, loop(%i1), done
done:
    ret
}
)");
    REQUIRE(l.m != nullptr);
    lil::function& f = *l.m->find_function("f");
    lil::dominator_tree dom(f);
    opt::memory_ssa mssa(f, dom);
    opt::alias_analysis aa(f);
    lil::instruction* x = find(f, "x");
    opt::memory_access* use = mssa.access_of(x);
    CHECK(mssa.clobbering(use->defining(), opt::alias_analysis::location_of(*x), aa) ==
          mssa.phi_of(x->parent()));
}
