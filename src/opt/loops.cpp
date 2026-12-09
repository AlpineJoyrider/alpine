#include "alpine/opt/loops.hpp"

#include <algorithm>

namespace alpine::opt {

bool loop::contains(const loop* l) const {
    for (; l != nullptr; l = l->parent_) {
        if (l == this) {
            return true;
        }
    }
    return false;
}

loop_info::loop_info(const lil::function& f, const lil::dominator_tree& dom) {
    auto preds = lil::predecessors(f);
    const std::vector<lil::basic_block*>& rpo = dom.reverse_post_order();
    for (lil::basic_block* h : rpo) {
        std::vector<lil::basic_block*> latches;
        for (lil::basic_block* p : preds[h]) {
            if (dom.reachable(p) && dom.dominates(h, p) &&
                std::find(latches.begin(), latches.end(), p) == latches.end()) {
                latches.push_back(p);
            }
        }
        if (latches.empty()) {
            continue;
        }
        auto l = std::make_unique<loop>();
        l->header_ = h;
        l->latches_ = latches;
        l->members_.insert(h);
        std::vector<lil::basic_block*> work(latches.begin(), latches.end());
        while (!work.empty()) {
            lil::basic_block* b = work.back();
            work.pop_back();
            if (!l->members_.insert(b).second) {
                continue;
            }
            for (lil::basic_block* p : preds[b]) {
                if (dom.reachable(p) && !l->members_.contains(p)) {
                    work.push_back(p);
                }
            }
        }
        l->blocks_.push_back(h);
        for (lil::basic_block* b : rpo) {
            if (b != h && l->members_.contains(b)) {
                l->blocks_.push_back(b);
            }
        }
        for (lil::basic_block* b : l->blocks_) {
            for (lil::basic_block* s : lil::successors(b)) {
                if (!l->members_.contains(s) &&
                    std::find(l->exits_.begin(), l->exits_.end(), s) == l->exits_.end()) {
                    l->exits_.push_back(s);
                }
            }
        }
        lil::basic_block* outside = nullptr;
        bool single = true;
        for (lil::basic_block* p : preds[h]) {
            if (l->members_.contains(p)) {
                continue;
            }
            if (outside != nullptr && outside != p) {
                single = false;
            }
            outside = p;
        }
        if (single && outside != nullptr) {
            std::vector<lil::basic_block*> succs = lil::successors(outside);
            if (std::ranges::all_of(succs, [&](lil::basic_block* s) { return s == h; })) {
                l->preheader_ = outside;
            }
        }
        loops_.push_back(std::move(l));
    }
    // Loops with different headers are nested or disjoint: the parent of a loop is the
    // smallest other loop that contains its header.
    for (const auto& l : loops_) {
        loop* best = nullptr;
        for (const auto& other : loops_) {
            if (other.get() != l.get() && other->members_.contains(l->header_) &&
                (best == nullptr || other->members_.size() < best->members_.size())) {
                best = other.get();
            }
        }
        l->parent_ = best;
    }
    // Headers come in reverse post-order, so a parent comes before its children.
    for (const auto& l : loops_) {
        if (l->parent_ == nullptr) {
            top_.push_back(l.get());
        } else {
            l->parent_->children_.push_back(l.get());
        }
    }
    for (loop* l : all()) {
        l->depth_ = l->parent_ == nullptr ? 1 : l->parent_->depth_ + 1;
        for (lil::basic_block* b : l->blocks_) {
            innermost_[b] = l; // inner loops come later and overwrite
        }
    }
}

std::vector<loop*> loop_info::all() const {
    std::vector<loop*> out;
    std::vector<loop*> work(top_.rbegin(), top_.rend());
    while (!work.empty()) {
        loop* l = work.back();
        work.pop_back();
        out.push_back(l);
        work.insert(work.end(), l->children().rbegin(), l->children().rend());
    }
    return out;
}

std::vector<loop*> loop_info::innermost_first() const {
    std::vector<loop*> out = all();
    std::ranges::stable_sort(out,
                             [](const loop* a, const loop* b) { return a->depth() > b->depth(); });
    return out;
}

loop* loop_info::loop_for(const lil::basic_block* b) const {
    auto it = innermost_.find(b);
    return it == innermost_.end() ? nullptr : it->second;
}

u32 loop_info::depth(const lil::basic_block* b) const {
    loop* l = loop_for(b);
    return l == nullptr ? 0 : l->depth();
}

} // namespace alpine::opt
