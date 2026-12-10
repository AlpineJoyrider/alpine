#pragma once

// Helpers for interprocedural passes. Private to src/opt.

#include "alpine/lil/ir.hpp"

#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace alpine::opt::detail {

/// The function a call calls, when it calls a definition directly with exactly its signature
/// (not through a pointer, not a declaration, not a mismatched or variadic call).
[[nodiscard]] inline lil::function* direct_callee(const lil::instruction& call) {
    lil::value* callee = call.callee();
    if (callee->kind() != lil::value_kind::function) {
        return nullptr;
    }
    auto* f = static_cast<lil::function*>(callee);
    return f->is_declaration() || call.aux_type() != f->signature() ? nullptr : f;
}

/// The values that global initializers refer to. Those references are not uses.
[[nodiscard]] inline std::unordered_set<const lil::value*>
referenced_by_initializers(const lil::module& m) {
    std::unordered_set<const lil::value*> refs;
    for (const lil::global_variable* g : m.globals()) {
        if (g->init().which == lil::initializer::kind::constant) {
            refs.insert(g->init().constant);
        }
        for (const lil::pointer_fixup& p : g->init().pointers) {
            refs.insert(p.target);
        }
    }
    return refs;
}

/// Whether every caller of f is visible: f is an internal definition, and each of its uses is
/// the callee of a direct call (its address is never taken). Then its parameters, its result
/// and its signature can change together with its calls.
[[nodiscard]] inline bool all_calls_known(const lil::function& f,
                                          const std::unordered_set<const lil::value*>& refs) {
    if (f.linkage() != lil::linkage::internal || f.is_declaration() || refs.contains(&f)) {
        return false;
    }
    for (const lil::use* u = f.first_use(); u != nullptr; u = u->next_use()) {
        const lil::instruction* user = u->user();
        if (user->op() != lil::opcode::call || direct_callee(*user) != &f) {
            return false;
        }
        for (usize a = 0; a < user->call_arg_count(); ++a) {
            if (user->call_arg(a) == &f) {
                return false;
            }
        }
    }
    return true;
}

/// The direct calls of f, in use-list order. Only meaningful when all_calls_known(f).
[[nodiscard]] inline std::vector<lil::instruction*> calls_of(const lil::function& f) {
    std::vector<lil::instruction*> calls;
    for (const lil::use* u = f.first_use(); u != nullptr; u = u->next_use()) {
        calls.push_back(u->user());
    }
    return calls;
}

/// An internal copy of f named name (or name with a number after it, if that is taken), with
/// the given arguments replaced by values throughout the body. The copy keeps f's signature.
lil::function*
clone_function(lil::module& m, const lil::function& f, const std::string& name,
               const std::vector<std::pair<const lil::argument*, lil::value*>>& substitutions = {});

} // namespace alpine::opt::detail
