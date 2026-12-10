// Memory SSA construction and the clobber walker.
//
// Construction is the classic SSA algorithm with memory as one variable: phis go at the
// iterated dominance frontier of the blocks that have defs, then a walk over the dominator tree
// links each access to the version current at its point, keeping a stack of versions.

#include "alpine/opt/memory_ssa.hpp"

#include "memory.hpp"

#include "alpine/lil/printer.hpp"

#include <algorithm>
#include <unordered_set>

namespace alpine::opt {

bool writes_memory(const lil::instruction& i) {
    switch (i.op()) {
    case lil::opcode::store:
    case lil::opcode::call:
        return true;
    case lil::opcode::load:
        return i.has_flag(lil::flag::volatile_);
    default:
        return false;
    }
}

bool reads_memory_only(const lil::instruction& i) {
    return (i.op() == lil::opcode::load && !i.has_flag(lil::flag::volatile_)) ||
           i.op() == lil::opcode::ret;
}

memory_access* memory_ssa::make(memory_access::kind k, lil::basic_block* b, lil::instruction* i) {
    accesses_.push_back(std::make_unique<memory_access>());
    memory_access* a = accesses_.back().get();
    a->kind_ = k;
    a->block_ = b;
    a->inst_ = i;
    a->id_ = k == memory_access::kind::use ? 0 : versions_++;
    return a;
}

namespace {

void add_user(memory_access* user, std::vector<memory_access*>& users) {
    if (std::ranges::find(users, user) == users.end()) {
        users.push_back(user);
    }
}

} // namespace

memory_ssa::memory_ssa(const lil::function& f, const lil::dominator_tree& dom)
    : function_(&f), dom_(dom) {
    lil::basic_block* entry_block = f.entry();
    entry_ = make(memory_access::kind::entry, entry_block, nullptr);
    const std::vector<lil::basic_block*>& rpo = dom.reverse_post_order();
    auto preds = lil::predecessors(f);

    // Dominance frontiers (Cooper, Harvey and Kennedy), for reachable blocks.
    std::unordered_map<const lil::basic_block*, std::vector<lil::basic_block*>> frontier;
    for (lil::basic_block* b : rpo) {
        std::vector<lil::basic_block*> reachable_preds;
        for (lil::basic_block* p : preds[b]) {
            if (dom.reachable(p)) {
                reachable_preds.push_back(p);
            }
        }
        if (reachable_preds.size() < 2) {
            continue;
        }
        for (lil::basic_block* p : reachable_preds) {
            for (lil::basic_block* runner = p; runner != nullptr && runner != dom.idom(b);
                 runner = dom.idom(runner)) {
                std::vector<lil::basic_block*>& df = frontier[runner];
                if (std::ranges::find(df, b) == df.end()) {
                    df.push_back(b);
                }
            }
        }
    }

    // Phis at the iterated frontier of the blocks with defs.
    std::vector<lil::basic_block*> work;
    for (lil::basic_block* b : rpo) {
        if (std::ranges::any_of(b->instructions(),
                                [](const lil::instruction& i) { return writes_memory(i); })) {
            work.push_back(b);
        }
    }
    std::unordered_set<const lil::basic_block*> has_def(work.begin(), work.end());
    while (!work.empty()) {
        lil::basic_block* b = work.back();
        work.pop_back();
        for (lil::basic_block* y : frontier[b]) {
            if (!phis_.contains(y)) {
                phis_[y] = nullptr; // created below, in reverse post-order
                if (!has_def.contains(y)) {
                    has_def.insert(y);
                    work.push_back(y);
                }
            }
        }
    }
    for (lil::basic_block* b : rpo) {
        auto it = phis_.find(b);
        if (it != phis_.end()) {
            it->second = make(memory_access::kind::phi, b, nullptr);
        }
    }

    // Children in the dominator tree, in reverse post-order.
    std::unordered_map<const lil::basic_block*, std::vector<lil::basic_block*>> children;
    for (lil::basic_block* b : rpo) {
        if (lil::basic_block* parent = dom.idom(b)) {
            children[parent].push_back(b);
        }
    }

    // Renaming: an explicit stack of (block, version on entry).
    struct frame {
        lil::basic_block* block;
        memory_access* version;
    };
    std::vector<frame> stack{{entry_block, entry_}};
    while (!stack.empty()) {
        auto [b, version] = stack.back();
        stack.pop_back();
        if (memory_access* phi = phi_of(b)) {
            version = phi;
        }
        for (lil::instruction& i : b->instructions()) {
            bool def = writes_memory(i);
            if (!def && !reads_memory_only(i)) {
                continue;
            }
            memory_access* a =
                make(def ? memory_access::kind::def : memory_access::kind::use, b, &i);
            a->defining_ = version;
            add_user(a, version->users_);
            by_instruction_[&i] = a;
            if (def) {
                version = a;
            }
        }
        ends_[b] = version;
        for (lil::basic_block* s : lil::successors(b)) {
            if (memory_access* phi = phi_of(s)) {
                phi->incoming_.push_back(version);
                phi->incoming_blocks_.push_back(b);
                add_user(phi, version->users_);
            }
        }
        auto kids = children.find(b);
        if (kids != children.end()) {
            for (auto it = kids->second.rbegin(); it != kids->second.rend(); ++it) {
                stack.push_back({*it, version});
            }
        }
    }
}

memory_access* memory_ssa::access_of(const lil::instruction* i) const {
    auto it = by_instruction_.find(i);
    return it == by_instruction_.end() ? nullptr : it->second;
}

memory_access* memory_ssa::phi_of(const lil::basic_block* b) const {
    auto it = phis_.find(b);
    return it == phis_.end() ? nullptr : it->second;
}

memory_access* memory_ssa::at_end(const lil::basic_block* b) const {
    auto it = ends_.find(b);
    return it == ends_.end() ? nullptr : it->second;
}

namespace {

constexpr usize walk_budget = 512;

} // namespace

bool memory_ssa::fixed_over(const lil::value* v, const lil::basic_block* b) const {
    const lil::basic_block* home = nullptr;
    if (v->kind() == lil::value_kind::instruction) {
        home = static_cast<const lil::instruction*>(v)->parent();
    } else if (v->kind() == lil::value_kind::block_param) {
        home = static_cast<const lil::block_param*>(v)->parent();
    } else {
        return true;
    }
    return home != b && dom_.dominates(home, b);
}

memory_access* memory_ssa::clobbering(memory_access* version, const memory_location& loc,
                                      const alias_analysis& aa) const {
    std::vector<memory_access*> visiting;
    usize budget = walk_budget;
    memory_access* found = walk(version, loc, aa, visiting, budget);
    return found == nullptr ? version : found;
}

/// Returns null when the walk only came back around to a phi it is inside (a cycle that
/// writes nothing to loc), which the caller then ignores.
memory_access* memory_ssa::walk(memory_access* version, const memory_location& loc,
                                const alias_analysis& aa, std::vector<memory_access*>& visiting,
                                usize& budget) const {
    while (true) {
        if (budget == 0) {
            return version;
        }
        --budget;
        switch (version->which()) {
        case memory_access::kind::entry:
            return version;
        case memory_access::kind::use:
            version = version->defining();
            continue;
        case memory_access::kind::def: {
            const lil::instruction& i = *version->inst();
            bool clobbers = i.op() == lil::opcode::load // volatile
                                ? aa.alias(alias_analysis::location_of(i), loc) != alias_result::no
                                : detail::may_write(i, loc, aa);
            if (clobbers) {
                return version;
            }
            version = version->defining();
            continue;
        }
        case memory_access::kind::phi: {
            if (std::ranges::find(visiting, version) != visiting.end()) {
                return nullptr;
            }
            if (loc.pointer == nullptr || !fixed_over(loc.pointer, version->block())) {
                return version;
            }
            visiting.push_back(version);
            memory_access* result = nullptr;
            for (memory_access* in : version->incoming()) {
                memory_access* r = walk(in, loc, aa, visiting, budget);
                if (r == nullptr) {
                    continue;
                }
                if (result == nullptr) {
                    result = r;
                } else if (result != r) {
                    result = version;
                    break;
                }
            }
            visiting.pop_back();
            return result;
        }
        }
    }
}

std::string memory_ssa::print() const {
    std::string text = lil::print(*function_);
    std::vector<std::string> lines;
    for (usize start = 0; start < text.size();) {
        usize end = text.find('\n', start);
        lines.push_back(text.substr(start, end - start));
        start = end == std::string::npos ? text.size() : end + 1;
    }
    // The printer writes the header, then each block's label and one line per instruction.
    std::unordered_map<const lil::basic_block*, std::string> labels;
    {
        usize line = 1;
        for (const lil::basic_block& b : function_->blocks()) {
            std::string label = lines[line];
            label = label.substr(0, label.find_first_of("(:"));
            labels[&b] = label;
            line += 1 + b.instructions().size();
        }
    }
    auto name = [&](const memory_access* a) {
        return a->is_entry() ? std::string("entry") : std::to_string(a->id());
    };
    std::string out = lines[0] + "\n";
    usize line = 1;
    for (const lil::basic_block& b : function_->blocks()) {
        out += lines[line++] + "\n";
        if (const memory_access* phi = phi_of(&b)) {
            out += "    ; " + name(phi) + " = phi(";
            for (usize n = 0; n < phi->incoming().size(); ++n) {
                out += n == 0 ? "" : ", ";
                out += labels[phi->incoming_blocks()[n]] + ": " + name(phi->incoming()[n]);
            }
            out += ")\n";
        }
        for (const lil::instruction& i : b.instructions()) {
            if (const memory_access* a = access_of(&i)) {
                out += a->is_def() ? "    ; " + name(a) + " = def(" + name(a->defining()) + ")\n"
                                   : "    ; use(" + name(a->defining()) + ")\n";
            }
            out += lines[line++] + "\n";
        }
    }
    for (; line < lines.size(); ++line) {
        if (!lines[line].empty()) {
            out += lines[line] + "\n";
        }
    }
    return out;
}

} // namespace alpine::opt
