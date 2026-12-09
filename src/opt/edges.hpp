#pragma once

// Helpers for passes that rewrite terminators. Private to src/opt.

#include "alpine/lil/ir.hpp"

#include <vector>

namespace alpine::opt::detail {

/// One outgoing edge of a terminator, with its arguments copied out.
struct edge {
    lil::basic_block* block = nullptr;
    std::vector<lil::value*> args;
};

[[nodiscard]] std::vector<edge> edges_of(const lil::instruction& term);

[[nodiscard]] inline bool same_edge(const edge& a, const edge& b) {
    return a.block == b.block && a.args == b.args;
}

/// Replaces term with a terminator of the same kind (br or switch, keeping the condition and
/// case values) built from edges, or with a jmp when there is only one edge. Keeps the
/// location. Returns the new terminator.
lil::instruction* replace_terminator(lil::instruction* term, const std::vector<edge>& edges);

} // namespace alpine::opt::detail
