#pragma once

#include "alpine/lil/dominators.hpp"

#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

/// A natural loop: a header that dominates every block of the loop, and the blocks that reach
/// a back edge to the header without passing through it. Loops that share a header are one
/// loop.
class loop {
public:
    [[nodiscard]] lil::basic_block* header() const { return header_; }
    /// The innermost loop that contains this one, or null.
    [[nodiscard]] loop* parent() const { return parent_; }
    [[nodiscard]] const std::vector<loop*>& children() const { return children_; }
    /// 1 for an outermost loop.
    [[nodiscard]] u32 depth() const { return depth_; }

    /// The blocks of the loop and of its inner loops, header first, then in reverse post-order.
    [[nodiscard]] const std::vector<lil::basic_block*>& blocks() const { return blocks_; }
    [[nodiscard]] bool contains(const lil::basic_block* b) const { return members_.contains(b); }
    [[nodiscard]] bool contains(const loop* l) const;
    /// Blocks of the loop that branch to the header.
    [[nodiscard]] const std::vector<lil::basic_block*>& latches() const { return latches_; }
    /// Blocks outside the loop that a block of the loop branches to, without duplicates.
    [[nodiscard]] const std::vector<lil::basic_block*>& exits() const { return exits_; }
    /// The only block outside the loop that branches to the header, if that block has no
    /// other successor. Code placed there runs once before the loop is entered.
    [[nodiscard]] lil::basic_block* preheader() const { return preheader_; }

private:
    friend class loop_info;

    lil::basic_block* header_ = nullptr;
    loop* parent_ = nullptr;
    std::vector<loop*> children_;
    u32 depth_ = 1;
    std::vector<lil::basic_block*> blocks_;
    std::unordered_set<const lil::basic_block*> members_;
    std::vector<lil::basic_block*> latches_;
    std::vector<lil::basic_block*> exits_;
    lil::basic_block* preheader_ = nullptr;
};

/// The loop nest of a function. Unreachable blocks are in no loop.
class loop_info {
public:
    loop_info(const lil::function& f, const lil::dominator_tree& dom);

    /// The outermost loops, in reverse post-order of their headers.
    [[nodiscard]] const std::vector<loop*>& top_level() const { return top_; }
    /// Every loop, outer loops before the loops they contain.
    [[nodiscard]] std::vector<loop*> all() const;
    /// Every loop, inner loops before the loops that contain them.
    [[nodiscard]] std::vector<loop*> innermost_first() const;
    /// The innermost loop that contains b, or null.
    [[nodiscard]] loop* loop_for(const lil::basic_block* b) const;
    /// How many loops contain b.
    [[nodiscard]] u32 depth(const lil::basic_block* b) const;
    [[nodiscard]] bool empty() const { return loops_.empty(); }

private:
    std::vector<std::unique_ptr<loop>> loops_;
    std::vector<loop*> top_;
    std::unordered_map<const lil::basic_block*, loop*> innermost_;
};

} // namespace alpine::opt
