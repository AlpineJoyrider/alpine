// Function specialization (O3): an internal function called with a constant for a parameter
// that decides something (a compare, a switch, a select or branch condition, a shift or
// division amount, or the callee of a call) gets a copy with that parameter replaced by the
// constant, and the calls that pass it call the copy. The simplification passes that follow
// fold the decisions in the copy, and deadargelim removes the parameter.
//
// Calls are grouped by the constants they pass for such parameters. The most common groups
// get copies, up to three per function, for functions of at most max_size instructions, and
// only when not every call passes the same constants (ipsccp handles that case). Calls in a
// copy that call the original function with the copy's constants call the copy instead, so
// recursion stays specialized.

#include "call_graph.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

constexpr usize max_size = 300;
constexpr usize max_copies = 3;

bool is_specializable_constant(const lil::value* v) {
    switch (v->kind()) {
    case lil::value_kind::constant_int:
    case lil::value_kind::constant_float:
    case lil::value_kind::constant_null:
    case lil::value_kind::function:
    case lil::value_kind::global_variable:
        return true;
    default:
        return false;
    }
}

/// Whether a use of a parameter decides something that a constant would fold.
bool decides(const lil::use& u, const lil::value* param) {
    const lil::instruction* i = u.user();
    switch (i->op()) {
    case lil::opcode::icmp:
    case lil::opcode::fcmp:
        return true;
    case lil::opcode::switch_:
    case lil::opcode::br:
    case lil::opcode::select:
        return i->operand(0) == param;
    case lil::opcode::call:
        return i->callee() == param;
    case lil::opcode::udiv:
    case lil::opcode::sdiv:
    case lil::opcode::urem:
    case lil::opcode::srem:
    case lil::opcode::shl:
    case lil::opcode::lshr:
    case lil::opcode::ashr:
        return i->operand(1) == param;
    default:
        return false;
    }
}

/// The constants a call passes for the deciding parameters, by parameter index.
using key = std::vector<std::pair<usize, lil::value*>>;

class specializer final : public module_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "function-specialize"; }

    preserved_analyses run(lil::module& m, analysis_manager&) override {
        std::unordered_set<const lil::value*> refs = detail::referenced_by_initializers(m);
        bool changed = false;
        std::vector<lil::function*> functions = m.functions();
        for (lil::function* f : functions) {
            if (detail::all_calls_known(*f, refs) && !f->signature()->is_variadic()) {
                changed = specialize(m, *f) || changed;
            }
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    static bool specialize(lil::module& m, lil::function& f) {
        usize size = 0;
        for (const lil::basic_block& b : f.blocks()) {
            size += b.instructions().size();
        }
        if (size > max_size) {
            return false;
        }
        std::vector<usize> deciding;
        for (lil::argument* a : f.args()) {
            for (const lil::use* u = a->first_use(); u != nullptr; u = u->next_use()) {
                if (decides(*u, a)) {
                    deciding.push_back(a->index());
                    break;
                }
            }
        }
        if (deciding.empty()) {
            return false;
        }
        // Calls by the constants they pass, in the order each group first appears.
        std::vector<lil::instruction*> calls = detail::calls_of(f);
        std::map<key, usize> index;
        std::vector<std::pair<key, std::vector<lil::instruction*>>> groups;
        for (lil::instruction* call : calls) {
            if (call->parent()->parent() == &f) {
                continue; // recursive calls follow the copy they end up in
            }
            key k;
            for (usize a : deciding) {
                if (is_specializable_constant(call->call_arg(a))) {
                    k.emplace_back(a, call->call_arg(a));
                }
            }
            auto [it, added] = index.try_emplace(k, groups.size());
            if (added) {
                groups.emplace_back(k, std::vector<lil::instruction*>{});
            }
            groups[it->second].second.push_back(call);
        }
        if (groups.size() < 2 && !groups.empty() && groups[0].second.size() == calls.size()) {
            return false; // every call passes the same: ipsccp's job
        }
        std::ranges::stable_sort(
            groups, [](const auto& x, const auto& y) { return x.second.size() > y.second.size(); });
        usize copies = 0;
        for (const auto& [k, group] : groups) {
            if (k.empty() || copies == max_copies) {
                continue;
            }
            lil::function* copy = clone(m, f, k, copies);
            for (lil::instruction* call : group) {
                call->set_operand(0, copy);
            }
            ++copies;
        }
        return copies > 0;
    }

    /// A copy of f with the parameters in k replaced by their constants.
    static lil::function* clone(lil::module& m, lil::function& f, const key& k, usize n) {
        std::string name = std::string(f.name()) + ".spec" + std::to_string(n);
        for (usize s = 1; m.find_global(name) != nullptr; ++s) {
            name = std::string(f.name()) + ".spec" + std::to_string(n) + "." + std::to_string(s);
        }
        lil::function* g = m.create_function(m.intern(name), f.signature(), lil::linkage::internal);
        g->set_location(f.location());
        std::unordered_map<const lil::value*, lil::value*> values;
        for (lil::argument* a : f.args()) {
            values.emplace(a, g->arg(a->index()));
            g->arg(a->index())->set_name(a->name());
        }
        for (const auto& [a, c] : k) {
            values[f.arg(a)] = c;
        }
        std::unordered_map<const lil::basic_block*, lil::basic_block*> blocks;
        for (lil::basic_block& b : f.blocks()) {
            lil::basic_block* copy = g->create_block(b.name());
            copy->set_location(b.location());
            for (lil::block_param* p : b.params()) {
                values.emplace(p, copy->add_param(p->ty(), p->name()));
            }
            blocks.emplace(&b, copy);
        }
        lil::builder bld(m);
        std::vector<lil::instruction*> made;
        for (lil::basic_block& b : f.blocks()) {
            bld.set_insert_point(blocks.at(&b));
            for (lil::instruction& i : b.instructions()) {
                lil::instruction* c = bld.clone(
                    i, [](lil::value* v) { return v; },
                    [&](lil::basic_block* t) { return blocks.at(t); });
                c->set_name(i.name());
                values.emplace(&i, c);
                made.push_back(c);
            }
        }
        // Operands, now that every value has its copy.
        for (lil::instruction* c : made) {
            for (usize o = 0; o < c->operand_count(); ++o) {
                lil::value* v = c->operand(o);
                if (v == nullptr) {
                    continue;
                }
                if (auto it = values.find(v); it != values.end()) {
                    c->set_operand(o, it->second);
                }
            }
        }
        // Recursive calls that pass the same constants stay in the copy.
        for (lil::instruction* c : made) {
            if (c->op() != lil::opcode::call || c->callee() != &f) {
                continue;
            }
            bool same = std::ranges::all_of(
                k, [&](const auto& ac) { return c->call_arg(ac.first) == ac.second; });
            if (same) {
                c->set_operand(0, g);
            }
        }
        return g;
    }
};

} // namespace

std::unique_ptr<module_pass> create_function_specialization() {
    return std::make_unique<specializer>();
}

} // namespace alpine::opt
