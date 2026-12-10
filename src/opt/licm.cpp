// Loop-invariant code motion: moves instructions whose operands the loop does not change to
// the loop's preheader, so they run once instead of on every iteration.
//
// - Pure instructions that cannot trap move unconditionally: running them when the loop
//   would not have is harmless.
// - A load moves when nothing in the loop may write its bytes: on memory SSA, the nearest
//   write to them above the load is outside the loop. It must also be safe to run in the
//   preheader: either its address is inside a global or alloca at a constant offset, or it
//   is in the loop header before anything that may trap or not return, so it runs whenever
//   the preheader does.
// - Scalar promotion: when the loop loads and stores one invariant address that it does not
//   reach in any other way, in a global or alloca it may always write, the value lives in a
//   register for the whole loop. It is loaded in the preheader and stored back in each exit
//   block, and the loop's accesses go to a new stack slot that mem2reg then promotes.
//
// Loops are handled innermost first, so an instruction can move out of several loops.

#include "loop_utils.hpp"
#include "memory.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/memory_ssa.hpp"
#include "alpine/opt/passes.hpp"

#include <algorithm>
#include <unordered_set>

namespace alpine::opt {

namespace {

bool pure(const lil::instruction& i) {
    switch (lil::category(i.op())) {
    case lil::opcode_category::int_binary:
    case lil::opcode_category::float_binary:
    case lil::opcode_category::float_unary:
    case lil::opcode_category::int_compare:
    case lil::opcode_category::float_compare:
    case lil::opcode_category::cast:
    case lil::opcode_category::select:
        return !has_side_effects(i);
    default:
        return i.op() == lil::opcode::ptradd;
    }
}

/// Whether a t can be read at pointer anywhere: it is inside an object that always exists.
bool dereferenceable(const lil::value* pointer, const lil::type* t,
                     const lil::data_layout& layout) {
    decomposed_pointer d = alias_analysis::decompose(pointer);
    if (!d.offset_known || d.offset < 0) {
        return false;
    }
    const lil::type* object = nullptr;
    if (d.base->kind() == lil::value_kind::global_variable) {
        object = static_cast<const lil::global_variable*>(d.base)->value_type();
    } else if (d.base->kind() == lil::value_kind::instruction &&
               static_cast<const lil::instruction*>(d.base)->op() == lil::opcode::alloca) {
        object = static_cast<const lil::instruction*>(d.base)->aux_type();
    }
    return object != nullptr && object->is_sized() &&
           static_cast<u64>(d.offset) + layout.store_size(t) <= layout.alloc_size(object);
}

class licm final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "licm"; }

    preserved_analyses run(lil::function& f, analysis_manager& am) override {
        bool cfg_changed = detail::canonicalize_loops(f);
        lil::dominator_tree dom(f);
        loop_info loops(f, dom);
        alias_analysis aa(f);
        memory_ssa mssa(f, dom);
        bool moved = false;
        for (loop* l : loops.innermost_first()) {
            lil::basic_block* pre = l->preheader();
            if (pre == nullptr) {
                continue;
            }
            for (lil::basic_block* b : l->blocks()) {
                bool in_header_prefix = b == l->header();
                for (lil::instruction* i = b->instructions().front(); i != nullptr;) {
                    lil::instruction* next = i->next_node();
                    if (hoistable(*i, *l, mssa, aa, in_header_prefix)) {
                        i->move_before(pre->terminator());
                        moved = true;
                    } else if (i->op() == lil::opcode::call ||
                               (i->op() != lil::opcode::store && has_side_effects(*i))) {
                        in_header_prefix = false;
                    }
                    i = next;
                }
            }
        }
        // Promotion changes the loops' stores, so it runs after hoisting, on fresh memory SSA.
        if (promote_all(f, loops)) {
            moved = true;
            am.invalidate(f, preserved_analyses::none());
            create_mem2reg()->run(f, am);
        }
        if (cfg_changed) {
            return preserved_analyses::none();
        }
        return moved ? preserved_analyses::none().preserve_cfg() : preserved_analyses::all();
    }

private:
    static bool hoistable(const lil::instruction& i, const loop& l, const memory_ssa& mssa,
                          const alias_analysis& aa, bool in_header_prefix) {
        for (const lil::use& u : i.operands()) {
            if (detail::defined_in(u.get(), l)) {
                return false;
            }
        }
        if (pure(i)) {
            return true;
        }
        if (i.op() != lil::opcode::load || i.has_flag(lil::flag::volatile_)) {
            return false;
        }
        if (!in_header_prefix &&
            !dereferenceable(i.operand(0), i.ty(), i.parent()->parent()->parent()->layout())) {
            return false;
        }
        memory_access* use = mssa.access_of(&i);
        if (use == nullptr) {
            return false;
        }
        memory_access* clobber =
            mssa.clobbering(use->defining(), alias_analysis::location_of(i), aa);
        return clobber->is_entry() || !l.contains(clobber->block());
    }

    static constexpr usize max_promotions = 8;

    /// Promotes the addresses each loop allows, innermost loops first. Returns
    /// whether it promoted any.
    static bool promote_all(lil::function& f, const loop_info& loops) {
        bool changed = false;
        alias_analysis aa(f);
        for (loop* l : loops.innermost_first()) {
            for (usize n = 0; n < max_promotions && l->preheader() != nullptr; ++n) {
                if (!promote(f, *l, aa)) {
                    break;
                }
                changed = true;
                aa = alias_analysis(f); // knows the new slot
            }
        }
        return changed;
    }

    /// Whether a store or load may change or read the bytes at loc in a way that promotion
    /// cannot follow.
    static bool interferes(const lil::instruction& i, const memory_location& loc,
                           const alias_analysis& aa) {
        switch (i.op()) {
        case lil::opcode::load:
        case lil::opcode::store:
            return aa.alias(alias_analysis::location_of(i), loc) != alias_result::no;
        case lil::opcode::call:
            return aa.call_may_access(i, loc);
        default:
            return false;
        }
    }

    static bool promote(lil::function& f, const loop& l, const alias_analysis& aa) {
        // Each exit block stores the value back, so it must be entered only from the loop. (A
        // block that returns cannot reach the header, so it is an exit, not part of the loop.)
        auto preds = lil::predecessors(f);
        for (lil::basic_block* e : l.exits()) {
            for (lil::basic_block* p : preds[e]) {
                if (!l.contains(p)) {
                    return false; // not a dedicated exit
                }
            }
        }
        // Candidates: the addresses of the loop's plain stores, in order.
        std::vector<lil::value*> candidates;
        for (lil::basic_block* b : l.blocks()) {
            for (lil::instruction& i : b->instructions()) {
                if (i.op() == lil::opcode::store && !i.has_flag(lil::flag::volatile_) &&
                    !detail::defined_in(i.operand(1), l) &&
                    std::ranges::find(candidates, i.operand(1)) == candidates.end()) {
                    candidates.push_back(i.operand(1));
                }
            }
        }
        for (lil::value* p : candidates) {
            // mem2reg already handles slots only loaded and stored, such as earlier promotions.
            const auto* slot = p->kind() == lil::value_kind::instruction
                                   ? static_cast<const lil::instruction*>(p)
                                   : nullptr;
            if (slot != nullptr && slot->op() == lil::opcode::alloca && !aa.escapes(slot)) {
                continue;
            }
            if (try_promote(f, l, p, aa)) {
                return true;
            }
        }
        return false;
    }

    /// Whether entering the loop always reads or writes the address before anything that may
    /// trap or not return, and always stores to it before leaving: so the preheader's load and
    /// the exits' stores are as safe as the loop's own accesses. That holds when one of them is
    /// the first such instruction of the header, a store is in the header, and the loop makes no
    /// calls.
    static bool always_accessed(const loop& l, const std::vector<lil::instruction*>& members) {
        for (lil::basic_block* b : l.blocks()) {
            for (const lil::instruction& i : b->instructions()) {
                if (i.op() == lil::opcode::call) {
                    return false;
                }
            }
        }
        bool first = false;
        bool stored = false;
        for (lil::instruction& i : l.header()->instructions()) {
            bool member = std::ranges::find(members, &i) != members.end();
            if (member && !first && !stored) {
                first = true;
            }
            stored = stored || (member && i.op() == lil::opcode::store);
            if (!first && !member && i.op() != lil::opcode::store && has_side_effects(i) &&
                !i.is_terminator()) {
                return false;
            }
        }
        return first && stored;
    }

    static bool try_promote(lil::function& f, const loop& l, lil::value* p,
                            const alias_analysis& aa) {
        // The accesses of p, all plain and of one type; nothing else may touch its bytes.
        std::vector<lil::instruction*> members;
        const lil::type* t = nullptr;
        for (lil::basic_block* b : l.blocks()) {
            for (lil::instruction& i : b->instructions()) {
                bool load = i.op() == lil::opcode::load;
                bool store = i.op() == lil::opcode::store;
                if ((load || store) && i.operand(load ? 0 : 1) == p) {
                    const lil::type* it = load ? i.ty() : i.operand(0)->ty();
                    if (i.has_flag(lil::flag::volatile_) || (t != nullptr && it != t)) {
                        return false;
                    }
                    t = it;
                    members.push_back(&i);
                }
            }
        }
        memory_location loc{p, f.parent()->layout().store_size(t)};
        for (lil::basic_block* b : l.blocks()) {
            for (lil::instruction& i : b->instructions()) {
                if (std::ranges::find(members, &i) == members.end() && interferes(i, loc, aa)) {
                    return false;
                }
            }
        }
        // The preheader's load must be safe wherever the loop is entered, and the exits'
        // stores must be allowed even when the loop did not store.
        decomposed_pointer d = alias_analysis::decompose(p);
        if (d.base->kind() == lil::value_kind::global_variable &&
            static_cast<const lil::global_variable*>(d.base)->is_const()) {
            return false;
        }
        lil::module& m = *f.parent();
        if (!dereferenceable(p, t, m.layout()) && !always_accessed(l, members)) {
            return false;
        }
        lil::builder b(m);
        b.set_insert_point(f.entry()->instructions().front());
        lil::instruction* slot = b.alloca_(t, 0, "promoted");
        lil::basic_block* pre = l.preheader();
        b.set_insert_point(pre->terminator());
        lil::instruction* initial = b.load(t, p);
        b.store(initial, slot);
        for (lil::instruction* i : members) {
            i->set_operand(i->op() == lil::opcode::load ? 0 : 1, slot);
        }
        for (lil::basic_block* e : l.exits()) {
            b.set_insert_point(e->instructions().front());
            lil::instruction* last = b.load(t, slot);
            b.store(last, p);
        }
        return true;
    }
};

} // namespace

std::unique_ptr<function_pass> create_licm() {
    return std::make_unique<licm>();
}

} // namespace alpine::opt
