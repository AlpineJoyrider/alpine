#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/verifier.hpp"
#include "alpine/opt/pass.hpp"
#include "alpine/opt/passes.hpp"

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

    CHECK((opt::registered_passes() == std::vector<std::string_view>{"cse", "dce", "inline",
                                                                     "instcombine", "mem2reg",
                                                                     "sccp", "simplify-cfg"}));
    CHECK(opt::default_pipeline(opt::level::o2).pass_names() == o1->pass_names());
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
