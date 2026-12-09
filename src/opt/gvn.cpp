// Global value numbering with redundant load elimination and partial redundancy elimination.
//
// Instructions are visited in reverse post-order. An instruction is redundant when another
// one computes the same value at a point that dominates it:
//
// - a pure instruction (arithmetic, compares, casts, selects, ptradd) with the same opcode,
//   flags, types and operands (commutative operands in either order);
// - a load from the same address with the same type, when an earlier load read it or a store
//   wrote it there, and nothing that may write those bytes (by alias analysis) runs in
//   between on any path.
//
// When no single dominating instruction has the value, but every predecessor of the block has
// it at its end, the value becomes a block parameter. When all but one predecessor have it,
// and that predecessor only jumps to the block, the instruction is copied to the end of that
// predecessor first (partial redundancy elimination). For a loop header this hoists a value
// that the loop does not change into the preheader, and carries it around the loop.

#include "edges.hpp"
#include "memory.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

/// Everything that determines a pure instruction's result.
using expression_key =
    std::tuple<lil::opcode, const lil::type*, u16, u8, const lil::type*, std::vector<lil::value*>>;

/// An address: an object and a known offset, or else the pointer itself; and the type read.
using memory_key = std::tuple<const lil::value*, i64, const lil::value*, const lil::type*>;

bool pure(const lil::instruction& i) {
    switch (lil::category(i.op())) {
    case lil::opcode_category::int_binary:
    case lil::opcode_category::float_binary:
    case lil::opcode_category::float_unary:
    case lil::opcode_category::int_compare:
    case lil::opcode_category::float_compare:
    case lil::opcode_category::cast:
    case lil::opcode_category::select:
        return true;
    default:
        return i.op() == lil::opcode::ptradd;
    }
}

bool commutative(lil::opcode op) {
    switch (op) {
    case lil::opcode::add:
    case lil::opcode::mul:
    case lil::opcode::and_:
    case lil::opcode::or_:
    case lil::opcode::xor_:
    case lil::opcode::fadd:
    case lil::opcode::fmul:
        return true;
    default:
        return false;
    }
}

expression_key expression_of(const lil::instruction& i) {
    std::vector<lil::value*> ops;
    for (usize n = 0; n < i.operand_count(); ++n) {
        ops.push_back(i.operand(n));
    }
    if (commutative(i.op()) && ops.size() == 2 && std::less<>{}(ops[1], ops[0])) {
        std::swap(ops[0], ops[1]);
    }
    u8 predicate = i.op() == lil::opcode::icmp   ? static_cast<u8>(i.int_pred())
                   : i.op() == lil::opcode::fcmp ? static_cast<u8>(i.float_pred())
                                                 : 0;
    return {i.op(), i.ty(), i.flags(), predicate, i.aux_type(), std::move(ops)};
}

memory_key address_of(const lil::value* pointer, const lil::type* t) {
    decomposed_pointer d = alias_analysis::decompose(pointer);
    if (d.offset_known) {
        return {d.base, d.offset, nullptr, t};
    }
    return {nullptr, 0, pointer, t};
}

bool plain_load(const lil::instruction& i) {
    return i.op() == lil::opcode::load && !i.has_flag(lil::flag::volatile_);
}

bool plain_store(const lil::instruction& i) {
    return i.op() == lil::opcode::store && !i.has_flag(lil::flag::volatile_);
}

/// Whether i may stop the rest of its block from running: a call, or a division that may
/// trap.
bool may_stop(const lil::instruction& i) {
    return i.op() == lil::opcode::call || (i.op() != lil::opcode::store && has_side_effects(i));
}

/// A point in a function: before an instruction, or at the end of a block (at == null).
struct point {
    lil::basic_block* block;
    const lil::instruction* at;
};

/// The largest region, in blocks, searched for clobbers between a value and its use.
constexpr usize max_region = 256;

class gvn final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "gvn"; }

    preserved_analyses run(lil::function& f, analysis_manager& am) override {
        dom_ = &am.get<dominators>(f);
        aa_ = &am.get<aliases>(f);
        layout_ = &f.parent()->layout();
        preds_ = lil::predecessors(f);
        order_.clear();
        leaders_.clear();
        defs_.clear();
        dead_.clear();
        changed_ = false;

        // Every instruction can supply a value, including those later in the order: a value
        // computed in a loop latch reaches the loop header around the back edge.
        i64 n = 0;
        for (lil::basic_block* b : dom_->reverse_post_order()) {
            for (lil::instruction& i : b->instructions()) {
                order_[&i] = n++;
                if (pure(i)) {
                    leaders_[expression_of(i)].push_back(&i);
                } else if (plain_load(i)) {
                    defs_[address_of(i.operand(0), i.ty())].push_back(&i);
                } else if (plain_store(i)) {
                    defs_[address_of(i.operand(1), i.operand(0)->ty())].push_back(&i);
                }
            }
        }

        for (lil::basic_block* b : dom_->reverse_post_order()) {
            for (lil::instruction* i = b->instructions().front(); i != nullptr;
                 i = i->next_node()) {
                if (pure(*i)) {
                    visit_pure(*i);
                } else if (plain_load(*i)) {
                    visit_load(*i);
                }
            }
        }
        for (lil::instruction* i : dead_) {
            i->erase_from_parent();
        }
        return changed_ ? preserved_analyses::none().preserve_cfg() : preserved_analyses::all();
    }

private:
    const lil::dominator_tree* dom_ = nullptr;
    const alias_analysis* aa_ = nullptr;
    const lil::data_layout* layout_ = nullptr;
    std::unordered_map<const lil::basic_block*, std::vector<lil::basic_block*>> preds_;
    std::unordered_map<const lil::instruction*, i64> order_;
    std::map<expression_key, std::vector<lil::instruction*>> leaders_;
    std::map<memory_key, std::vector<lil::instruction*>> defs_;
    std::unordered_set<lil::instruction*> dead_;
    bool changed_ = false;

    i64 order(const lil::instruction* i) const {
        auto it = order_.find(i);
        return it == order_.end() ? INT64_MAX - 1 : it->second;
    }

    /// Whether i runs before p on every path that reaches p.
    bool dominates(const lil::instruction* i, const point& p) const {
        if (i->parent() == p.block) {
            return p.at == nullptr || order(i) < order(p.at);
        }
        return dom_->dominates(i->parent(), p.block);
    }

    /// Whether a value is available at the end of b: defined in a block that dominates it.
    bool available_at_end(const lil::value* v, lil::basic_block* b) const {
        if (v->kind() == lil::value_kind::instruction) {
            return dominates(static_cast<const lil::instruction*>(v), {b, nullptr});
        }
        if (v->kind() == lil::value_kind::block_param) {
            return dom_->dominates(static_cast<const lil::block_param*>(v)->parent(), b);
        }
        return true;
    }

    /// Whether something that may write loc runs after i (which dominates p) and before p.
    bool clobbered(const lil::instruction* i, const point& p, const memory_location& loc) const {
        auto scan = [&](const lil::instruction* from, const lil::instruction* to) {
            for (const lil::instruction* x = from; x != to; x = x->next_node()) {
                if (detail::may_write(*x, loc, *aa_)) {
                    return true;
                }
            }
            return false;
        };
        lil::basic_block* d = i->parent();
        if (d == p.block) {
            return scan(i->next_node(), p.at);
        }
        if (scan(i->next_node(), nullptr) || scan(p.block->instructions().front(), p.at)) {
            return true;
        }
        // The blocks on paths from d to p's block, without passing d again.
        std::unordered_set<const lil::basic_block*> region;
        std::vector<lil::basic_block*> work(preds_.at(p.block));
        while (!work.empty()) {
            lil::basic_block* x = work.back();
            work.pop_back();
            if (x == d || !dom_->reachable(x) || !region.insert(x).second) {
                continue;
            }
            if (region.size() > max_region || scan(x->instructions().front(), nullptr)) {
                return true;
            }
            const std::vector<lil::basic_block*>& more = preds_.at(x);
            work.insert(work.end(), more.begin(), more.end());
        }
        return false;
    }

    /// The value a load of t from pointer has at p, from a dominating load or store.
    lil::value* memory_value(const lil::value* pointer, const lil::type* t, const point& p,
                             const lil::instruction* self) const {
        auto it = defs_.find(address_of(pointer, t));
        if (it == defs_.end()) {
            return nullptr;
        }
        memory_location loc{pointer, layout_->store_size(t)};
        for (lil::instruction* d : it->second) {
            if (d == self || dead_.contains(d) || !dominates(d, p) || clobbered(d, p, loc)) {
                continue;
            }
            return d->op() == lil::opcode::store ? d->operand(0) : d;
        }
        return nullptr;
    }

    /// The value of a pure expression at p, from a dominating instruction.
    lil::value* expression_value(const expression_key& k, const point& p,
                                 const lil::instruction* self) const {
        auto it = leaders_.find(k);
        if (it == leaders_.end()) {
            return nullptr;
        }
        for (lil::instruction* l : it->second) {
            if (l != self && !dead_.contains(l) && dominates(l, p)) {
                return l;
            }
        }
        return nullptr;
    }

    void replace(lil::instruction& i, lil::value* v) {
        i.replace_all_uses_with(v);
        dead_.insert(&i);
        changed_ = true;
    }

    void visit_pure(lil::instruction& i) {
        expression_key k = expression_of(i);
        point here{i.parent(), &i};
        if (lil::value* v = expression_value(k, here, &i)) {
            replace(i, v);
            return;
        }
        // Divisions that may trap are not copied into a predecessor.
        bool movable = !has_side_effects(i);
        merge(i, movable,
              [&](lil::basic_block* p) { return expression_value(k, {p, nullptr}, nullptr); });
    }

    void visit_load(lil::instruction& i) {
        point here{i.parent(), &i};
        if (lil::value* v = memory_value(i.operand(0), i.ty(), here, &i)) {
            replace(i, v);
            return;
        }
        if (!i.ty()->is_first_class()) {
            return; // aggregates cannot be block parameters
        }
        // The values at the ends of the predecessors are the value here only if nothing in
        // between, at the start of this block, may write the bytes. The load may be copied
        // into a predecessor only if it runs whenever the block does.
        memory_location loc = alias_analysis::location_of(i);
        bool movable = true;
        for (lil::instruction* x = i.parent()->instructions().front(); x != &i;
             x = x->next_node()) {
            if (detail::may_write(*x, loc, *aa_)) {
                return;
            }
            movable = movable && !may_stop(*x);
        }
        merge(i, movable, [&](lil::basic_block* p) {
            return memory_value(i.operand(0), i.ty(), {p, nullptr}, nullptr);
        });
    }

    /// Replaces i by a block parameter when its value is available at the end of every
    /// predecessor, or of all but one that it can be copied into.
    template <class Lookup>
    void merge(lil::instruction& i, bool movable, Lookup lookup) {
        lil::basic_block* b = i.parent();
        // Every operand must be available in the predecessors: no operand defined in b.
        for (const lil::use& u : i.operands()) {
            if (u.get()->kind() == lil::value_kind::block_param &&
                static_cast<const lil::block_param*>(u.get())->parent() == b) {
                return;
            }
            if (u.get()->kind() == lil::value_kind::instruction &&
                static_cast<const lil::instruction*>(u.get())->parent() == b) {
                return;
            }
        }
        std::vector<lil::basic_block*> preds;
        for (lil::basic_block* p : preds_.at(b)) {
            if (std::find(preds.begin(), preds.end(), p) == preds.end()) {
                preds.push_back(p);
            }
        }
        if (preds.size() < 2 || b == b->parent()->entry()) {
            return;
        }
        std::unordered_map<lil::basic_block*, lil::value*> values;
        lil::basic_block* missing = nullptr;
        for (lil::basic_block* p : preds) {
            if (!dom_->reachable(p)) {
                return;
            }
            lil::value* v = lookup(p);
            if (v == nullptr) {
                if (missing != nullptr) {
                    return;
                }
                missing = p;
            }
            values[p] = v;
        }
        if (missing != nullptr) {
            std::vector<lil::basic_block*> succs = lil::successors(missing);
            bool only_b = std::ranges::all_of(succs, [&](lil::basic_block* s) { return s == b; });
            bool operands_ready = std::ranges::all_of(i.operands(), [&](const lil::use& u) {
                return available_at_end(u.get(), missing);
            });
            if (!movable || !only_b || !operands_ready) {
                return;
            }
            lil::builder bld(*b->parent()->parent());
            bld.set_insert_point(missing->terminator());
            bld.set_location(i.location());
            lil::instruction* copy = bld.clone(
                i, [](lil::value* v) { return v; }, [](lil::basic_block* x) { return x; });
            values[missing] = copy;
            if (plain_load(*copy)) {
                defs_[address_of(copy->operand(0), copy->ty())].push_back(copy);
            } else {
                leaders_[expression_of(*copy)].push_back(copy);
            }
        }
        lil::block_param* param = b->add_param(i.ty(), i.name());
        for (lil::basic_block* p : preds) {
            std::vector<detail::edge> edges = detail::edges_of(*p->terminator());
            for (detail::edge& e : edges) {
                if (e.block == b) {
                    e.args.push_back(values[p]);
                }
            }
            detail::replace_terminator(p->terminator(), edges);
        }
        replace(i, param);
    }
};

} // namespace

std::unique_ptr<function_pass> create_gvn() {
    return std::make_unique<gvn>();
}

} // namespace alpine::opt
