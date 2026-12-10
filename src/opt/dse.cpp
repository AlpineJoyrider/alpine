// Dead store elimination, on memory SSA. A non-volatile store is deleted when nothing can
// read what it wrote:
//
// - on every path from it, a store that writes all of its bytes comes before anything that may
//   read them, or the function returns and the bytes are in one of its allocas (which die on
//   return). The paths are followed through the store's memory SSA users;
// - it stores a value just loaded from the same address, with no write to it in between: the
//   load and the store see the same version of those bytes.

#include "memory.hpp"

#include "alpine/opt/memory_ssa.hpp"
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
        const memory_ssa& mssa = am.get<memory_ssa_analysis>(f);
        std::unordered_set<lil::instruction*> dead;
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& i : b.instructions()) {
                if (plain_store(i) && mssa.access_of(&i) != nullptr && never_read(i, mssa, aa)) {
                    dead.insert(&i);
                }
            }
        }
        stores_of_loaded_values(f, mssa, aa, dead);
        for (lil::instruction* s : dead) {
            s->erase_from_parent();
        }
        return dead.empty() ? preserved_analyses::all() : preserved_analyses::none().preserve_cfg();
    }

private:
    /// Most accesses a store's walk visits before giving up.
    static constexpr usize walk_limit = 256;

    /// Whether, on every path from s, its bytes are overwritten or die before anything may
    /// read them.
    static bool never_read(const lil::instruction& s, const memory_ssa& mssa,
                           const alias_analysis& aa) {
        memory_location loc = alias_analysis::location_of(s);
        if (loc.size == 0) {
            return false;
        }
        const lil::value* base = alias_analysis::decompose(loc.pointer).base;
        bool local = base->kind() == lil::value_kind::instruction &&
                     static_cast<const lil::instruction*>(base)->op() == lil::opcode::alloca;
        memory_access* start = mssa.access_of(&s);
        std::vector<memory_access*> work(start->users().begin(), start->users().end());
        std::unordered_set<memory_access*> seen;
        while (!work.empty()) {
            memory_access* a = work.back();
            work.pop_back();
            if (!seen.insert(a).second) {
                continue;
            }
            if (seen.size() > walk_limit) {
                return false;
            }
            switch (a->which()) {
            case memory_access::kind::entry:
                break;
            case memory_access::kind::use: {
                const lil::instruction& i = *a->inst();
                if (i.op() == lil::opcode::ret
                        ? !local
                        : aa.alias(alias_analysis::location_of(i), loc) != alias_result::no) {
                    return false;
                }
                break;
            }
            case memory_access::kind::def: {
                const lil::instruction& i = *a->inst();
                if (a == start || (plain_store(i) && covers(alias_analysis::location_of(i), loc))) {
                    break; // overwritten on this path
                }
                bool reads = i.op() == lil::opcode::load // volatile
                                 ? aa.alias(alias_analysis::location_of(i), loc) != alias_result::no
                                 : detail::may_read(i, loc, aa);
                if (reads) {
                    return false;
                }
                work.insert(work.end(), a->users().begin(), a->users().end());
                break;
            }
            case memory_access::kind::phi:
                // Past a merge the address must still name the same bytes.
                if (!mssa.fixed_over(loc.pointer, a->block())) {
                    return false;
                }
                work.insert(work.end(), a->users().begin(), a->users().end());
                break;
            }
        }
        return true;
    }

    /// Stores of a value loaded from the same address, with no write to it in between: the
    /// nearest writes to those bytes above the load and above the store are the same.
    static void stores_of_loaded_values(lil::function& f, const memory_ssa& mssa,
                                        const alias_analysis& aa,
                                        std::unordered_set<lil::instruction*>& dead) {
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& s : b.instructions()) {
                if (!plain_store(s) || dead.contains(&s) ||
                    s.operand(0)->kind() != lil::value_kind::instruction) {
                    continue;
                }
                auto* load = static_cast<lil::instruction*>(s.operand(0));
                memory_access* load_access = mssa.access_of(load);
                memory_access* store_access = mssa.access_of(&s);
                if (load->op() != lil::opcode::load || load->has_flag(lil::flag::volatile_) ||
                    load_access == nullptr || store_access == nullptr) {
                    continue;
                }
                memory_location from = alias_analysis::location_of(*load);
                memory_location to = alias_analysis::location_of(s);
                if (aa.alias(from, to) != alias_result::must) {
                    continue;
                }
                if (mssa.clobbering(store_access->defining(), to, aa) ==
                    mssa.clobbering(load_access->defining(), to, aa)) {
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
