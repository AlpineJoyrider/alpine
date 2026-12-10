#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/verifier.hpp"
#include "alpine/opt/pass.hpp"
#include "alpine/opt/passes.hpp"
#include "alpine/opt/scev.hpp"

#include <algorithm>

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

constexpr std::string_view two_functions = R"(
func @f(i64 %x) -> i64 {
entry:
    %y = add i64 %x, 1
    ret %y
}

func @g() {
entry:
    ret
}
)";

/// Counts how often it is computed.
struct counting_analysis {
    using result = int;
    static constexpr bool cfg_only = false;
    static inline int runs = 0;
    static result run(lil::function&, opt::analysis_manager&) { return ++runs; }
};

struct cfg_analysis {
    using result = int;
    static constexpr bool cfg_only = true;
    static inline int runs = 0;
    static result run(lil::function&, opt::analysis_manager&) { return ++runs; }
};

/// Asks for both analyses, then reports what it preserved.
class probe final : public opt::function_pass {
public:
    explicit probe(opt::preserved_analyses pa) : pa_(std::move(pa)) {}
    [[nodiscard]] std::string_view name() const override { return "probe"; }
    opt::preserved_analyses run(lil::function& f, opt::analysis_manager& am) override {
        (void)am.get<counting_analysis>(f);
        (void)am.get<cfg_analysis>(f);
        return pa_;
    }

private:
    opt::preserved_analyses pa_;
};

/// Breaks the IR on purpose: removes the terminator of every entry block.
class breaker final : public opt::function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "breaker"; }
    opt::preserved_analyses run(lil::function& f, opt::analysis_manager&) override {
        f.entry()->terminator()->erase_from_parent();
        return opt::preserved_analyses::none();
    }
};

} // namespace

ALPINE_TEST(opt, parse_pipeline) {
    auto o1 = opt::parse_pipeline("O1");
    REQUIRE(o1.has_value());
    std::vector<std::string_view> simplify{"simplify-cfg", "mem2reg", "sccp", "simplify-cfg",
                                           "instcombine",  "cse",     "dce",  "simplify-cfg"};
    std::vector<std::string_view> expected = simplify;
    expected.push_back("inline");
    expected.insert(expected.end(), simplify.begin(), simplify.end());
    CHECK(o1->pass_names() == expected);

    auto o0 = opt::parse_pipeline("O0");
    REQUIRE(o0.has_value());
    CHECK(o0->empty());

    auto list = opt::parse_pipeline(" dce , simplify-cfg,,dce ");
    REQUIRE(list.has_value());
    CHECK((list->pass_names() == std::vector<std::string_view>{"dce", "simplify-cfg", "dce"}));

    auto bad = opt::parse_pipeline("dce,mystery");
    REQUIRE(!bad.has_value());
    CHECK(bad.error() == "unknown pass 'mystery'");

    CHECK((opt::registered_passes() == std::vector<std::string_view>{"cse",
                                                                     "dce",
                                                                     "deadargelim",
                                                                     "dse",
                                                                     "function-specialize",
                                                                     "globalopt",
                                                                     "gvn",
                                                                     "indvars",
                                                                     "inline",
                                                                     "inline-cost",
                                                                     "instcombine",
                                                                     "ipsccp",
                                                                     "jump-threading",
                                                                     "licm",
                                                                     "loop-distribute",
                                                                     "loop-fusion",
                                                                     "loop-rotate",
                                                                     "loop-simplify",
                                                                     "loop-strength-reduce",
                                                                     "loop-unroll",
                                                                     "loop-unswitch",
                                                                     "loop-vectorize",
                                                                     "mem2reg",
                                                                     "partial-inline",
                                                                     "sccp",
                                                                     "simplify-cfg",
                                                                     "slp-vectorize",
                                                                     "sroa",
                                                                     "tailcallelim"}));
    // O2 adds SROA in front of each mem2reg, tail recursion elimination after instcombine,
    // replaces CSE with GVN and DSE, runs the interprocedural passes before the inliner (with
    // its cost model), and ends with the loop passes.
    std::vector<std::string_view> o2 = opt::default_pipeline(opt::level::o2).pass_names();
    std::vector<std::string_view> o2_expected;
    for (std::string_view name : o1->pass_names()) {
        if (name == "mem2reg") {
            o2_expected.push_back("sroa");
        }
        if (name == "cse") {
            o2_expected.push_back("gvn");
            o2_expected.push_back("dse");
            continue;
        }
        if (name == "inline") {
            for (std::string_view ip : {"ipsccp", "globalopt", "deadargelim", "inline-cost"}) {
                o2_expected.push_back(ip);
            }
            continue;
        }
        o2_expected.push_back(name);
        if (name == "instcombine") {
            o2_expected.push_back("tailcallelim");
        }
    }
    for (std::string_view name :
         {"loop-rotate", "licm", "loop-unswitch", "indvars", "loop-vectorize", "loop-unroll",
          "sccp", "simplify-cfg", "instcombine", "jump-threading", "simplify-cfg", "gvn", "dse",
          "slp-vectorize", "loop-strength-reduce", "dce", "simplify-cfg"}) {
        o2_expected.push_back(name);
    }
    CHECK(o2 == o2_expected);
    // Os leaves out unswitching, both vectorizers and unrolling, which grow the code.
    std::vector<std::string_view> os = opt::default_pipeline(opt::level::os).pass_names();
    CHECK(std::ranges::find(os, "loop-unswitch") == os.end());
    CHECK(std::ranges::find(os, "loop-unroll") == os.end());
    CHECK(std::ranges::find(os, "loop-vectorize") == os.end());
    CHECK(std::ranges::find(os, "slp-vectorize") == os.end());
    // O3 copies functions for constant arguments, right after ipsccp; O2 does not.
    std::vector<std::string_view> o3 = opt::default_pipeline(opt::level::o3).pass_names();
    auto spec = std::ranges::find(o3, "function-specialize");
    REQUIRE(spec != o3.end());
    CHECK(*(spec - 1) == "ipsccp");
    CHECK(std::ranges::find(o2, "function-specialize") == o2.end());
    // O3 also splits off early-return tests right before the inliner.
    auto partial = std::ranges::find(o3, "partial-inline");
    REQUIRE(partial != o3.end());
    CHECK(*(partial + 1) == "inline-cost");
    CHECK(std::ranges::find(o2, "partial-inline") == o2.end());
    // O3 distributes and fuses loops right before rotation.
    auto fusion = std::ranges::find(o3, "loop-fusion");
    REQUIRE(fusion != o3.end());
    CHECK(*(fusion - 1) == "loop-distribute");
    CHECK(*(fusion + 1) == "loop-rotate");
    CHECK(std::ranges::find(o2, "loop-fusion") == o2.end());
    CHECK(std::ranges::find(os, "licm") != os.end());
    CHECK(std::ranges::find(os, "indvars") != os.end());
}

ALPINE_TEST(opt, analyses_are_cached_until_invalidated) {
    loaded l(two_functions);
    REQUIRE(l.m != nullptr);
    counting_analysis::runs = 0;
    cfg_analysis::runs = 0;

    // Preserving everything: each function computes each analysis once.
    opt::pass_manager keep;
    keep.add(std::make_unique<probe>(opt::preserved_analyses::all()));
    keep.add(std::make_unique<probe>(opt::preserved_analyses::all()));
    REQUIRE(keep.run(*l.m).has_value());
    CHECK_EQ(counting_analysis::runs, 2);
    CHECK_EQ(cfg_analysis::runs, 2);

    // Preserving the CFG only: the CFG analysis survives, the other is recomputed.
    counting_analysis::runs = 0;
    cfg_analysis::runs = 0;
    opt::pass_manager cfg;
    cfg.add(std::make_unique<probe>(opt::preserved_analyses::none().preserve_cfg()));
    cfg.add(std::make_unique<probe>(opt::preserved_analyses::none()));
    REQUIRE(cfg.run(*l.m).has_value());
    CHECK_EQ(counting_analysis::runs, 4);
    CHECK_EQ(cfg_analysis::runs, 2);

    // Preserving one analysis by name.
    counting_analysis::runs = 0;
    cfg_analysis::runs = 0;
    opt::pass_manager named;
    named.add(
        std::make_unique<probe>(opt::preserved_analyses::none().preserve<counting_analysis>()));
    named.add(std::make_unique<probe>(opt::preserved_analyses::none()));
    REQUIRE(named.run(*l.m).has_value());
    CHECK_EQ(counting_analysis::runs, 2);
    CHECK_EQ(cfg_analysis::runs, 4);
}

ALPINE_TEST(opt, preserved_analyses_intersect) {
    auto a = opt::preserved_analyses::none().preserve<counting_analysis>().preserve_cfg();
    a.intersect(opt::preserved_analyses::none().preserve<counting_analysis>());
    CHECK(a.preserves(opt::key_of<counting_analysis>(), false));
    CHECK(!a.preserves(opt::key_of<cfg_analysis>(), true));

    auto all = opt::preserved_analyses::all();
    all.intersect(opt::preserved_analyses::none().preserve_cfg());
    CHECK(!all.preserves_all());
    CHECK(all.preserves(opt::key_of<cfg_analysis>(), true));
}

ALPINE_TEST(opt, verify_each_names_the_breaking_pass) {
    loaded l(two_functions);
    REQUIRE(l.m != nullptr);
    opt::pass_manager pm;
    pm.add(opt::create_dce());
    pm.add(std::make_unique<breaker>());
    pm.set_verify_each(true);
    auto r = pm.run(*l.m);
    REQUIRE(!r.has_value());
    CHECK(r.error().starts_with("the module is invalid after 'breaker':"));
}

ALPINE_TEST(opt, side_effects) {
    loaded l(R"(
func @f(ptr %p, i32 %n) {
entry:
    %a = load i32, %p
    %b = load.volatile i32, %p
    %c = sdiv i32 %n, 2
    %d = sdiv i32 %n, -1
    %e = udiv i32 %n, 0
    %f = urem i32 %n, -1
    %g = urem i32 %n, %n
    ret
}
)");
    REQUIRE(l.m != nullptr);
    std::vector<bool> effects;
    for (lil::instruction& i : l.m->find_function("f")->entry()->instructions()) {
        effects.push_back(opt::has_side_effects(i));
    }
    CHECK((effects == std::vector<bool>{false, true, false, true, true, false, true, true}));
}

namespace {

lil::basic_block* block_named(lil::function& f, std::string_view name) {
    for (lil::basic_block& b : f.blocks()) {
        if (b.name() == name) {
            return &b;
        }
    }
    return nullptr;
}

lil::instruction* instruction_named(lil::function& f, std::string_view name) {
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

ALPINE_TEST(opt, loop_nest) {
    loaded l(R"(
func @f(i64 %n) {
entry:
    jmp outer(0)
outer(i64 %i):
    %more = icmp.slt i64 %i, %n
    br %more, inner_pre, done
inner_pre:
    jmp inner(0)
inner(i64 %j):
    %j1 = add i64 %j, 1
    %again = icmp.slt i64 %j1, %i
    br %again, inner(%j1), latch
latch:
    %i1 = add i64 %i, 1
    br %more, outer(%i1), done
done:
    ret
dead:
    jmp dead
}
)");
    REQUIRE(l.m != nullptr);
    lil::function& f = *l.m->find_function("f");
    lil::dominator_tree dom(f);
    opt::loop_info loops(f, dom);
    REQUIRE(loops.top_level().size() == usize{1});
    opt::loop* outer = loops.top_level()[0];
    CHECK(outer->header() == block_named(f, "outer"));
    CHECK_EQ(outer->depth(), u32{1});
    CHECK_EQ(outer->blocks().size(), usize{4});
    CHECK(outer->preheader() == block_named(f, "entry"));
    CHECK((outer->latches() == std::vector<lil::basic_block*>{block_named(f, "latch")}));
    CHECK((outer->exits() == std::vector<lil::basic_block*>{block_named(f, "done")}));
    REQUIRE(outer->children().size() == usize{1});
    opt::loop* inner = outer->children()[0];
    CHECK(inner->header() == block_named(f, "inner"));
    CHECK(inner->parent() == outer);
    CHECK_EQ(inner->depth(), u32{2});
    CHECK(inner->preheader() == block_named(f, "inner_pre"));
    CHECK((inner->latches() == std::vector<lil::basic_block*>{block_named(f, "inner")}));
    CHECK((inner->exits() == std::vector<lil::basic_block*>{block_named(f, "latch")}));
    CHECK(outer->contains(inner));
    CHECK(!inner->contains(outer));
    CHECK(loops.loop_for(block_named(f, "inner")) == inner);
    CHECK(loops.loop_for(block_named(f, "latch")) == outer);
    CHECK(loops.loop_for(block_named(f, "done")) == nullptr);
    // An unreachable cycle is not a loop.
    CHECK(loops.loop_for(block_named(f, "dead")) == nullptr);
    CHECK_EQ(loops.depth(block_named(f, "inner")), u32{2});
    CHECK((loops.all() == std::vector<opt::loop*>{outer, inner}));
    CHECK((loops.innermost_first() == std::vector<opt::loop*>{inner, outer}));
}

ALPINE_TEST(opt, loop_without_preheader) {
    // The header has two outside predecessors, and a branch that leaves the loop.
    loaded l(R"(
func @f(i1 %c) {
entry:
    br %c, a, b
a:
    jmp head
b:
    jmp head
head:
    br %c, head, out
out:
    ret
}
)");
    REQUIRE(l.m != nullptr);
    lil::function& f = *l.m->find_function("f");
    lil::dominator_tree dom(f);
    opt::loop_info loops(f, dom);
    REQUIRE(loops.top_level().size() == usize{1});
    CHECK(loops.top_level()[0]->preheader() == nullptr);
    CHECK_EQ(loops.top_level()[0]->blocks().size(), usize{1});
}

ALPINE_TEST(opt, basic_alias_analysis) {
    loaded l(R"(
global @g : i64 = 0
global @h : i64 = 0

extern func @sink(ptr)

func @f(ptr %p, ptr %q, i64 %n) {
entry:
    %a = alloca {i64, i64}
    %b = alloca i64
    %c = alloca i64
    %a8 = ptradd %a, i64 8
    %a4 = ptradd %a, i64 4
    %an = ptradd %a, i64 %n
    %p8 = ptradd %p, i64 8
    call void @sink(ptr %c)
    store i64 1, %a
    store i64 2, %a8
    ret
}
)");
    REQUIRE(l.m != nullptr);
    lil::function& f = *l.m->find_function("f");
    opt::alias_analysis aa(f);
    auto v = [&](std::string_view name) -> const lil::value* {
        if (name == "p") {
            return f.arg(0);
        }
        if (name == "q") {
            return f.arg(1);
        }
        if (name == "g" || name == "h") {
            return l.m->find_global(name);
        }
        return instruction_named(f, name);
    };
    auto alias = [&](std::string_view x, u64 xs, std::string_view y, u64 ys) {
        return aa.alias({v(x), xs}, {v(y), ys});
    };
    using opt::alias_result;
    // Offsets into one object.
    CHECK(alias("a", 8, "a8", 8) == alias_result::no);
    CHECK(alias("a", 8, "a4", 8) == alias_result::may);
    CHECK(alias("a4", 4, "a8", 8) == alias_result::no);
    CHECK(alias("a8", 8, "a8", 8) == alias_result::must);
    CHECK(alias("a", 8, "an", 8) == alias_result::may);
    CHECK(alias("p", 8, "p8", 8) == alias_result::no);
    CHECK(alias("p", 16, "p8", 8) == alias_result::may);
    // Distinct objects.
    CHECK(alias("a", 8, "b", 8) == alias_result::no);
    CHECK(alias("b", 8, "g", 8) == alias_result::no);
    CHECK(alias("g", 8, "h", 8) == alias_result::no);
    // Arguments may point anywhere except to allocas.
    CHECK(alias("p", 8, "q", 8) == alias_result::may);
    CHECK(alias("p", 8, "g", 8) == alias_result::may);
    CHECK(alias("p", 8, "c", 8) == alias_result::no);
    CHECK(alias("an", 8, "p8", 8) == alias_result::no);
    // Escapes: %c is passed to a call, %a and %b are not.
    CHECK(!aa.escapes(v("a")));
    CHECK(!aa.escapes(v("b")));
    CHECK(aa.escapes(v("c")));
    lil::instruction* call = nullptr;
    for (lil::instruction& i : f.entry()->instructions()) {
        if (i.op() == lil::opcode::call) {
            call = &i;
        }
    }
    REQUIRE(call != nullptr);
    CHECK(!aa.call_may_access(*call, {v("a8"), 8}));
    CHECK(aa.call_may_access(*call, {v("c"), 8}));
    CHECK(aa.call_may_access(*call, {v("p"), 8}));
    CHECK(aa.call_may_access(*call, {v("g"), 8}));
    // The locations of accesses.
    const lil::instruction& store = *call->next_node()->next_node();
    opt::memory_location loc = opt::alias_analysis::location_of(store);
    CHECK(loc.pointer == v("a8"));
    CHECK_EQ(loc.size, u64{8});
}

ALPINE_TEST(opt, scalar_evolution) {
    // %i counts up from 2 by 3, %k down from %n by 1; %j is not an induction variable.
    loaded l(R"(
func @f(i64 %n, ptr %p) {
entry:
    jmp head(2, %n, 1)
head(i64 %i, i64 %k, i64 %j):
    %a = shl i64 %i, 2
    %b = add i64 %a, %n
    %c = sub i64 %b, 7
    %d = mul i64 %i, %k
    %i1 = add i64 %i, 3
    %k1 = sub i64 %k, 1
    %j1 = mul i64 %j, 2
    %more = icmp.ult i64 %i1, 20
    br %more, head(%i1, %k1, %j1), done
done:
    ret
}

func @g(i64 %n) {
entry:
    jmp head(0)
head(i64 %i):
    %i1 = add i64 %i, 1
    %more = icmp.slt i64 %i1, %n
    br %more, head(%i1), done
done:
    ret
}
)");
    REQUIRE(l.m != nullptr);
    lil::function& f = *l.m->find_function("f");
    lil::dominator_tree dom(f);
    opt::loop_info loops(f, dom);
    REQUIRE(loops.top_level().size() == usize{1});
    opt::scalar_evolution se(*loops.top_level()[0]);
    REQUIRE(se.canonical());
    CHECK(se.latch() == block_named(f, "head"));
    CHECK(se.exit() == block_named(f, "done"));
    REQUIRE(se.inductions().size() == usize{2});
    lil::basic_block* head = block_named(f, "head");
    const opt::induction* i = se.induction_of(head->params()[0]);
    const opt::induction* k = se.induction_of(head->params()[1]);
    REQUIRE(i != nullptr);
    REQUIRE(k != nullptr);
    CHECK(se.induction_of(head->params()[2]) == nullptr);
    CHECK(i->step == apint(64, 3));
    CHECK(k->step == apint::all_ones(64));
    CHECK(k->init == f.arg(0));

    // %c = 4 * %i + %n - 7.
    std::optional<opt::affine> c = se.evaluate(instruction_named(f, "c"), *i);
    REQUIRE(c.has_value());
    CHECK(c->scale == apint(64, 4));
    CHECK(c->constant == apint::from_i64(64, -7));
    REQUIRE(c->terms.size() == usize{1});
    CHECK(c->terms[0].first == f.arg(0));
    CHECK(c->terms[0].second == apint(64, 1));
    std::optional<opt::affine> a = se.evaluate(instruction_named(f, "a"), *i);
    REQUIRE(a.has_value());
    CHECK(!a->same_offset(*c));
    // %i * %k multiplies two variables, and %k is not invariant with respect to %i.
    CHECK(!se.evaluate(instruction_named(f, "d"), *i).has_value());
    CHECK(!se.evaluate(instruction_named(f, "k1"), *i).has_value());

    // 2, 5, 8, 11, 14, 17 continue; 20 leaves: six trips.
    CHECK(se.trip_count(100) == std::optional<u64>(6));
    CHECK(!se.trip_count(5).has_value());

    // A limit that is not a constant gives no trip count.
    lil::function& g = *l.m->find_function("g");
    lil::dominator_tree gdom(g);
    opt::loop_info gloops(g, gdom);
    opt::scalar_evolution gse(*gloops.top_level()[0]);
    REQUIRE(gse.canonical());
    CHECK(gse.inductions().size() == usize{1});
    CHECK(!gse.trip_count(1000).has_value());
}

ALPINE_TEST(opt, inliner_cost_model) {
    // Sizes for the cost model: allocas and jumps are free, calls count three, the rest one.
    // What a call saves: 3, plus 1 per argument, plus for a constant argument its uses in the
    // callee and 4 more when it decides a branch.
    constexpr std::string_view text = R"(
extern func @print_i64(i64)

; Size 12; %x has three uses, and decides the branch.
func @medium(i64 %x) -> i64 {
entry:
    %big = icmp.sgt i64 %x, 100
    br %big, large, small
large:
    %a = mul i64 %x, 3
    %b = add i64 %a, 1
    %b2 = xor i64 %b, 5
    %b3 = or i64 %b2, 2
    ret %b3
small:
    %c = sub i64 %x, 1
    %d = shl i64 %c, 1
    %d2 = and i64 %d, 255
    %d3 = add i64 %d2, 7
    ret %d3
}

; Size 9, internal, one call.
func @once(i64 %x) -> i64 {
entry:
    call void @print_i64(i64 %x)
    %a = add i64 %x, 1
    %b = mul i64 %a, %a
    %c = sub i64 %b, %x
    %d = xor i64 %c, 5
    %e = or i64 %d, 1
    ret %e
}

; The same, exported.
export func @once_exported(i64 %x) -> i64 {
entry:
    call void @print_i64(i64 %x)
    %a = add i64 %x, 1
    %b = mul i64 %a, %a
    %c = sub i64 %b, %x
    %d = xor i64 %c, 5
    %e = or i64 %d, 1
    ret %e
}

export func @main(i64 %v) -> i64 {
entry:
    %m1 = call i64 @medium(i64 %v)
    %m2 = call i64 @medium(i64 7)
    %o1 = call i64 @once(i64 %v)
    %o2 = call i64 @once_exported(i64 %v)
    %s1 = add i64 %m1, %m2
    %s2 = add i64 %s1, %o1
    %s3 = add i64 %s2, %o2
    ret %s3
}
)";
    auto calls_to = [](lil::function& f, std::string_view callee) {
        usize n = 0;
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& i : b.instructions()) {
                if (i.op() == lil::opcode::call && i.callee()->name() == callee) {
                    ++n;
                }
            }
        }
        return n;
    };
    auto inline_with = [&](opt::inline_params params, auto check) {
        loaded l(text);
        REQUIRE(l.m != nullptr);
        opt::pass_manager pm;
        pm.add(opt::create_inliner(params));
        REQUIRE(pm.run(*l.m).has_value());
        check(*l.m, *l.m->find_function("main"));
    };
    // @medium with a variable costs 12 - 4 = 8; with 7, 12 - 4 - 3 - 4 = 1. @once costs
    // 9 - 4 = 5, and the single-call threshold applies only while it is internal.
    inline_with({.threshold = 3, .single_call_threshold = 5, .cost_model = true},
                [&](lil::module& m, lil::function& main) {
                    CHECK_EQ(calls_to(main, "medium"), usize{1});
                    CHECK_EQ(calls_to(main, "once"), usize{0});
                    CHECK(m.find_function("once") == nullptr);
                    CHECK_EQ(calls_to(main, "once_exported"), usize{1});
                });
    inline_with({.threshold = 0, .single_call_threshold = 4, .cost_model = true},
                [&](lil::module&, lil::function& main) {
                    CHECK_EQ(calls_to(main, "medium"), usize{2});
                    CHECK_EQ(calls_to(main, "once"), usize{1});
                });
    inline_with({.threshold = 8, .single_call_threshold = 0, .cost_model = true},
                [&](lil::module&, lil::function& main) {
                    CHECK_EQ(calls_to(main, "medium"), usize{0});
                    CHECK_EQ(calls_to(main, "once"), usize{0});
                    CHECK_EQ(calls_to(main, "once_exported"), usize{0});
                });
    {
        // A caller is not grown past max_caller_size: main has 9 instructions and @medium 12,
        // so only the first call fits in 24.
        loaded l(text);
        REQUIRE(l.m != nullptr);
        opt::pass_manager pm;
        pm.add(opt::create_inliner({.threshold = 100,
                                    .single_call_threshold = 100,
                                    .max_caller_size = 24,
                                    .cost_model = true}));
        REQUIRE(pm.run(*l.m).has_value());
        lil::function& main = *l.m->find_function("main");
        CHECK_EQ(calls_to(main, "medium"), usize{1});
        CHECK_EQ(calls_to(main, "once") + calls_to(main, "once_exported"), usize{2});
    }
}
