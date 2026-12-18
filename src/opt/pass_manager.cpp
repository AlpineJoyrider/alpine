#include "alpine/lil/verifier.hpp"
#include "alpine/opt/pass.hpp"
#include "alpine/opt/passes.hpp"

#include <algorithm>
#include <functional>

namespace alpine::opt {

void preserved_analyses::intersect(const preserved_analyses& other) {
    if (other.all_) {
        return;
    }
    if (all_) {
        *this = other;
        return;
    }
    cfg_ = cfg_ && other.cfg_;
    std::erase_if(keys_, [&](analysis_key k) { return !other.keys_.contains(k); });
}

void analysis_manager::invalidate(const lil::function& f, const preserved_analyses& pa) {
    if (pa.preserves_all()) {
        return;
    }
    std::erase_if(cache_, [&](const auto& item) {
        return item.first.first == &f && !pa.preserves(item.first.second, item.second->cfg_only);
    });
}

void analysis_manager::invalidate(const preserved_analyses& pa) {
    if (pa.preserves_all()) {
        return;
    }
    std::erase_if(cache_, [&](const auto& item) {
        return !pa.preserves(item.first.second, item.second->cfg_only);
    });
}

namespace {

/// Runs a function pass on every function definition of a module.
class function_adaptor final : public module_pass {
public:
    explicit function_adaptor(std::unique_ptr<function_pass> pass) : pass_(std::move(pass)) {}

    [[nodiscard]] std::string_view name() const override { return pass_->name(); }

    preserved_analyses run(lil::module& m, analysis_manager& am) override {
        for (lil::function* f : m.functions()) {
            if (!f->is_declaration()) {
                am.invalidate(*f, pass_->run(*f, am));
            }
        }
        // Each function's analyses are already up to date.
        return preserved_analyses::all();
    }

private:
    std::unique_ptr<function_pass> pass_;
};

/// Adds a pass, by name, to a pass manager.
using factory = std::function<void(pass_manager&)>;

template <auto create>
factory function_pass_factory() {
    return [](pass_manager& pm) { pm.add(create()); };
}

const std::map<std::string_view, factory>& registry() {
    static const std::map<std::string_view, factory> passes{
        {"cse", function_pass_factory<create_cse>()},
        {"dce", function_pass_factory<create_dce>()},
        {"deadargelim", [](pass_manager& pm) { pm.add(create_deadargelim()); }},
        {"dse", function_pass_factory<create_dse>()},
        {"globalopt", [](pass_manager& pm) { pm.add(create_globalopt()); }},
        {"function-specialize", [](pass_manager& pm) { pm.add(create_function_specialization()); }},
        {"gvn", function_pass_factory<create_gvn>()},
        {"inline", [](pass_manager& pm) { pm.add(create_inliner()); }},
        {"inline-cost", [](pass_manager& pm) { pm.add(create_inliner(inline_o2)); }},
        {"instcombine", function_pass_factory<create_instcombine>()},
        {"indvars", function_pass_factory<create_indvars>()},
        {"ipsccp", [](pass_manager& pm) { pm.add(create_ipsccp()); }},
        {"jump-threading", function_pass_factory<create_jump_threading>()},
        {"licm", function_pass_factory<create_licm>()},
        {"loop-distribute", function_pass_factory<create_loop_distribute>()},
        {"loop-fusion", function_pass_factory<create_loop_fusion>()},
        {"loop-rotate", function_pass_factory<create_loop_rotate>()},
        {"loop-simplify", function_pass_factory<create_loop_simplify>()},
        {"loop-strength-reduce", function_pass_factory<create_lsr>()},
        {"loop-unroll", [](pass_manager& pm) { pm.add(create_loop_unroll()); }},
        {"loop-unswitch", function_pass_factory<create_loop_unswitch>()},
        {"loop-vectorize", function_pass_factory<create_loop_vectorize>()},
        {"partial-inline", [](pass_manager& pm) { pm.add(create_partial_inliner()); }},
        {"mem2reg", function_pass_factory<create_mem2reg>()},
        {"sccp", function_pass_factory<create_sccp>()},
        {"simplify-cfg", function_pass_factory<create_simplify_cfg>()},
        {"slp-vectorize", function_pass_factory<create_slp_vectorize>()},
        {"sroa", function_pass_factory<create_sroa>()},
        {"tailcallelim", function_pass_factory<create_tailcallelim>()},
    };
    return passes;
}

/// The function simplification pipeline that runs before and after inlining. From O2,
/// tail recursion becomes a loop after instcombine, before GVN.
void add_simplification(pass_manager& pm, level l) {
    pm.add(create_simplify_cfg());
    if (l != level::o1) {
        pm.add(create_sroa());
    }
    pm.add(create_mem2reg());
    pm.add(create_sccp());
    pm.add(create_simplify_cfg());
    pm.add(create_instcombine());
    if (l == level::o1) {
        pm.add(create_cse());
    } else {
        pm.add(create_tailcallelim());
        pm.add(create_gvn());
        pm.add(create_dse());
    }
    pm.add(create_dce());
    pm.add(create_simplify_cfg());
}

/// The loop pipeline of O2 and above, after inlining: rotate loops so their first block always
/// runs, move invariant code out, unswitch (not when optimizing for size), simplify induction
/// variables and delete dead loops, vectorize and unroll (not for size; unroll partially too at
/// O3), clean up, vectorize straight-line code (not for size), and finally strength-reduce what is
/// left in the loops.
void add_loop_passes(pass_manager& pm, level l) {
    bool size = l == level::os || l == level::oz;
    if (l == level::o3) {
        // Before rotation, while loops still test at the top: split recurrences off loops
        // for the vectorizer, then merge neighboring loops over the same range.
        pm.add(create_loop_distribute());
        pm.add(create_loop_fusion());
    }
    pm.add(create_loop_rotate());
    pm.add(create_licm());
    if (!size) {
        pm.add(create_loop_unswitch());
    }
    pm.add(create_indvars());
    if (!size) {
        pm.add(create_loop_vectorize());
        bool o3 = l == level::o3;
        pm.add(create_loop_unroll(o3 ? unroll_budget_large : unroll_budget, o3));
    }
    pm.add(create_sccp());
    pm.add(create_simplify_cfg());
    pm.add(create_instcombine());
    pm.add(create_jump_threading());
    pm.add(create_simplify_cfg());
    pm.add(create_gvn());
    pm.add(create_dse());
    if (!size) {
        pm.add(create_slp_vectorize());
    }
    pm.add(create_lsr());
    pm.add(create_dce());
    pm.add(create_simplify_cfg());
}

std::optional<level> parse_level(std::string_view name) {
    static const std::pair<std::string_view, level> levels[] = {
        {"O0", level::o0}, {"O1", level::o1}, {"O2", level::o2},
        {"O3", level::o3}, {"Os", level::os}, {"Oz", level::oz},
    };
    for (const auto& [text, l] : levels) {
        if (text == name) {
            return l;
        }
    }
    return std::nullopt;
}

void add_level(pass_manager& pm, level l) {
    if (l == level::o0) {
        return;
    }
    // Callees are simplified before they are measured for inlining, and the inlined code is
    // simplified in its new context.
    add_simplification(pm, l);
    if (l != level::o1) {
        // Constants across calls (and at O3, copies of functions for the constants some
        // calls pass), constant and dead globals, and unused parameters, before the inliner
        // measures the callees.
        pm.add(create_ipsccp());
        if (l == level::o3) {
            pm.add(create_function_specialization());
        }
        pm.add(create_globalopt());
        pm.add(create_deadargelim());
        if (l == level::o3) {
            // Early-return tests of functions too big to inline, split off for the inliner.
            pm.add(create_partial_inliner());
        }
    }
    bool small = l == level::os || l == level::oz;
    pm.add(create_inliner(l == level::o1   ? inline_o1
                          : small          ? inline_small
                          : l == level::o3 ? inline_o3
                                           : inline_o2));
    add_simplification(pm, l);
    if (l != level::o1) {
        add_loop_passes(pm, l);
    }
}

} // namespace

void pass_manager::add(std::unique_ptr<function_pass> pass) {
    passes_.push_back(std::make_unique<function_adaptor>(std::move(pass)));
}

std::expected<void, std::string> pass_manager::run(lil::module& m) {
    analysis_manager am;
    for (const auto& pass : passes_) {
        preserved_analyses pa = pass->run(m, am);
        am.invalidate(pa);
        if (verify_each_) {
            diagnostic_engine diags(nullptr);
            if (!lil::verify(m, diags)) {
                return std::unexpected("the module is invalid after '" + std::string(pass->name()) +
                                       "':\n" + diags.render());
            }
        }
    }
    return {};
}

std::vector<std::string_view> pass_manager::pass_names() const {
    std::vector<std::string_view> names;
    for (const auto& pass : passes_) {
        names.push_back(pass->name());
    }
    return names;
}

pass_manager default_pipeline(level l) {
    pass_manager pm;
    add_level(pm, l);
    return pm;
}

std::expected<pass_manager, std::string> parse_pipeline(std::string_view text) {
    pass_manager pm;
    while (!text.empty()) {
        usize comma = text.find(',');
        std::string_view name = text.substr(0, comma);
        text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
        while (!name.empty() && name.front() == ' ') {
            name.remove_prefix(1);
        }
        while (!name.empty() && name.back() == ' ') {
            name.remove_suffix(1);
        }
        if (name.empty()) {
            continue;
        }
        if (auto l = parse_level(name)) {
            add_level(pm, *l);
            continue;
        }
        auto it = registry().find(name);
        if (it == registry().end()) {
            if (name.size() == 2 && name[0] == 'O') {
                return std::unexpected("unknown optimization level '" + std::string(name) +
                                       "' (use O0, O1, O2, O3, Os or Oz)");
            }
            return std::unexpected("unknown pass '" + std::string(name) + "'");
        }
        it->second(pm);
    }
    return pm;
}

std::vector<std::string_view> registered_passes() {
    std::vector<std::string_view> names;
    for (const auto& [name, f] : registry()) {
        names.push_back(name);
    }
    return names;
}

bool has_side_effects(const lil::instruction& i) {
    switch (i.op()) {
    case lil::opcode::store:
        return true;
    case lil::opcode::call: {
        // The built-ins that only read the CPU have no effect.
        const lil::value* callee = i.callee();
        if (callee != nullptr && callee->kind() == lil::value_kind::function) {
            std::string_view name = callee->name();
            return name != lil::cpuid_name && name != lil::xgetbv_name &&
                   name != lil::cpu_at_least_name && name != lil::aarch64_id_reg_name;
        }
        return true;
    }
    case lil::opcode::load:
        return i.has_flag(lil::flag::volatile_);
    case lil::opcode::udiv:
    case lil::opcode::urem:
    case lil::opcode::sdiv:
    case lil::opcode::srem: {
        // Division by zero traps, and so does the signed minimum divided by -1.
        const lil::value* d = i.operand(1);
        if (d->kind() != lil::value_kind::constant_int) {
            return true;
        }
        const apint& v = static_cast<const lil::constant_int*>(d)->get();
        bool is_signed = i.op() == lil::opcode::sdiv || i.op() == lil::opcode::srem;
        return v.is_zero() || (is_signed && v.is_all_ones());
    }
    default:
        return i.is_terminator();
    }
}

} // namespace alpine::opt
