#pragma once

#include "alpine/lil/ir.hpp"

#include <unordered_map>
#include <vector>

namespace alpine::lil {

/// Successor blocks of b, in terminator order. Duplicates are kept.
[[nodiscard]] std::vector<basic_block*> successors(const basic_block* b);

/// Predecessors of every block in f. Blocks with no predecessors map to an empty list.
[[nodiscard]] std::unordered_map<const basic_block*, std::vector<basic_block*>>
predecessors(const function& f);

/// The dominator tree of a function, computed with the Cooper-Harvey-Kennedy algorithm.
class dominator_tree {
public:
    explicit dominator_tree(const function& f);

    /// Blocks reachable from the entry, in reverse post-order.
    [[nodiscard]] const std::vector<basic_block*>& reverse_post_order() const { return rpo_; }
    [[nodiscard]] bool reachable(const basic_block* b) const { return index_.contains(b); }
    /// The immediate dominator, or null for the entry and unreachable blocks.
    [[nodiscard]] basic_block* idom(const basic_block* b) const;
    /// True when every path from the entry to b goes through a. A block dominates itself.
    /// Unreachable blocks are dominated by every block and dominate nothing reachable.
    [[nodiscard]] bool dominates(const basic_block* a, const basic_block* b) const;

private:
    std::vector<basic_block*> rpo_;
    std::unordered_map<const basic_block*, u32> index_;
    std::vector<u32> idom_; ///< By RPO index.
};

} // namespace alpine::lil
