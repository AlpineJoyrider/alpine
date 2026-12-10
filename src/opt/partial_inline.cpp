// Partial inlining (O3): a function that starts with a quick test and returns early on one
// side keeps only that test and the early return; the rest becomes a call to an internal copy
// of the whole function. The function is then small enough for the inliner, so callers get the
// test inline and only call when the slow path runs.
//
//   f(args):                        f(args):
//     entry: ...; br %c, out, slow     entry: ...; br %c, out, slow.call
//     out: ...; ret %v                 out: ...; ret %v
//     slow: (the rest)                 slow.call: %r = call f.outlined(args); ret %r
//
// The copy is marked `noinline`. It recomputes the entry block, so it must have no side effects
// (loads are fine: nothing runs between the two). The early-return block may only be reached from
// the entry and must be free of side effects too. Functions qualify when the inliner would not take
// them whole (bigger than its threshold, or its single-call threshold for an internal function
// called once) or when they call themselves, which the inliner never inlines: a recursive
// function's base case is then tested before each recursive call.

#include "call_graph.hpp"
#include "edges.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

/// Most instructions in the entry block and in the early-return block together.
constexpr usize max_kept = 12;

bool pure(const lil::instruction& i) {
    if (i.is_terminator()) {
        return true;
    }
    if (i.op() == lil::opcode::alloca || i.op() == lil::opcode::call) {
        return false;
    }
    if (i.op() == lil::opcode::load) {
        return !i.has_flag(lil::flag::volatile_);
    }
    return !has_side_effects(i);
}

usize size_of(const lil::function& f) {
    usize n = 0;
    for (const lil::basic_block& b : f.blocks()) {
        n += b.instructions().size();
    }
    return n;
}

bool calls_itself(const lil::function& f) {
    for (const lil::use* u = f.first_use(); u != nullptr; u = u->next_use()) {
        if (u->user()->parent()->parent() == &f) {
            return true;
        }
    }
    return false;
}

class partial_inliner final : public module_pass {
public:
    explicit partial_inliner(inline_params params) : params_(params) {}

    [[nodiscard]] std::string_view name() const override { return "partial-inline"; }

    preserved_analyses run(lil::module& m, analysis_manager&) override {
        bool changed = false;
        std::vector<lil::function*> functions = m.functions();
        for (lil::function* f : functions) {
            changed = split(m, *f) || changed;
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    inline_params params_;

    bool split(lil::module& m, lil::function& f) {
        if (f.is_declaration() || f.signature()->is_variadic() || !has_direct_call(f)) {
            return false;
        }
        usize size = size_of(f);
        bool recursive = calls_itself(f);
        if (!recursive && (size <= params_.threshold ||
                           (single_call(f) && size <= params_.single_call_threshold))) {
            return false; // the inliner takes it whole
        }
        lil::basic_block* entry = f.entry();
        lil::instruction* term = entry->terminator();
        if (term == nullptr || term->op() != lil::opcode::br) {
            return false;
        }
        // Which side returns early.
        lil::basic_block* out = nullptr;
        lil::basic_block* slow = nullptr;
        for (usize t = 0; t < 2; ++t) {
            lil::basic_block* b = term->target(t);
            lil::basic_block* other = term->target(1 - t);
            if (b != other && returns_early(f, b, entry)) {
                out = b;
                slow = other;
                break;
            }
        }
        if (out == nullptr ||
            entry->instructions().size() + out->instructions().size() > max_kept) {
            return false;
        }
        for (const lil::instruction& i : entry->instructions()) {
            if (!pure(i)) {
                return false;
            }
        }
        if (f.is_noinline()) {
            return false;
        }
        lil::function* g = detail::clone_function(m, f, std::string(f.name()) + ".outlined");
        // The copy stays out of line: inlining it back into f, its only caller, would undo
        // the split.
        g->set_noinline(true);
        // The slow side calls the copy.
        lil::basic_block* call_block =
            f.create_block(m.intern(std::string(slow->name()) + ".call"));
        call_block->set_location(slow->location());
        lil::builder b(m);
        b.set_insert_point(call_block);
        b.set_location(term->location());
        std::vector<lil::value*> args(f.args().begin(), f.args().end());
        lil::instruction* r = b.call(g, args);
        b.ret(f.return_type()->is_void() ? nullptr : r);
        std::vector<detail::edge> edges = detail::edges_of(*term);
        for (detail::edge& e : edges) {
            if (e.block == slow) {
                e = {call_block, {}};
            }
        }
        detail::replace_terminator(term, edges);
        delete_unreachable(f);
        return true;
    }

    /// Whether b is entered only from entry, has no side effects, and returns.
    static bool returns_early(const lil::function& f, const lil::basic_block* b,
                              const lil::basic_block* entry) {
        if (b == entry || b->terminator() == nullptr || b->terminator()->op() != lil::opcode::ret) {
            return false;
        }
        for (const lil::instruction& i : b->instructions()) {
            if (!pure(i)) {
                return false;
            }
        }
        for (const lil::basic_block& x : f.blocks()) {
            if (&x == entry) {
                continue;
            }
            for (const lil::basic_block* s : lil::successors(&x)) {
                if (s == b) {
                    return false;
                }
            }
        }
        return true;
    }

    /// Whether f is internal and called once, which the inliner allows a bigger size for.
    static bool single_call(const lil::function& f) {
        if (f.linkage() != lil::linkage::internal) {
            return false;
        }
        usize calls = 0;
        for (const lil::use* u = f.first_use(); u != nullptr; u = u->next_use()) {
            ++calls;
        }
        return calls == 1;
    }

    static bool has_direct_call(const lil::function& f) {
        for (const lil::use* u = f.first_use(); u != nullptr; u = u->next_use()) {
            const lil::instruction* user = u->user();
            if (user->op() == lil::opcode::call && detail::direct_callee(*user) == &f) {
                return true;
            }
        }
        return false;
    }

    /// Deletes the blocks no longer reachable from the entry, with everything in them.
    static void delete_unreachable(lil::function& f) {
        std::unordered_set<const lil::basic_block*> reached{f.entry()};
        std::vector<lil::basic_block*> work{f.entry()};
        while (!work.empty()) {
            lil::basic_block* b = work.back();
            work.pop_back();
            for (lil::basic_block* s : lil::successors(b)) {
                if (reached.insert(s).second) {
                    work.push_back(s);
                }
            }
        }
        std::vector<lil::basic_block*> dead;
        for (lil::basic_block& b : f.blocks()) {
            if (!reached.contains(&b)) {
                dead.push_back(&b);
            }
        }
        for (lil::basic_block* b : dead) {
            for (lil::instruction& i : b->instructions()) {
                for (usize n = 0; n < i.operand_count(); ++n) {
                    i.set_operand(n, nullptr);
                }
            }
        }
        for (lil::basic_block* b : dead) {
            while (lil::instruction* i = b->instructions().back()) {
                i->erase_from_parent();
            }
            f.blocks().remove(b);
        }
    }
};

} // namespace

std::unique_ptr<module_pass> create_partial_inliner(inline_params params) {
    return std::make_unique<partial_inliner>(params);
}

} // namespace alpine::opt
