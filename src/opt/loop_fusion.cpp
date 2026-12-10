// Loop distribution and loop fusion (O3), on innermost loops in the shape loops have before
// rotation: a header that only tests an induction variable against a loop-invariant bound,
//
//   header(i): %c = icmp.<p> i, %n; br %c, body, exit
//
// a single latch that jumps back with the next value, and no value used after the loop.
//
// "loop-distribute" splits a loop whose body is one block into several loops over the same
// range, one for each group of stores that do not depend on each other, when that separates a
// store that depends on an earlier trip (a recurrence, which the loop vectorizer cannot handle)
// from stores that do not. Each store takes the instructions it needs; pure ones are copied
// into every loop that needs them, and stores that share a load stay together.
//
// "loop-fusion" does the opposite for two loops over the same range that run one after the
// other with nothing in between: the second body runs right after the first in each trip,
// which saves the loop overhead and keeps the values the second loop reads from memory hot.
// It leaves a loop with a recurrence and one without apart, since that is what distribution
// separated.
//
// Both change the order of memory accesses between trips: running all of loop A before loop B,
// instead of trip by trip, moves the accesses of A in later trips ahead of those of B in
// earlier trips. That is allowed when no such pair touches the same bytes: alias analysis says
// the two never overlap, or both addresses are base + stride * i + offset with the same base
// and stride, and the offsets keep the later trips of A clear of B.

#include "edges.hpp"
#include "loop_utils.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/alias.hpp"
#include "alpine/opt/passes.hpp"
#include "alpine/opt/scev.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

/// A load or store of a loop, with its address as base + scale * iv + constant + terms when
/// it has that form.
struct access {
    lil::instruction* inst = nullptr;
    usize position = 0; ///< Order in the loop's blocks.
    memory_location loc;
    lil::value* base = nullptr; ///< Null when the address is not affine.
    i64 scale = 0;
    i64 constant = 0;
    std::vector<std::pair<lil::value*, apint>> terms;

    [[nodiscard]] bool is_store() const { return inst->op() == lil::opcode::store; }
    [[nodiscard]] bool same_line(const access& o) const {
        if (base == nullptr || base != o.base || scale != o.scale ||
            terms.size() != o.terms.size()) {
            return false;
        }
        return affine{apint::zero(64), apint::zero(64), terms}.same_terms(
            affine{apint::zero(64), apint::zero(64), o.terms});
    }
};

/// A loop in the shape above.
struct shape {
    loop* l = nullptr;
    lil::basic_block* header = nullptr;
    lil::basic_block* body = nullptr; ///< The header's successor inside the loop.
    lil::basic_block* exit = nullptr;
    std::vector<lil::value*> exit_args; ///< Loop-invariant.
    lil::basic_block* latch = nullptr;
    lil::block_param* iv = nullptr;
    lil::value* init = nullptr;
    i64 step = 0;
    lil::instruction* compare = nullptr;
    bool body_on_true = true;
    lil::instruction* next = nullptr; ///< The value the latch passes back.
    std::vector<access> accesses;
};

lil::instruction* as_instruction(lil::value* v) {
    return v->kind() == lil::value_kind::instruction ? static_cast<lil::instruction*>(v) : nullptr;
}

bool invariant(const lil::value* v, const loop& l) {
    return !detail::defined_in(v, l);
}

/// Fills a's address form from its pointer, walking ptradds back to an invariant base.
void describe(access& a, const loop& l, const scalar_evolution& se, const induction& iv) {
    lil::value* p = a.inst->operand(a.is_store() ? 1 : 0);
    u32 w = iv.param->ty()->integer_width();
    if (w > 64) {
        return;
    }
    i64 scale = 0;
    i64 constant = 0;
    std::vector<std::pair<lil::value*, apint>> terms;
    while (!invariant(p, l)) {
        lil::instruction* add = as_instruction(p);
        if (add == nullptr || add->op() != lil::opcode::ptradd) {
            return;
        }
        std::optional<affine> step = se.evaluate(add->operand(1), iv);
        if (!step) {
            return;
        }
        scale += step->scale.sext_or_trunc(64).low_i64();
        constant += step->constant.sext_or_trunc(64).low_i64();
        for (const auto& term : step->terms) {
            auto it =
                std::ranges::find_if(terms, [&](const auto& t) { return t.first == term.first; });
            if (it != terms.end()) {
                it->second = it->second.add(term.second);
            } else {
                terms.push_back(term);
            }
        }
        p = add->operand(0);
    }
    a.base = p;
    a.scale = scale;
    a.constant = constant;
    a.terms = std::move(terms);
}

/// Whether running a in trips at least d0 later than b, and before b, can not change what
/// either reads or writes: they are not both loads, and never touch the same bytes in those
/// trips.
bool reorder_safe(const access& a, const access& b, i64 step, i64 d0, const alias_analysis& aa) {
    if (!a.is_store() && !b.is_store()) {
        return true;
    }
    if (aa.alias(a.loc, b.loc) == alias_result::no) {
        return true;
    }
    if (!a.same_line(b) || a.loc.size == 0 || b.loc.size == 0) {
        return false;
    }
    i64 stride = a.scale * step;
    i64 sa = static_cast<i64>(a.loc.size);
    i64 sb = static_cast<i64>(b.loc.size);
    if (stride > 0) {
        return a.constant + d0 * stride >= b.constant + sb;
    }
    if (stride < 0) {
        return a.constant + d0 * stride + sa <= b.constant;
    }
    return a.constant + sa <= b.constant || b.constant + sb <= a.constant;
}

/// Whether a store of these accesses may touch bytes that another access touches in another
/// trip: two accesses of the same bytes in the same trip, moving along the array, are fine.
bool recurrent(const std::vector<const access*>& accesses, const alias_analysis& aa) {
    for (const access* x : accesses) {
        if (!x->is_store()) {
            continue;
        }
        for (const access* y : accesses) {
            if (x == y || aa.alias(x->loc, y->loc) == alias_result::no) {
                continue;
            }
            bool same = x->same_line(*y) && x->scale != 0 && x->constant == y->constant &&
                        x->loc.size == y->loc.size;
            if (!same) {
                return true;
            }
        }
    }
    return false;
}

std::optional<shape> recognize(loop& l) {
    if (!l.children().empty() || l.latches().size() != 1 || l.exits().size() != 1 ||
        l.preheader() == nullptr) {
        return std::nullopt;
    }
    scalar_evolution se(l);
    lil::basic_block* h = l.header();
    if (!se.canonical() || h->params().size() != 1 || h->instructions().size() != 2) {
        return std::nullopt;
    }
    shape s;
    s.l = &l;
    s.header = h;
    s.latch = l.latches().front();
    s.iv = h->params().front();
    const induction* iv = se.induction_of(s.iv);
    if (iv == nullptr || !s.iv->ty()->is_integer() || s.iv->ty()->integer_width() > 64) {
        return std::nullopt;
    }
    s.init = iv->init;
    s.step = iv->step.sext_or_trunc(64).low_i64();
    lil::instruction* term = h->terminator();
    s.compare = &*h->instructions().begin();
    if (term->op() != lil::opcode::br || term->operand(0) != s.compare ||
        s.compare->op() != lil::opcode::icmp || s.compare->operand(0) != s.iv ||
        !invariant(s.compare->operand(1), l) || s.compare->use_count() != 1) {
        return std::nullopt;
    }
    std::vector<detail::edge> edges = detail::edges_of(*term);
    if (edges.size() != 2) {
        return std::nullopt;
    }
    s.body_on_true = l.contains(edges[0].block);
    const detail::edge& in = edges[s.body_on_true ? 0 : 1];
    const detail::edge& out = edges[s.body_on_true ? 1 : 0];
    s.body = in.block;
    s.exit = out.block;
    s.exit_args = out.args;
    if (l.contains(s.exit) || !in.args.empty() ||
        !std::ranges::all_of(s.exit_args, [&](lil::value* v) { return invariant(v, l); })) {
        return std::nullopt;
    }
    lil::instruction* back = s.latch->terminator();
    if (back->op() != lil::opcode::jmp || back->target(0) != h) {
        return std::nullopt;
    }
    s.next = as_instruction(detail::edges_of(*back).front().args.front());
    if (s.next == nullptr || !l.contains(s.next->parent())) {
        return std::nullopt;
    }
    // Nothing leaves the loop but control, and memory is only loaded and stored.
    usize position = 0;
    for (lil::basic_block* b : l.blocks()) {
        for (lil::instruction& i : b->instructions()) {
            for (const lil::use* u = i.first_use(); u != nullptr; u = u->next_use()) {
                if (!l.contains(u->user()->parent())) {
                    return std::nullopt;
                }
            }
            ++position;
            if (i.op() == lil::opcode::load || i.op() == lil::opcode::store) {
                if (i.has_flag(lil::flag::volatile_)) {
                    return std::nullopt;
                }
                access a;
                a.inst = &i;
                a.position = position;
                a.loc = alias_analysis::location_of(i);
                describe(a, l, se, *iv);
                s.accesses.push_back(std::move(a));
            } else if (i.op() == lil::opcode::alloca ||
                       (!i.is_terminator() && has_side_effects(i))) {
                return std::nullopt;
            }
        }
    }
    for (const lil::use* u = s.iv->first_use(); u != nullptr; u = u->next_use()) {
        if (!l.contains(u->user()->parent())) {
            return std::nullopt;
        }
    }
    return s;
}

std::vector<const access*> pointers(const std::vector<access>& accesses) {
    std::vector<const access*> out;
    for (const access& a : accesses) {
        out.push_back(&a);
    }
    return out;
}

// ---- Distribution --------------------------------------------------------------------------

/// A group of stores that stay in one loop, with the loads they read.
struct partition {
    std::vector<const access*> accesses;
    std::unordered_set<const lil::instruction*> needs; ///< Instructions of the body it uses.
    usize first = 0;                                   ///< Position of its first access.
    bool recurrent = false;

    void absorb(partition& other) {
        accesses.insert(accesses.end(), other.accesses.begin(), other.accesses.end());
        needs.insert(other.needs.begin(), other.needs.end());
        first = std::min(first, other.first);
        other.accesses.clear();
        other.needs.clear();
    }
};

class loop_distribute final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "loop-distribute"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        bool changed = detail::canonicalize_loops(f);
        bool again = true;
        while (again) {
            again = false;
            lil::dominator_tree dom(f);
            loop_info loops(f, dom);
            alias_analysis aa(f);
            for (loop* l : loops.innermost_first()) {
                std::optional<shape> s = recognize(*l);
                if (s && distribute(*s, aa)) {
                    again = true;
                    changed = true;
                    detail::canonicalize_loops(f);
                    break;
                }
            }
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    static bool distribute(shape& s, const alias_analysis& aa) {
        if (s.l->blocks().size() != 2 || s.body != s.latch) {
            return false;
        }
        // One partition per store, with what it needs; stores that share a load merge.
        std::vector<partition> parts;
        std::unordered_map<const lil::instruction*, usize> owner; // load -> partition
        std::unordered_map<const lil::instruction*, const access*> access_of;
        for (const access& a : s.accesses) {
            access_of[a.inst] = &a;
        }
        for (const access& a : s.accesses) {
            if (!a.is_store()) {
                continue;
            }
            usize index = parts.size();
            parts.push_back({{&a}, {}, a.position, false});
            std::vector<lil::instruction*> work{a.inst};
            while (!work.empty()) {
                lil::instruction* i = work.back();
                work.pop_back();
                if (!parts[index].needs.insert(i).second) {
                    continue;
                }
                if (i->op() == lil::opcode::load) {
                    auto [it, fresh] = owner.try_emplace(i, index);
                    if (fresh) {
                        parts[index].accesses.push_back(access_of.at(i));
                        parts[index].first =
                            std::min(parts[index].first, access_of.at(i)->position);
                    } else if (it->second != index) {
                        usize other = it->second;
                        parts[other].absorb(parts[index]);
                        for (auto& [load, p] : owner) {
                            if (p == index) {
                                p = other;
                            }
                        }
                        index = other;
                    }
                }
                for (usize n = 0; n < i->operand_count(); ++n) {
                    lil::instruction* op = as_instruction(i->operand(n));
                    if (op != nullptr && op->parent() == s.body) {
                        work.push_back(op);
                    }
                }
            }
        }
        std::erase_if(parts, [](const partition& p) { return p.accesses.empty(); });
        if (parts.size() < 2) {
            return false;
        }
        // Order by first access, and merge partitions until each may run before the next.
        bool merged = true;
        while (merged) {
            merged = false;
            std::ranges::sort(parts, {}, &partition::first);
            for (usize x = 0; x < parts.size() && !merged; ++x) {
                for (usize y = x + 1; y < parts.size() && !merged; ++y) {
                    if (!independent(parts[x], parts[y], s.step, aa)) {
                        parts[x].absorb(parts[y]);
                        parts.erase(parts.begin() + static_cast<std::ptrdiff_t>(y));
                        merged = true;
                    }
                }
            }
        }
        for (partition& p : parts) {
            p.recurrent = recurrent(p.accesses, aa);
        }
        // Neighbors of the same kind run together.
        for (usize x = 0; x + 1 < parts.size();) {
            if (parts[x].recurrent == parts[x + 1].recurrent) {
                parts[x].absorb(parts[x + 1]);
                parts.erase(parts.begin() + static_cast<std::ptrdiff_t>(x + 1));
            } else {
                ++x;
            }
        }
        if (parts.size() < 2) {
            return false;
        }
        // Copies of the loop for every partition after the first, chained on the exits.
        lil::basic_block* previous = s.header;
        std::vector<std::pair<lil::basic_block*, std::unordered_set<const lil::instruction*>>>
            bodies;
        for (usize n = 1; n < parts.size(); ++n) {
            detail::loop_copy copy = detail::clone_loop(*s.l, ".d" + std::to_string(n));
            std::unordered_set<const lil::instruction*> keep;
            for (const lil::instruction* i : parts[n].needs) {
                keep.insert(static_cast<lil::instruction*>(copy.values.at(i)));
            }
            keep.insert(static_cast<lil::instruction*>(copy.values.at(s.next)));
            lil::basic_block* header = copy.blocks.at(s.header);
            chain(previous, s.exit, header, s.init);
            previous = header;
            bodies.emplace_back(copy.blocks.at(s.body), std::move(keep));
        }
        std::unordered_set<const lil::instruction*> keep(parts[0].needs.begin(),
                                                         parts[0].needs.end());
        keep.insert(s.next);
        bodies.emplace_back(s.body, std::move(keep));
        for (auto& [body, kept] : bodies) {
            prune(body, kept);
        }
        return true;
    }

    /// Whether every access of a may move ahead of the accesses of b in earlier trips (and
    /// in the same trip, for those of b that come first).
    static bool independent(const partition& a, const partition& b, i64 step,
                            const alias_analysis& aa) {
        for (const access* x : a.accesses) {
            for (const access* y : b.accesses) {
                i64 d0 = y->position < x->position ? 0 : 1;
                if (!reorder_safe(*x, *y, step, d0, aa)) {
                    return false;
                }
            }
        }
        return true;
    }

    /// Makes from's exit edge to exit go to header, passing init.
    static void chain(lil::basic_block* from, lil::basic_block* exit, lil::basic_block* header,
                      lil::value* init) {
        std::vector<detail::edge> edges = detail::edges_of(*from->terminator());
        for (detail::edge& e : edges) {
            if (e.block == exit) {
                e = {header, {init}};
            }
        }
        detail::replace_terminator(from->terminator(), edges);
    }

    /// Deletes the instructions of body that are not kept, other than the terminator.
    static void prune(lil::basic_block* body,
                      const std::unordered_set<const lil::instruction*>& keep) {
        std::vector<lil::instruction*> doomed;
        for (lil::instruction& i : body->instructions()) {
            if (!i.is_terminator() && !keep.contains(&i)) {
                doomed.push_back(&i);
            }
        }
        for (auto it = doomed.rbegin(); it != doomed.rend(); ++it) {
            (*it)->erase_from_parent();
        }
    }
};

// ---- Fusion --------------------------------------------------------------------------------

class loop_fusion final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "loop-fusion"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        bool changed = detail::canonicalize_loops(f);
        bool again = true;
        while (again) {
            again = false;
            lil::dominator_tree dom(f);
            loop_info loops(f, dom);
            alias_analysis aa(f);
            std::unordered_map<const lil::basic_block*, shape> shapes;
            for (loop* l : loops.innermost_first()) {
                if (std::optional<shape> s = recognize(*l)) {
                    shapes.emplace(l->header(), std::move(*s));
                }
            }
            for (loop* l : loops.innermost_first()) {
                auto first = shapes.find(l->header());
                if (first == shapes.end()) {
                    continue;
                }
                std::vector<lil::basic_block*> between;
                lil::basic_block* next = following(first->second, shapes, between);
                auto second = next == nullptr ? shapes.end() : shapes.find(next);
                if (second != shapes.end() && second->second.l->parent() == l->parent() &&
                    fuse(first->second, second->second, between, aa)) {
                    again = true;
                    changed = true;
                    detail::canonicalize_loops(f);
                    break;
                }
            }
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    /// The header of a loop in shapes that the loop's exit leads straight to, through blocks
    /// that only jump (collected in between), when it receives the loop's start value;
    /// otherwise null.
    static lil::basic_block*
    following(const shape& s, const std::unordered_map<const lil::basic_block*, shape>& shapes,
              std::vector<lil::basic_block*>& between) {
        auto preds = lil::predecessors(*s.header->parent());
        lil::basic_block* b = s.exit;
        std::vector<lil::value*> args = s.exit_args;
        for (usize n = 0; n < 4; ++n) {
            if (preds[b].size() != 1 || b->instructions().size() != 1 ||
                b->terminator()->op() != lil::opcode::jmp) {
                return nullptr;
            }
            between.push_back(b);
            detail::edge e = detail::edges_of(*b->terminator()).front();
            for (lil::value*& v : e.args) {
                for (usize p = 0; p < b->params().size(); ++p) {
                    if (v == b->params()[p]) {
                        v = args[p];
                    }
                }
            }
            if (shapes.contains(e.block)) {
                return e.args.size() == 1 && e.args.front() == s.init ? e.block : nullptr;
            }
            b = e.block;
            args = std::move(e.args);
        }
        return nullptr;
    }

    static bool fuse(shape& a, shape& b, const std::vector<lil::basic_block*>& between,
                     const alias_analysis& aa) {
        if (a.l == b.l || b.init != a.init || b.step != a.step || b.iv->ty() != a.iv->ty() ||
            b.body_on_true != a.body_on_true || b.compare->int_pred() != a.compare->int_pred() ||
            b.compare->operand(1) != a.compare->operand(1)) {
            return false;
        }
        for (lil::value* v : b.exit_args) {
            for (lil::basic_block* x : between) {
                if (std::ranges::find(x->params(), v) != x->params().end()) {
                    return false;
                }
            }
        }
        if (recurrent(pointers(a.accesses), aa) != recurrent(pointers(b.accesses), aa)) {
            return false;
        }
        for (const access& y : b.accesses) {
            for (const access& x : a.accesses) {
                if (!reorder_safe(x, y, a.step, 1, aa)) {
                    return false;
                }
            }
        }
        // b's body follows a's, and b's latch goes back to a's header.
        b.iv->replace_all_uses_with(a.iv);
        std::vector<detail::edge> to_body{{b.body, {}}};
        detail::replace_terminator(a.latch->terminator(), to_body);
        std::vector<detail::edge> back = detail::edges_of(*b.latch->terminator());
        back.front().block = a.header;
        detail::replace_terminator(b.latch->terminator(), back);
        std::vector<detail::edge> out = detail::edges_of(*a.header->terminator());
        for (detail::edge& e : out) {
            if (e.block == a.exit) {
                e = {b.exit, b.exit_args};
            }
        }
        detail::replace_terminator(a.header->terminator(), out);
        for (lil::basic_block* x : between) {
            detail::delete_block(x);
        }
        detail::delete_block(b.header);
        return true;
    }
};

} // namespace

std::unique_ptr<function_pass> create_loop_distribute() {
    return std::make_unique<loop_distribute>();
}

std::unique_ptr<function_pass> create_loop_fusion() {
    return std::make_unique<loop_fusion>();
}

} // namespace alpine::opt
