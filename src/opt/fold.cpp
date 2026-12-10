#include "alpine/opt/fold.hpp"

#include <vector>

namespace alpine::opt {

namespace {

const apint* int_of(const lil::value* v) {
    return v->kind() == lil::value_kind::constant_int
               ? &static_cast<const lil::constant_int*>(v)->get()
               : nullptr;
}

bool is_poison(const lil::value* v) {
    return v->kind() == lil::value_kind::constant_poison;
}

bool compare(lil::int_predicate p, const apint& a, const apint& b) {
    switch (p) {
    case lil::int_predicate::eq:
        return a.eq(b);
    case lil::int_predicate::ne:
        return !a.eq(b);
    case lil::int_predicate::ult:
        return a.ult(b);
    case lil::int_predicate::ule:
        return a.ule(b);
    case lil::int_predicate::ugt:
        return a.ugt(b);
    case lil::int_predicate::uge:
        return a.uge(b);
    case lil::int_predicate::slt:
        return a.slt(b);
    case lil::int_predicate::sle:
        return a.sle(b);
    case lil::int_predicate::sgt:
        return a.sgt(b);
    case lil::int_predicate::sge:
        return a.sge(b);
    }
    return false;
}

/// An integer binary operation on constants; null for undefined behavior.
lil::value* fold_binary(const lil::instruction& i, lil::value* x, lil::value* y, lil::module& m) {
    const lil::type* t = i.ty();
    lil::opcode op = i.op();
    bool divides = op == lil::opcode::udiv || op == lil::opcode::sdiv || op == lil::opcode::urem ||
                   op == lil::opcode::srem;
    const apint* a = int_of(x);
    const apint* b = int_of(y);
    if (divides) {
        if (is_poison(y) || (b != nullptr && b->is_zero())) {
            return nullptr; // undefined behavior
        }
        bool is_signed = op == lil::opcode::sdiv || op == lil::opcode::srem;
        if (is_signed && a != nullptr && b != nullptr && a->is_signed_min() && b->is_all_ones()) {
            return nullptr; // signed overflow traps
        }
    }
    if (is_poison(x) || is_poison(y)) {
        return m.get_poison(t);
    }
    if (a == nullptr || b == nullptr) {
        return nullptr;
    }
    bool nsw = i.has_flag(lil::flag::nsw);
    bool nuw = i.has_flag(lil::flag::nuw);
    bool exact = i.has_flag(lil::flag::exact);
    auto result = [&](const apint& r) { return m.get_int(t, r); };
    switch (op) {
    case lil::opcode::add:
        if ((nsw && a->add_overflows_signed(*b)) || (nuw && a->add_overflows_unsigned(*b))) {
            return m.get_poison(t);
        }
        return result(a->add(*b));
    case lil::opcode::sub:
        if ((nsw && a->sub_overflows_signed(*b)) || (nuw && a->sub_overflows_unsigned(*b))) {
            return m.get_poison(t);
        }
        return result(a->sub(*b));
    case lil::opcode::mul:
        if ((nsw && a->mul_overflows_signed(*b)) || (nuw && a->mul_overflows_unsigned(*b))) {
            return m.get_poison(t);
        }
        return result(a->mul(*b));
    case lil::opcode::udiv:
        if (exact && !a->urem(*b).is_zero()) {
            return m.get_poison(t);
        }
        return result(a->udiv(*b));
    case lil::opcode::sdiv:
        if (exact && !a->srem(*b).is_zero()) {
            return m.get_poison(t);
        }
        return result(a->sdiv(*b));
    case lil::opcode::urem:
        return result(a->urem(*b));
    case lil::opcode::srem:
        return result(a->srem(*b));
    case lil::opcode::shl:
    case lil::opcode::lshr:
    case lil::opcode::ashr: {
        u32 width = a->width();
        if (b->active_bits() > 32 || b->low_u64() >= width) {
            return m.get_poison(t);
        }
        auto amount = static_cast<u32>(b->low_u64());
        if (op == lil::opcode::shl) {
            if ((nsw && a->shl_overflows_signed(amount)) ||
                (nuw && a->shl_overflows_unsigned(amount))) {
                return m.get_poison(t);
            }
            return result(a->shl(amount));
        }
        if (exact && a->count_trailing_zeros() < amount) {
            return m.get_poison(t);
        }
        return result(op == lil::opcode::lshr ? a->lshr(amount) : a->ashr(amount));
    }
    case lil::opcode::and_:
        return result(a->bit_and(*b));
    case lil::opcode::or_:
        return result(a->bit_or(*b));
    case lil::opcode::xor_:
        return result(a->bit_xor(*b));
    default:
        return nullptr;
    }
}

} // namespace

bool is_foldable_constant(const lil::value* v) {
    return v->kind() == lil::value_kind::constant_int ||
           v->kind() == lil::value_kind::constant_null ||
           v->kind() == lil::value_kind::constant_poison;
}

lil::value* fold(const lil::instruction& i, std::span<lil::value* const> ops, lil::module& m) {
    const lil::type* t = i.ty();
    if (t->is_vector()) {
        return nullptr;
    }
    switch (lil::category(i.op())) {
    case lil::opcode_category::int_binary:
        return fold_binary(i, ops[0], ops[1], m);
    case lil::opcode_category::int_compare: {
        if (is_poison(ops[0]) || is_poison(ops[1])) {
            return m.get_poison(t);
        }
        if (ops[0]->kind() == lil::value_kind::constant_null &&
            ops[1]->kind() == lil::value_kind::constant_null) {
            return m.get_bool(compare(i.int_pred(), apint::zero(1), apint::zero(1)));
        }
        const apint* a = int_of(ops[0]);
        const apint* b = int_of(ops[1]);
        if (a == nullptr || b == nullptr) {
            return nullptr;
        }
        return m.get_bool(compare(i.int_pred(), *a, *b));
    }
    case lil::opcode_category::cast: {
        if (i.op() != lil::opcode::trunc && i.op() != lil::opcode::zext &&
            i.op() != lil::opcode::sext) {
            return nullptr;
        }
        if (is_poison(ops[0])) {
            return m.get_poison(t);
        }
        const apint* v = int_of(ops[0]);
        if (v == nullptr) {
            return nullptr;
        }
        u32 to = t->integer_width();
        switch (i.op()) {
        case lil::opcode::trunc:
            return m.get_int(t, v->trunc(to));
        case lil::opcode::zext:
            return m.get_int(t, v->zext(to));
        default:
            return m.get_int(t, v->sext(to));
        }
    }
    case lil::opcode_category::select: {
        if (is_poison(ops[0])) {
            return m.get_poison(t);
        }
        if (ops[1] == ops[2] && is_foldable_constant(ops[1])) {
            return ops[1];
        }
        const apint* c = int_of(ops[0]);
        if (c == nullptr) {
            return nullptr;
        }
        lil::value* chosen = c->is_zero() ? ops[2] : ops[1];
        return is_foldable_constant(chosen) ? chosen : nullptr;
    }
    case lil::opcode_category::call:
        if (i.callee() != nullptr && i.callee()->kind() == lil::value_kind::function &&
            i.callee()->name() == lil::cpu_at_least_name) {
            const apint* level = int_of(i.call_arg(0));
            return level == nullptr ? nullptr : m.get_bool(m.cpu().level >= level->low_u64());
        }
        return nullptr;
    case lil::opcode_category::freeze:
        if (is_poison(ops[0])) {
            if (t->is_integer()) {
                return m.get_int(t, apint::zero(t->integer_width()));
            }
            return t->is_pointer() ? static_cast<lil::value*>(m.get_null()) : nullptr;
        }
        return is_foldable_constant(ops[0]) ? ops[0] : nullptr;
    default:
        return nullptr;
    }
}

lil::value* fold(const lil::instruction& i, lil::module& m) {
    std::vector<lil::value*> ops;
    for (usize n = 0; n < i.operand_count(); ++n) {
        ops.push_back(i.operand(n));
    }
    return fold(i, ops, m);
}

} // namespace alpine::opt
