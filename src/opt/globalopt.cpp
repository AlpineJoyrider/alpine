// Global variable optimization, for internal globals whose address never escapes: every use
// is a load or store through the global's address, perhaps offset by ptradd.
//
// - A global that nothing stores to is constant: it becomes `const`, and its loads at
//   constant offsets are replaced by the bytes of its initializer.
// - A global that nothing loads from is never observed: its stores are deleted, and then the
//   global.
// - A global with no uses is deleted.
//
// Loads at constant offsets of any global declared `const` (internal or not, its address
// escaping or not) are replaced by its initializer too, since nothing may change it.

#include "call_graph.hpp"

#include "alpine/lil/data_layout.hpp"
#include "alpine/opt/passes.hpp"

#include <optional>
#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

/// A load or store of the global, and its byte offset when that is constant.
struct access {
    lil::instruction* i;
    std::optional<i64> offset;
};

/// The global's loads and stores. Sets escapes when the address has another use.
void collect(lil::value* address, std::optional<i64> offset, std::vector<access>& loads,
             std::vector<access>& stores, std::vector<lil::instruction*>& offsets, bool& escapes) {
    for (lil::use* u = address->first_use(); u != nullptr; u = u->next_use()) {
        lil::instruction* user = u->user();
        if (user->has_flag(lil::flag::volatile_)) {
            escapes = true;
            continue;
        }
        switch (user->op()) {
        case lil::opcode::load:
            loads.push_back({user, offset});
            break;
        case lil::opcode::store:
            if (user->operand(0) == address) {
                escapes = true; // the address itself is stored
            } else {
                stores.push_back({user, offset});
            }
            break;
        case lil::opcode::ptradd: {
            if (user->operand(0) != address) {
                escapes = true;
                break;
            }
            std::optional<i64> next;
            lil::value* by = user->operand(1);
            if (offset && by->kind() == lil::value_kind::constant_int) {
                next = *offset + static_cast<lil::constant_int*>(by)->get().low_i64();
            }
            offsets.push_back(user);
            collect(user, next, loads, stores, offsets, escapes);
            break;
        }
        default:
            escapes = true;
            break;
        }
    }
}

/// The value a load of type t at offset reads from the initializer of g, if it can be known.
lil::value* initial_value(lil::global_variable& g, const lil::type* t, i64 offset,
                          const lil::data_layout& layout) {
    lil::module& m = *g.parent();
    u64 size = layout.store_size(t);
    u64 total = layout.store_size(g.value_type());
    if (offset < 0 || static_cast<u64>(offset) + size > total || !t->is_scalar()) {
        return nullptr;
    }
    const lil::initializer& init = g.init();
    if (init.which == lil::initializer::kind::constant) {
        // A scalar global: only the whole value.
        return offset == 0 && t == g.value_type() ? init.constant : nullptr;
    }
    for (const lil::pointer_fixup& p : init.pointers) {
        u64 at = static_cast<u64>(offset);
        if (at < p.offset + layout.pointer_bytes() && p.offset < at + size) {
            // A pointer the linker fills in: only the whole pointer to the start of a global.
            bool whole = t->is_pointer() && at == p.offset && p.addend == 0;
            return whole ? p.target : nullptr;
        }
    }
    if (t->is_pointer()) {
        // Otherwise only a null pointer can be read from bytes.
        if (init.which == lil::initializer::kind::zero ||
            init.which == lil::initializer::kind::bytes) {
            bool zero = init.which == lil::initializer::kind::zero ||
                        init.bytes.substr(static_cast<u64>(offset), size).find_first_not_of('\0') ==
                            std::string_view::npos;
            return zero ? m.get_null() : nullptr;
        }
        return nullptr;
    }
    std::vector<u64> words((size + 7) / 8, 0);
    if (init.which == lil::initializer::kind::bytes) {
        for (u64 k = 0; k < size; ++k) {
            u64 at = layout.big_endian() ? size - 1 - k : k;
            auto byte = static_cast<u8>(init.bytes[static_cast<u64>(offset) + at]);
            words[k / 8] |= u64{byte} << (8 * (k % 8));
        }
    } else if (init.which != lil::initializer::kind::zero) {
        return nullptr;
    }
    if (t->is_integer()) {
        apint bits = apint::from_words(static_cast<u32>(size * 8), words);
        return m.get_int(t, bits.trunc(t->integer_width()));
    }
    return m.get_float_bits(t, apint::from_words(static_cast<u32>(size * 8), words));
}

/// Erases the instructions in order, last first, each once nothing uses it.
void erase_unused(std::vector<lil::instruction*>& offsets) {
    for (auto it = offsets.rbegin(); it != offsets.rend(); ++it) {
        if (!(*it)->has_uses()) {
            (*it)->erase_from_parent();
        }
    }
}

class globalopt final : public module_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "globalopt"; }

    preserved_analyses run(lil::module& m, analysis_manager& am) override {
        lil::data_layout layout(m.target());
        std::unordered_set<const lil::value*> refs = detail::referenced_by_initializers(m);
        std::unordered_set<lil::function*> changed;
        std::vector<lil::global_variable*> unused;
        for (lil::global_variable* g : m.globals()) {
            if (g->is_declaration()) {
                continue;
            }
            std::vector<access> loads;
            std::vector<access> stores;
            std::vector<lil::instruction*> offsets;
            bool escapes = false;
            collect(g, i64{0}, loads, stores, offsets, escapes);
            bool internal = g->linkage() == lil::linkage::internal && !refs.contains(g);
            bool contained = internal && !escapes;
            if (g->is_const() || (contained && stores.empty())) {
                g->set_const(true);
                for (const access& a : loads) {
                    lil::value* v =
                        a.offset ? initial_value(*g, a.i->ty(), *a.offset, layout) : nullptr;
                    if (v != nullptr) {
                        changed.insert(a.i->parent()->parent());
                        a.i->replace_all_uses_with(v);
                        a.i->erase_from_parent();
                    }
                }
                erase_unused(offsets);
            } else if (contained && loads.empty()) {
                for (const access& a : stores) {
                    changed.insert(a.i->parent()->parent());
                    a.i->erase_from_parent();
                }
                erase_unused(offsets);
            }
            if (internal && !g->has_uses()) {
                unused.push_back(g);
            }
        }
        for (lil::global_variable* g : unused) {
            m.erase_global(g);
        }
        for (lil::function* f : changed) {
            am.invalidate(*f, preserved_analyses::none().preserve_cfg());
        }
        return preserved_analyses::all();
    }
};

} // namespace

std::unique_ptr<module_pass> create_globalopt() {
    return std::make_unique<globalopt>();
}

} // namespace alpine::opt
