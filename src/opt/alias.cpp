#include "alpine/opt/alias.hpp"

#include <vector>

namespace alpine::opt {

namespace {

const lil::instruction* as_instruction(const lil::value* v) {
    return v->kind() == lil::value_kind::instruction ? static_cast<const lil::instruction*>(v)
                                                     : nullptr;
}

bool is_alloca(const lil::value* v) {
    const lil::instruction* i = as_instruction(v);
    return i != nullptr && i->op() == lil::opcode::alloca;
}

/// A value that is a whole object of its own: distinct ones never overlap.
bool is_identified(const lil::value* v) {
    return is_alloca(v) || v->kind() == lil::value_kind::global_variable ||
           v->kind() == lil::value_kind::function;
}

/// Whether the address escapes through a use: anything but an access through it, an
/// offset from it, or a comparison.
bool escapes_from(const lil::value* pointer) {
    std::vector<const lil::value*> work{pointer};
    while (!work.empty()) {
        const lil::value* p = work.back();
        work.pop_back();
        for (const lil::use* u = p->first_use(); u != nullptr; u = u->next_use()) {
            const lil::instruction* user = u->user();
            switch (user->op()) {
            case lil::opcode::load:
                break;
            case lil::opcode::store:
                if (user->operand(0) == p) {
                    return true;
                }
                break;
            case lil::opcode::ptradd:
                if (user->operand(0) != p) {
                    return true;
                }
                work.push_back(user);
                break;
            case lil::opcode::icmp:
                break;
            default:
                return true;
            }
        }
    }
    return false;
}

} // namespace

alias_analysis::alias_analysis(const lil::function& f) {
    for (const lil::basic_block& b : f.blocks()) {
        for (const lil::instruction& i : b.instructions()) {
            if (i.op() == lil::opcode::alloca) {
                escapes_[&i] = escapes_from(&i);
            }
        }
    }
}

bool alias_analysis::escapes(const lil::value* alloca) const {
    auto it = escapes_.find(alloca);
    return it == escapes_.end() || it->second;
}

decomposed_pointer alias_analysis::decompose(const lil::value* pointer) {
    decomposed_pointer d;
    const lil::value* p = pointer;
    for (const lil::instruction* i = as_instruction(p);
         i != nullptr && i->op() == lil::opcode::ptradd; i = as_instruction(p)) {
        const lil::value* offset = i->operand(1);
        if (offset->kind() == lil::value_kind::constant_int &&
            static_cast<const lil::constant_int*>(offset)->get().fits_i64()) {
            d.offset += static_cast<const lil::constant_int*>(offset)->get().low_i64();
        } else {
            d.offset_known = false;
        }
        p = i->operand(0);
    }
    d.base = p;
    return d;
}

memory_location alias_analysis::location_of(const lil::instruction& access) {
    const lil::data_layout& layout = access.parent()->parent()->parent()->layout();
    if (access.op() == lil::opcode::load) {
        return {access.operand(0), layout.store_size(access.ty())};
    }
    return {access.operand(1), layout.store_size(access.operand(0)->ty())};
}

alias_result alias_analysis::alias(const memory_location& a, const memory_location& b) const {
    decomposed_pointer da = decompose(a.pointer);
    decomposed_pointer db = decompose(b.pointer);
    if (da.base == db.base) {
        if (!da.offset_known || !db.offset_known) {
            return alias_result::may;
        }
        if (da.offset == db.offset && a.size == b.size && a.size != 0) {
            return alias_result::must;
        }
        if (a.size != 0 && b.size != 0 &&
            (da.offset + static_cast<i64>(a.size) <= db.offset ||
             db.offset + static_cast<i64>(b.size) <= da.offset)) {
            return alias_result::no;
        }
        return alias_result::may;
    }
    if (is_identified(da.base) && is_identified(db.base)) {
        return alias_result::no;
    }
    for (auto [x, y] : {std::pair{da.base, db.base}, std::pair{db.base, da.base}}) {
        if (is_alloca(x) && (y->kind() == lil::value_kind::argument || !escapes(x))) {
            return alias_result::no;
        }
    }
    return alias_result::may;
}

bool alias_analysis::call_may_access(const lil::instruction&, const memory_location& loc) const {
    const lil::value* base = decompose(loc.pointer).base;
    return !(is_alloca(base) && !escapes(base));
}

} // namespace alpine::opt
