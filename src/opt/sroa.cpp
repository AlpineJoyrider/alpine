// Scalar replacement of aggregates: splits a stack slot that is only read and written at fixed
// offsets into one slot per field, so that mem2reg can promote each field to an SSA value.
//
// A slot qualifies when it is in the entry block, every use of its address is a plain load,
// a plain store, or a ptradd by a constant, and the accesses tile it without overlapping: every
// access at the same offset has the same type. Aggregate loads and stores count as one access
// per leaf (scalar or vector) field. They are rewritten into field accesses: a copy between two
// places becomes one load and one store per field, and an aggregate that comes from a call or
// goes to one passes through a temporary slot, which is how the backend handles it anyway.
// Bytes that no field covers (padding) are not copied.

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

/// An aggregate access expands to at most this many field accesses.
constexpr usize max_leaves = 32;

struct leaf {
    u64 offset;
    const lil::type* ty;
};

/// The scalar and vector fields of t, at their byte offsets. False if there are too many.
bool leaves_of(const lil::type* t, u64 base, const lil::data_layout& layout,
               std::vector<leaf>& out) {
    if (t->is_first_class()) {
        if (out.size() == max_leaves) {
            return false;
        }
        out.push_back({base, t});
        return true;
    }
    if (t->is_struct()) {
        std::vector<u64> offsets = layout.field_offsets(t);
        for (usize i = 0; i < t->fields().size(); ++i) {
            if (!leaves_of(t->fields()[i], base + offsets[i], layout, out)) {
                return false;
            }
        }
        return true;
    }
    if (t->is_array()) {
        u64 stride = layout.alloc_size(t->element());
        if (t->count() > max_leaves) {
            return false;
        }
        for (u64 i = 0; i < t->count(); ++i) {
            if (!leaves_of(t->element(), base + (i * stride), layout, out)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

lil::instruction* as_instruction(lil::value* v) {
    return v->kind() == lil::value_kind::instruction ? static_cast<lil::instruction*>(v) : nullptr;
}

bool is_plain(const lil::instruction& i) {
    return !i.has_flag(lil::flag::volatile_);
}

/// An aggregate load whose every use stores it somewhere: a memory-to-memory copy.
bool is_copy(const lil::instruction* load) {
    if (load == nullptr || load->op() != lil::opcode::load || !is_plain(*load) ||
        !load->ty()->is_aggregate() || !load->has_uses()) {
        return false;
    }
    for (const lil::use* u = load->first_use(); u != nullptr; u = u->next_use()) {
        const lil::instruction* s = u->user();
        if (s->op() != lil::opcode::store || !is_plain(*s) || s->operand(1) == load) {
            return false;
        }
    }
    return true;
}

class sroa final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "sroa"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        std::vector<lil::instruction*> slots;
        for (lil::instruction& i : f.entry()->instructions()) {
            if (i.op() == lil::opcode::alloca && !i.aux_type()->is_first_class()) {
                slots.push_back(&i);
            }
        }
        bool changed = false;
        for (lil::instruction* slot : slots) {
            changed |= split(f, slot);
        }
        return changed ? preserved_analyses::none().preserve_cfg() : preserved_analyses::all();
    }

private:
    struct access {
        lil::instruction* inst; ///< A load or a store.
        u64 offset;
    };

    std::vector<access> accesses_;
    std::vector<lil::instruction*> derived_; ///< The slot's ptradds, outer ones first.
    std::map<u64, const lil::type*> parts_;  ///< Offset to the type of the slot's fields.
    std::map<u64, lil::instruction*> new_slots_;

    /// Finds every access to the slot. False if an address escapes or an access is not at a
    /// constant offset inside the slot.
    bool collect(lil::instruction* slot, const lil::data_layout& layout) {
        accesses_.clear();
        derived_.clear();
        u64 size = layout.alloc_size(slot->aux_type());
        std::vector<std::pair<lil::instruction*, i64>> work{{slot, 0}};
        while (!work.empty()) {
            auto [pointer, offset] = work.back();
            work.pop_back();
            for (lil::use* u = pointer->first_use(); u != nullptr; u = u->next_use()) {
                lil::instruction* user = u->user();
                const lil::type* t = nullptr;
                if (user->op() == lil::opcode::load && is_plain(*user)) {
                    t = user->ty();
                } else if (user->op() == lil::opcode::store && is_plain(*user) &&
                           user->operand(1) == pointer && user->operand(0) != pointer) {
                    t = user->operand(0)->ty();
                } else if (user->op() == lil::opcode::ptradd && user->operand(0) == pointer &&
                           user->operand(1)->kind() == lil::value_kind::constant_int) {
                    const apint& c = static_cast<const lil::constant_int*>(user->operand(1))->get();
                    if (!c.fits_i64()) {
                        return false;
                    }
                    derived_.push_back(user);
                    work.emplace_back(user, offset + c.low_i64());
                    continue;
                } else {
                    return false;
                }
                if (offset < 0 || static_cast<u64>(offset) + layout.store_size(t) > size) {
                    return false;
                }
                accesses_.push_back({user, static_cast<u64>(offset)});
            }
        }
        return true;
    }

    /// Lays the accesses out as fields. False if two of them overlap without matching.
    bool partition(const lil::data_layout& layout) {
        parts_.clear();
        std::vector<leaf> leaves;
        for (const access& a : accesses_) {
            leaves.clear();
            const lil::type* t =
                a.inst->op() == lil::opcode::load ? a.inst->ty() : a.inst->operand(0)->ty();
            if (!leaves_of(t, a.offset, layout, leaves)) {
                return false;
            }
            for (const leaf& l : leaves) {
                auto [it, inserted] = parts_.emplace(l.offset, l.ty);
                if (!inserted && it->second != l.ty) {
                    return false;
                }
            }
        }
        u64 end = 0;
        for (const auto& [offset, t] : parts_) {
            if (offset < end) {
                return false;
            }
            end = offset + layout.store_size(t);
        }
        return true;
    }

    bool split(lil::function& f, lil::instruction* slot) {
        lil::module& m = *f.parent();
        const lil::data_layout& layout = m.layout();
        if (!collect(slot, layout) || !partition(layout)) {
            return false;
        }
        lil::builder b(m);
        b.set_location(slot->location());
        b.set_insert_point(slot);
        new_slots_.clear();
        for (const auto& [offset, t] : parts_) {
            std::string name = slot->name().empty()
                                   ? std::string()
                                   : std::string(slot->name()) + "." + std::to_string(offset);
            new_slots_[offset] = b.alloca_(t, 0, name);
        }

        std::unordered_map<const lil::instruction*, u64> offset_of;
        for (const access& a : accesses_) {
            offset_of.emplace(a.inst, a.offset);
        }
        std::unordered_set<lil::instruction*> erased;
        // The slot's own address and value of an access, if the instruction accesses the slot.
        auto slot_offset = [&](const lil::instruction* i) -> std::optional<u64> {
            auto it = offset_of.find(i);
            return it == offset_of.end() ? std::nullopt : std::optional<u64>(it->second);
        };

        for (const access& a : accesses_) {
            lil::instruction* i = a.inst;
            if (erased.contains(i)) {
                continue;
            }
            bool is_load = i->op() == lil::opcode::load;
            const lil::type* t = is_load ? i->ty() : i->operand(0)->ty();
            if (t->is_first_class()) {
                i->set_operand(is_load ? 0 : 1, new_slots_.at(a.offset));
                i->set_align(0);
                continue;
            }
            std::vector<leaf> leaves;
            leaves_of(t, 0, layout, leaves);
            if (is_load) {
                if (is_copy(i)) {
                    copy(b, i, leaves, slot_offset, erased);
                } else {
                    // Through a temporary: the slot's fields go into it, and the load reads it.
                    lil::instruction* tmp = temporary(b, f, t, i->name());
                    b.set_insert_point(i);
                    b.set_location(i->location());
                    for (const leaf& l : leaves) {
                        lil::value* v = b.load(l.ty, new_slots_.at(a.offset + l.offset));
                        b.store(v, address(b, tmp, l.offset));
                    }
                    i->set_operand(0, tmp);
                }
                continue;
            }
            lil::instruction* source = as_instruction(i->operand(0));
            if (is_copy(source)) {
                copy(b, source, leaves, slot_offset, erased);
                continue;
            }
            // Through a temporary: the value goes into it, and its fields go into the slot.
            lil::instruction* tmp = temporary(b, f, t, slot->name());
            i->set_operand(1, tmp);
            i->set_align(0);
            lil::instruction* next = i->next_node();
            b.set_insert_point(next);
            b.set_location(i->location());
            for (const leaf& l : leaves) {
                lil::value* v = b.load(l.ty, address(b, tmp, l.offset));
                b.store(v, new_slots_.at(a.offset + l.offset));
            }
        }

        // The stores first: they use the loads.
        for (lil::instruction* i : erased) {
            if (i->op() == lil::opcode::store) {
                i->erase_from_parent();
            }
        }
        for (lil::instruction* i : erased) {
            if (i->op() == lil::opcode::load) {
                i->erase_from_parent();
            }
        }
        for (auto it = derived_.rbegin(); it != derived_.rend(); ++it) {
            if (!(*it)->has_uses()) {
                (*it)->erase_from_parent();
            }
        }
        if (!slot->has_uses()) {
            slot->erase_from_parent();
        }
        return true;
    }

    /// Rewrites an aggregate copy field by field: the fields are loaded where the aggregate
    /// was, and stored where each store of it was. Addresses inside the slot become its new
    /// field slots; other addresses get a ptradd.
    void copy(lil::builder& b, lil::instruction* load, const std::vector<leaf>& leaves,
              const std::function<std::optional<u64>(const lil::instruction*)>& slot_offset,
              std::unordered_set<lil::instruction*>& erased) {
        std::optional<u64> from = slot_offset(load);
        b.set_insert_point(load);
        b.set_location(load->location());
        std::vector<lil::value*> values;
        for (const leaf& l : leaves) {
            lil::value* address = from ? new_slots_.at(*from + l.offset)
                                       : this->address(b, load->operand(0), l.offset);
            values.push_back(b.load(l.ty, address));
        }
        std::vector<lil::instruction*> stores;
        for (lil::use* u = load->first_use(); u != nullptr; u = u->next_use()) {
            stores.push_back(u->user());
        }
        for (lil::instruction* s : stores) {
            std::optional<u64> to = slot_offset(s);
            b.set_insert_point(s);
            b.set_location(s->location());
            for (usize n = 0; n < leaves.size(); ++n) {
                lil::value* address = to ? new_slots_.at(*to + leaves[n].offset)
                                         : this->address(b, s->operand(1), leaves[n].offset);
                b.store(values[n], address);
            }
            erased.insert(s);
        }
        erased.insert(load);
    }

    static lil::value* address(lil::builder& b, lil::value* base, u64 offset) {
        if (offset == 0) {
            return base;
        }
        return b.ptradd(base, b.int_const(b.types().i64(), offset), lil::flag::inbounds);
    }

    static lil::instruction* temporary(lil::builder& b, lil::function& f, const lil::type* t,
                                       std::string_view name) {
        b.set_insert_point(f.entry()->instructions().front());
        return b.alloca_(t, 0, name);
    }
};

} // namespace

std::unique_ptr<function_pass> create_sroa() {
    return std::make_unique<sroa>();
}

} // namespace alpine::opt
