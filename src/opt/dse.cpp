// Dead store elimination. A non-volatile store is deleted when nothing can read what it
// wrote:
//
// - a later store in the same block overwrites every byte of it, and nothing in between may
//   read those bytes;
// - it writes to an alloca whose address does not escape, and no load from that alloca can
//   run after it, on any path;
// - it stores a value just loaded from the same address, with no write to it in between.

#include "memory.hpp"

#include "alpine/lil/dominators.hpp"
#include "alpine/opt/passes.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

bool plain_store(const lil::instruction& i) {
    return i.op() == lil::opcode::store && !i.has_flag(lil::flag::volatile_);
}

/// Whether the bytes of outer include every byte of inner.
bool covers(const memory_location& outer, const memory_location& inner) {
    if (outer.size == 0 || inner.size == 0) {
        return false;
    }
    if (outer.pointer == inner.pointer) {
        return outer.size >= inner.size;
    }
    decomposed_pointer o = alias_analysis::decompose(outer.pointer);
    decomposed_pointer i = alias_analysis::decompose(inner.pointer);
    return o.base == i.base && o.offset_known && i.offset_known && o.offset <= i.offset &&
           i.offset + static_cast<i64>(inner.size) <= o.offset + static_cast<i64>(outer.size);
}

class dse final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "dse"; }

    preserved_analyses run(lil::function& f, analysis_manager& am) override {
        const alias_analysis& aa = am.get<aliases>(f);
        std::unordered_set<lil::instruction*> dead;
        overwritten(f, aa, dead);
        unread_slots(f, aa, dead);
        stores_of_loaded_values(f, aa, dead);
        for (lil::instruction* s : dead) {
            s->erase_from_parent();
        }
        return dead.empty() ? preserved_analyses::all() : preserved_analyses::none().preserve_cfg();
    }

private:
    /// Stores that a later store in the same block overwrites before anything reads them.
    static void overwritten(lil::function& f, const alias_analysis& aa,
                            std::unordered_set<lil::instruction*>& dead) {
        for (lil::basic_block& b : f.blocks()) {
            std::vector<memory_location> later;
            for (lil::instruction* i = b.instructions().back(); i != nullptr; i = i->prev_node()) {
                if (i->op() == lil::opcode::store) {
                    memory_location loc = alias_analysis::location_of(*i);
                    if (plain_store(*i) &&
                        std::ranges::any_of(later, [&](const auto& o) { return covers(o, loc); })) {
                        dead.insert(i);
                        continue;
                    }
                    later.push_back(loc);
                } else if (i->op() == lil::opcode::load || i->op() == lil::opcode::call) {
                    std::erase_if(later, [&](const memory_location& o) {
                        return detail::may_read(*i, o, aa);
                    });
                }
            }
        }
    }

    /// Stores to allocas that do not escape, when no load of the alloca can follow.
    static void unread_slots(lil::function& f, const alias_analysis& aa,
                             std::unordered_set<lil::instruction*>& dead) {
        auto object_of = [&](const lil::value* pointer) -> const lil::value* {
            const lil::value* base = alias_analysis::decompose(pointer).base;
            bool slot = base->kind() == lil::value_kind::instruction &&
                        static_cast<const lil::instruction*>(base)->op() == lil::opcode::alloca &&
                        !aa.escapes(base);
            return slot ? base : nullptr;
        };
        // Which slots each block reads, then which may be read after each block ends.
        std::unordered_map<const lil::basic_block*, std::unordered_set<const lil::value*>> reads;
        bool any = false;
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& i : b.instructions()) {
                if (i.op() == lil::opcode::load) {
                    if (const lil::value* o = object_of(i.operand(0))) {
                        reads[&b].insert(o);
                    }
                } else if (i.op() == lil::opcode::store && object_of(i.operand(1)) != nullptr) {
                    any = true;
                }
            }
        }
        if (!any) {
            return;
        }
        std::unordered_map<const lil::basic_block*, std::unordered_set<const lil::value*>> live_in;
        std::unordered_map<const lil::basic_block*, std::unordered_set<const lil::value*>> live_out;
        std::vector<lil::basic_block*> backward;
        for (lil::basic_block& b : f.blocks()) {
            backward.insert(backward.begin(), &b);
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (lil::basic_block* bp : backward) {
                lil::basic_block& b = *bp;
                std::unordered_set<const lil::value*>& out = live_out[&b];
                for (lil::basic_block* s : lil::successors(&b)) {
                    for (const lil::value* o : live_in[s]) {
                        out.insert(o);
                    }
                }
                std::unordered_set<const lil::value*>& in = live_in[&b];
                usize before = in.size();
                in.insert(out.begin(), out.end());
                in.insert(reads[&b].begin(), reads[&b].end());
                changed |= in.size() != before;
            }
        }
        for (lil::basic_block& b : f.blocks()) {
            std::unordered_set<const lil::value*> live = live_out[&b];
            for (lil::instruction* i = b.instructions().back(); i != nullptr; i = i->prev_node()) {
                if (i->op() == lil::opcode::load) {
                    if (const lil::value* o = object_of(i->operand(0))) {
                        live.insert(o);
                    }
                } else if (plain_store(*i)) {
                    const lil::value* o = object_of(i->operand(1));
                    if (o != nullptr && !live.contains(o)) {
                        dead.insert(i);
                    }
                }
            }
        }
    }

    /// Stores of a value loaded from the same address, with no write to it in between.
    static void stores_of_loaded_values(lil::function& f, const alias_analysis& aa,
                                        std::unordered_set<lil::instruction*>& dead) {
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& s : b.instructions()) {
                if (!plain_store(s) || dead.contains(&s) ||
                    s.operand(0)->kind() != lil::value_kind::instruction) {
                    continue;
                }
                auto* load = static_cast<lil::instruction*>(s.operand(0));
                if (load->op() != lil::opcode::load || load->has_flag(lil::flag::volatile_) ||
                    load->parent() != &b) {
                    continue;
                }
                memory_location from = alias_analysis::location_of(*load);
                memory_location to = alias_analysis::location_of(s);
                if (aa.alias(from, to) != alias_result::must) {
                    continue;
                }
                bool written = false;
                for (lil::instruction* x = load->next_node(); x != &s; x = x->next_node()) {
                    written = written || (!dead.contains(x) && detail::may_write(*x, to, aa));
                }
                if (!written) {
                    dead.insert(&s);
                }
            }
        }
    }
};

} // namespace

std::unique_ptr<function_pass> create_dse() {
    return std::make_unique<dse>();
}

} // namespace alpine::opt
