#include "alpine/lil/dominators.hpp"

#include <algorithm>

namespace alpine::lil {

std::vector<basic_block*> successors(const basic_block* b) {
    std::vector<basic_block*> result;
    instruction* term = b->terminator();
    if (term == nullptr) {
        return result;
    }
    for (usize i = 0; i < term->target_count(); ++i) {
        result.push_back(term->target(i));
    }
    return result;
}

std::unordered_map<const basic_block*, std::vector<basic_block*>> predecessors(const function& f) {
    std::unordered_map<const basic_block*, std::vector<basic_block*>> result;
    for (const basic_block& b : f.blocks()) {
        result[&b];
    }
    for (const basic_block& b : f.blocks()) {
        for (basic_block* s : successors(&b)) {
            result[s].push_back(const_cast<basic_block*>(&b));
        }
    }
    return result;
}

dominator_tree::dominator_tree(const function& f) {
    if (f.is_declaration()) {
        return;
    }
    // Iterative depth-first search for the post-order.
    std::vector<basic_block*> post_order;
    std::unordered_map<const basic_block*, bool> visited;
    struct frame {
        basic_block* block;
        std::vector<basic_block*> succs;
        usize next;
    };
    std::vector<frame> stack;
    stack.push_back({f.entry(), successors(f.entry()), 0});
    visited[f.entry()] = true;
    while (!stack.empty()) {
        frame& top = stack.back();
        if (top.next < top.succs.size()) {
            basic_block* s = top.succs[top.next++];
            if (!visited[s]) {
                visited[s] = true;
                stack.push_back({s, successors(s), 0});
            }
        } else {
            post_order.push_back(top.block);
            stack.pop_back();
        }
    }
    rpo_.assign(post_order.rbegin(), post_order.rend());
    for (u32 i = 0; i < rpo_.size(); ++i) {
        index_.emplace(rpo_[i], i);
    }

    auto preds = predecessors(f);
    constexpr u32 undefined = ~u32{0};
    idom_.assign(rpo_.size(), undefined);
    idom_[0] = 0;
    auto intersect = [&](u32 a, u32 b) {
        while (a != b) {
            while (a > b) {
                a = idom_[a];
            }
            while (b > a) {
                b = idom_[b];
            }
        }
        return a;
    };
    bool changed = true;
    while (changed) {
        changed = false;
        for (u32 i = 1; i < rpo_.size(); ++i) {
            u32 new_idom = undefined;
            for (basic_block* p : preds[rpo_[i]]) {
                auto it = index_.find(p);
                if (it == index_.end() || idom_[it->second] == undefined) {
                    continue;
                }
                new_idom = new_idom == undefined ? it->second : intersect(it->second, new_idom);
            }
            if (new_idom != idom_[i]) {
                idom_[i] = new_idom;
                changed = true;
            }
        }
    }
}

basic_block* dominator_tree::idom(const basic_block* b) const {
    auto it = index_.find(b);
    if (it == index_.end() || it->second == 0) {
        return nullptr;
    }
    return rpo_[idom_[it->second]];
}

bool dominator_tree::dominates(const basic_block* a, const basic_block* b) const {
    auto ib = index_.find(b);
    if (ib == index_.end()) {
        return true;
    }
    auto ia = index_.find(a);
    if (ia == index_.end()) {
        return false;
    }
    u32 target = ia->second;
    u32 current = ib->second;
    while (current > target) {
        current = idom_[current];
    }
    return current == target;
}

} // namespace alpine::lil
