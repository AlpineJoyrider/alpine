// safety=full: shadow-memory checks on loads and stores, and the checking heap.
//
// The memory runtime (memory_runtime.cpp) keeps one shadow byte for every 8 bytes of the
// address space, at (address >> 3) + shadow_offset, as AddressSanitizer does: 0 means all 8
// bytes may be used, k from 1 to 7 means only the first k, and a negative value means none,
// with the value saying why (a heap guard, freed memory). Before each load or store this pass
// reads the shadow byte of the address and, when it is not 0, works out whether the bytes
// touched are allowed; if not, it calls alpine_rt_report, which prints what went wrong and
// traps. Accesses of 1, 2, 4 or 8 bytes at their natural alignment are checked inline; other
// sizes call alpine_rt_check, which looks at every byte.
//
// Calls to malloc, calloc, realloc and free go to the runtime's heap instead, which puts
// guard bytes around each block and keeps freed blocks poisoned.
//
// Stack slots and globals get guard bytes too. Each stack slot becomes a larger one with
// poisoned bytes on both sides: the function poisons them when it starts
// (alpine_rt_stack_enter) and clears them before it returns (alpine_rt_stack_leave). Each
// global defined here gets zero padding after it, and the module lists its globals in a table,
// alpine.memory.globals.<hash>, which the runtime finds at startup and poisons the padding of.
// An access at a constant offset that stays inside its stack slot or global needs no check.

#include "alpine/codegen/codegen.hpp"
#include "alpine/lil/builder.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace alpine::codegen {

namespace {

/// Where shadow memory starts; the same constant as in the runtime.
constexpr u64 shadow_offset = 0x7fff8000;

constexpr u64 round_up(u64 v, u64 to) {
    return (v + to - 1) / to * to;
}

/// The size of the object p points to the start of, if it is a stack slot or a global.
std::optional<u64> object_size(const lil::value* p, const lil::data_layout& layout) {
    if (p->kind() == lil::value_kind::global_variable) {
        return layout.alloc_size(static_cast<const lil::global_variable*>(p)->value_type());
    }
    if (p->kind() == lil::value_kind::instruction &&
        static_cast<const lil::instruction*>(p)->op() == lil::opcode::alloca) {
        return layout.alloc_size(static_cast<const lil::instruction*>(p)->aux_type());
    }
    return std::nullopt;
}

/// Whether an access of size bytes through p needs a check: it does unless p is a stack slot
/// or a global plus constant offsets, and the access stays inside it.
bool needs_check(const lil::value* p, u64 size, const lil::data_layout& layout) {
    i64 offset = 0;
    while (p->kind() == lil::value_kind::instruction &&
           static_cast<const lil::instruction*>(p)->op() == lil::opcode::ptradd) {
        const lil::value* step = static_cast<const lil::instruction*>(p)->operand(1);
        if (step->kind() != lil::value_kind::constant_int) {
            return true;
        }
        offset += static_cast<i64>(static_cast<const lil::constant_int*>(step)->get().low_u64());
        p = static_cast<const lil::instruction*>(p)->operand(0);
    }
    std::optional<u64> object = object_size(p, layout);
    return !object || offset < 0 || static_cast<u64>(offset) + size > *object;
}

/// A stable name part for the module's table of globals.
u64 fnv1a(std::string_view text, u64 hash) {
    for (char c : text) {
        hash = (hash ^ static_cast<u8>(c)) * 0x100000001b3;
    }
    return hash;
}

class instrumenter {
public:
    explicit instrumenter(lil::module& m) : m_(m), types_(m.types()), b_(m) {}

    usize run() {
        redirect_heap();
        const lil::type* i64 = types_.i64();
        const lil::type* report_params[] = {i64, i64, types_.i32()};
        report_ = declare("alpine_rt_report", types_.function(types_.void_type(), report_params));
        const lil::type* check_params[] = {types_.ptr(), i64, types_.i32()};
        check_ = declare("alpine_rt_check", types_.function(types_.void_type(), check_params));

        const lil::type* enter_params[] = {types_.ptr(), i64, i64, i64};
        enter_ =
            declare("alpine_rt_stack_enter", types_.function(types_.void_type(), enter_params));
        const lil::type* leave_params[] = {types_.ptr(), i64};
        leave_ =
            declare("alpine_rt_stack_leave", types_.function(types_.void_type(), leave_params));

        const lil::data_layout& layout = m_.layout();
        usize checked = 0;
        std::vector<lil::function*> functions = m_.functions();
        for (lil::function* f : functions) {
            if (f->is_declaration() || f->name().starts_with("alpine_rt_")) {
                continue;
            }
            std::vector<lil::instruction*> accesses;
            for (lil::basic_block& block : f->blocks()) {
                for (lil::instruction& i : block.instructions()) {
                    if (i.op() == lil::opcode::load &&
                        needs_check(i.operand(0), layout.store_size(i.ty()), layout)) {
                        accesses.push_back(&i);
                    } else if (i.op() == lil::opcode::store &&
                               needs_check(i.operand(1), layout.store_size(i.operand(0)->ty()),
                                           layout)) {
                        accesses.push_back(&i);
                    }
                }
            }
            protect_stack(*f);
            for (lil::instruction* i : accesses) {
                instrument(*f, *i);
                ++checked;
            }
        }
        protect_globals();
        return checked;
    }

private:
    lil::function* declare(std::string_view name, const lil::type* signature) {
        if (lil::function* f = m_.find_function(name)) {
            return f;
        }
        return m_.create_function(name, signature, lil::linkage::external);
    }

    /// Sends the C heap functions to the runtime's checking heap.
    void redirect_heap() {
        for (std::string_view name : {"malloc", "calloc", "realloc", "free"}) {
            lil::function* f = m_.find_function(name);
            if (f == nullptr || !f->is_declaration()) {
                continue;
            }
            lil::function* rt = declare("alpine_rt_" + std::string(name), f->signature());
            f->replace_all_uses_with(rt);
        }
    }

    /// Moves every stack slot into a larger one with guard bytes on both sides, poisoned while
    /// the function runs.
    void protect_stack(lil::function& f) {
        std::vector<lil::instruction*> slots;
        std::vector<lil::instruction*> exits;
        for (lil::basic_block& block : f.blocks()) {
            for (lil::instruction& i : block.instructions()) {
                if (i.op() == lil::opcode::alloca) {
                    slots.push_back(&i);
                } else if (i.op() == lil::opcode::ret ||
                           (i.op() == lil::opcode::call && (i.flags() & lil::flag::tail) != 0)) {
                    exits.push_back(&i);
                }
            }
        }
        if (slots.empty()) {
            return;
        }
        const lil::data_layout& layout = m_.layout();
        const lil::type* i64 = types_.i64();
        lil::instruction* first = nullptr;
        for (lil::instruction& i : f.entry()->instructions()) {
            if (i.op() != lil::opcode::alloca) {
                first = &i;
                break;
            }
        }
        std::vector<std::pair<lil::value*, u64>> guarded;
        for (lil::instruction* slot : slots) {
            u64 size = std::max<u64>(layout.alloc_size(slot->aux_type()), 1);
            u64 align = std::max({slot->align(), layout.alignment(slot->aux_type()), u64{16}});
            u64 left = std::max<u64>(align, 32);
            u64 total = left + round_up(size, 32) + 32;
            b_.set_insert_point(first);
            b_.set_location(slot->location());
            lil::value* base = b_.alloca_(types_.array(types_.i8(), total), align);
            lil::value* object = b_.ptradd(base, m_.get_int(i64, left));
            lil::value* args[] = {base, m_.get_int(i64, left), m_.get_int(i64, size),
                                  m_.get_int(i64, total)};
            b_.call(enter_, args);
            slot->replace_all_uses_with(object);
            slot->erase_from_parent();
            guarded.emplace_back(base, total);
        }
        for (lil::instruction* exit : exits) {
            b_.set_insert_point(exit);
            b_.set_location(exit->location());
            for (auto [base, total] : guarded) {
                lil::value* args[] = {base, m_.get_int(i64, total)};
                b_.call(leave_, args);
            }
        }
    }

    /// Pads every global defined here with guard bytes, and lists them for the runtime.
    void protect_globals() {
        const lil::data_layout& layout = m_.layout();
        std::vector<std::pair<lil::global_variable*, u64>> listed;
        u64 hash = fnv1a(m_.name(), 0xcbf29ce484222325);
        std::vector<lil::global_variable*> globals = m_.globals();
        for (lil::global_variable* g : globals) {
            if (g->is_declaration() || g->padding() != 0 || g->name().starts_with("alpine.")) {
                continue;
            }
            u64 size = std::max<u64>(layout.alloc_size(g->value_type()), 1);
            g->set_padding(round_up(size, 32) - layout.alloc_size(g->value_type()) + 32);
            g->set_align(std::max({g->align(), layout.alignment(g->value_type()), u64{32}}));
            listed.emplace_back(g, size);
            hash = fnv1a(g->name(), hash);
        }
        if (listed.empty()) {
            return;
        }
        // { i64 count, then for each global: ptr address, i64 size, i64 size with padding }
        usize words = 1 + 3 * listed.size();
        std::string bytes(words * 8, '\0');
        auto put = [&](usize word, u64 v) {
            for (usize n = 0; n < 8; ++n) {
                bytes[word * 8 + n] = static_cast<char>(v >> (8 * n));
            }
        };
        put(0, listed.size());
        std::vector<lil::pointer_fixup> pointers;
        for (usize n = 0; n < listed.size(); ++n) {
            auto [g, size] = listed[n];
            pointers.push_back({8 + 24 * n, g, 0});
            put(2 + 3 * n, size);
            put(3 + 3 * n, layout.alloc_size(g->value_type()) + g->padding());
        }
        char name[64];
        std::snprintf(name, sizeof(name), "alpine.memory.globals.%016llx",
                      static_cast<unsigned long long>(hash));
        lil::global_variable* table =
            m_.create_global(name, types_.array(types_.i64(), words), lil::linkage::external, true);
        lil::initializer init;
        init.which = lil::initializer::kind::bytes;
        init.bytes = m_.intern(bytes);
        init.pointers = m_.memory().copy_array<lil::pointer_fixup>(pointers);
        table->set_initializer(init);
    }

    void instrument(lil::function& f, lil::instruction& i) {
        bool write = i.op() == lil::opcode::store;
        lil::value* pointer = write ? i.operand(1) : i.operand(0);
        const lil::type* t = write ? i.operand(0)->ty() : i.ty();
        const lil::data_layout& layout = m_.layout();
        u64 size = layout.store_size(t);
        u64 align = i.align() != 0 ? i.align() : layout.alignment(t);
        lil::value* kind = m_.get_int(types_.i32(), write ? 1 : 0);
        lil::value* bytes = m_.get_int(types_.i64(), size);

        b_.set_insert_point(&i);
        b_.set_location(i.location());
        bool inline_check = (size == 1 || size == 2 || size == 4 || size == 8) && align >= size;
        if (!inline_check) {
            lil::value* args[] = {pointer, bytes, kind};
            b_.call(check_, args);
            return;
        }
        const lil::type* i64 = types_.i64();
        lil::value* address = b_.cast(lil::opcode::ptrtoint, pointer, i64);
        lil::value* granule = b_.binary(lil::opcode::lshr, address, m_.get_int(i64, 3));
        lil::value* shadow_address = b_.add(granule, m_.get_int(i64, shadow_offset));
        lil::value* shadow_pointer = b_.cast(lil::opcode::inttoptr, shadow_address, types_.ptr());
        lil::value* shadow = b_.load(types_.i8(), shadow_pointer, 1);
        lil::value* poisoned = b_.icmp(lil::int_predicate::ne, shadow, m_.get_int(types_.i8(), 0));

        lil::basic_block* here = i.parent();
        lil::basic_block* rest = f.create_block();
        here->move_tail_to(&i, *rest);
        lil::basic_block* report = f.create_block();
        b_.set_insert_point(report);
        lil::value* args[] = {address, bytes, kind};
        b_.call(report_, args);
        b_.trap();

        b_.set_insert_point(here);
        if (size == 8) {
            b_.br(poisoned, {report}, {rest});
            return;
        }
        // Only the first k bytes of the granule are valid: the access must end before k.
        lil::basic_block* partial = f.create_block();
        b_.br(poisoned, {partial}, {rest});
        b_.set_insert_point(partial);
        lil::value* offset = b_.binary(lil::opcode::and_, address, m_.get_int(i64, 7));
        lil::value* last = b_.add(offset, m_.get_int(i64, size - 1));
        lil::value* last8 = b_.cast(lil::opcode::trunc, last, types_.i8());
        lil::value* bad = b_.icmp(lil::int_predicate::sge, last8, shadow);
        b_.br(bad, {report}, {rest});
    }

    lil::module& m_;
    lil::type_table& types_;
    lil::builder b_;
    lil::function* report_ = nullptr;
    lil::function* check_ = nullptr;
    lil::function* enter_ = nullptr;
    lil::function* leave_ = nullptr;
};

} // namespace

usize instrument_memory(lil::module& m) {
    return instrumenter(m).run();
}

} // namespace alpine::codegen
