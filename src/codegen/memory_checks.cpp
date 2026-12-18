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

#include "alpine/codegen/codegen.hpp"
#include "alpine/lil/builder.hpp"

#include <array>
#include <string>
#include <utility>
#include <vector>

namespace alpine::codegen {

namespace {

/// Where shadow memory starts; the same constant as in the runtime.
constexpr u64 shadow_offset = 0x7fff8000;

/// The value an access through pointer p is based on, past ptradd chains.
const lil::value* base_of(const lil::value* p) {
    while (p->kind() == lil::value_kind::instruction &&
           static_cast<const lil::instruction*>(p)->op() == lil::opcode::ptradd) {
        p = static_cast<const lil::instruction*>(p)->operand(0);
    }
    return p;
}

/// Whether an access through p needs a check. Stack slots and globals have no guard bytes
/// yet, so their shadow always says they are valid: there is nothing to check.
bool needs_check(const lil::value* p) {
    const lil::value* base = base_of(p);
    if (base->kind() == lil::value_kind::global_variable) {
        return false;
    }
    return base->kind() != lil::value_kind::instruction ||
           static_cast<const lil::instruction*>(base)->op() != lil::opcode::alloca;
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

        usize checked = 0;
        std::vector<lil::function*> functions = m_.functions();
        for (lil::function* f : functions) {
            if (f->is_declaration() || f->name().starts_with("alpine_rt_")) {
                continue;
            }
            std::vector<lil::instruction*> accesses;
            for (lil::basic_block& block : f->blocks()) {
                for (lil::instruction& i : block.instructions()) {
                    if (i.op() == lil::opcode::load && needs_check(i.operand(0))) {
                        accesses.push_back(&i);
                    } else if (i.op() == lil::opcode::store && needs_check(i.operand(1))) {
                        accesses.push_back(&i);
                    }
                }
            }
            for (lil::instruction* i : accesses) {
                instrument(*f, *i);
                ++checked;
            }
        }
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
};

} // namespace

usize instrument_memory(lil::module& m) {
    return instrumenter(m).run();
}

} // namespace alpine::codegen
