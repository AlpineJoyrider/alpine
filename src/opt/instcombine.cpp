// Light instruction combining: constant folding, algebraic identities, canonical operand
// order, reassociation of constants, strength reduction by powers of two, and cast pairs.
// Every rewrite is checked exhaustively against the interpreter at small widths
// (tests/unit/opt_exhaustive_test.cpp).

#include "alpine/lil/builder.hpp"
#include "alpine/opt/fold.hpp"
#include "alpine/opt/passes.hpp"

#include <vector>

namespace alpine::opt {

namespace {

using lil::opcode;

const apint* int_of(const lil::value* v) {
    return v != nullptr && v->kind() == lil::value_kind::constant_int
               ? &static_cast<const lil::constant_int*>(v)->get()
               : nullptr;
}

bool is_constant(const lil::value* v) {
    return v->kind() == lil::value_kind::constant_int ||
           v->kind() == lil::value_kind::constant_null ||
           v->kind() == lil::value_kind::constant_float;
}

lil::instruction* as_instruction(lil::value* v) {
    return v->kind() == lil::value_kind::instruction ? static_cast<lil::instruction*>(v) : nullptr;
}

bool commutative(opcode op) {
    return op == opcode::add || op == opcode::mul || op == opcode::and_ || op == opcode::or_ ||
           op == opcode::xor_;
}

/// Swapping the operands of a comparison.
lil::int_predicate swapped(lil::int_predicate p) {
    using lil::int_predicate;
    switch (p) {
    case int_predicate::ult:
        return int_predicate::ugt;
    case int_predicate::ule:
        return int_predicate::uge;
    case int_predicate::ugt:
        return int_predicate::ult;
    case int_predicate::uge:
        return int_predicate::ule;
    case int_predicate::slt:
        return int_predicate::sgt;
    case int_predicate::sle:
        return int_predicate::sge;
    case int_predicate::sgt:
        return int_predicate::slt;
    case int_predicate::sge:
        return int_predicate::sle;
    default:
        return p; // eq, ne
    }
}

class instcombine final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "instcombine"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        m_ = f.parent();
        work_.clear();
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& i : b.instructions()) {
                work_.push_back(&i);
            }
        }
        bool changed = false;
        while (!work_.empty()) {
            lil::instruction* i = work_.back();
            work_.pop_back();
            if (i->parent() == nullptr || i->ty()->is_vector() ||
                (i->operand_count() > 0 && i->operand(0)->ty()->is_vector())) {
                continue; // erased, or a vector operation (not handled yet)
            }
            if (!i->has_uses() && !has_side_effects(*i)) {
                for (usize n = 0; n < i->operand_count(); ++n) {
                    if (auto* op = as_instruction(i->operand(n))) {
                        work_.push_back(op);
                    }
                }
                i->erase_from_parent();
                changed = true;
                continue;
            }
            if (lil::value* r = simplify(*i)) {
                replace(*i, r);
                changed = true;
            } else if (rewrite(*i)) {
                changed = true;
            }
        }
        return changed ? preserved_analyses::none().preserve_cfg() : preserved_analyses::all();
    }

private:
    lil::module* m_ = nullptr;
    std::vector<lil::instruction*> work_;

    void push_users(lil::value& v) {
        for (const lil::use* u = v.first_use(); u != nullptr; u = u->next_use()) {
            work_.push_back(u->user());
        }
    }

    void replace(lil::instruction& i, lil::value* with) {
        push_users(i);
        if (auto* w = as_instruction(with)) {
            work_.push_back(w);
        }
        i.replace_all_uses_with(with);
        if (!has_side_effects(i)) {
            for (usize n = 0; n < i.operand_count(); ++n) {
                if (auto* op = as_instruction(i.operand(n))) {
                    work_.push_back(op); // may now be dead or single-use
                }
            }
            i.erase_from_parent();
        }
    }

    lil::value* int_const(const lil::type* t, const apint& v) { return m_->get_int(t, v); }

    /// A value equal to i that already exists, or null.
    lil::value* simplify(lil::instruction& i) {
        if (lil::value* c = fold(i, *m_)) {
            return c;
        }
        const lil::type* t = i.ty();
        switch (lil::category(i.op())) {
        case lil::opcode_category::int_binary:
            return simplify_binary(i);
        case lil::opcode_category::int_compare:
            return simplify_compare(i);
        case lil::opcode_category::cast:
            return simplify_cast(i);
        case lil::opcode_category::select: {
            if (i.operand(1) == i.operand(2)) {
                return i.operand(1);
            }
            if (const apint* c = int_of(i.operand(0))) {
                return c->is_zero() ? i.operand(2) : i.operand(1);
            }
            const apint* a = int_of(i.operand(1));
            const apint* b = int_of(i.operand(2));
            if (t->is_integer(1) && a != nullptr && b != nullptr && a->is_one() && b->is_zero()) {
                return i.operand(0); // select c, true, false
            }
            return nullptr;
        }
        default:
            if (i.op() == lil::opcode::ptradd) {
                const apint* offset = int_of(i.operand(1));
                return offset != nullptr && offset->is_zero() ? i.operand(0) : nullptr;
            }
            return nullptr;
        }
    }

    lil::value* simplify_binary(lil::instruction& i) {
        lil::value* x = i.operand(0);
        lil::value* y = i.operand(1);
        const lil::type* t = i.ty();
        u32 w = t->integer_width();
        const apint* c = int_of(y);
        switch (i.op()) {
        case opcode::add:
        case opcode::or_:
        case opcode::xor_:
        case opcode::shl:
        case opcode::lshr:
        case opcode::ashr:
            if (c != nullptr && c->is_zero()) {
                return x;
            }
            break;
        case opcode::sub:
            if (c != nullptr && c->is_zero()) {
                return x;
            }
            break;
        case opcode::mul:
            if (c != nullptr && c->is_one()) {
                return x;
            }
            if (c != nullptr && c->is_zero()) {
                return y;
            }
            break;
        case opcode::udiv:
        case opcode::sdiv:
            if (c != nullptr && c->is_one()) {
                return x;
            }
            break;
        case opcode::urem:
        case opcode::srem:
            if (c != nullptr && c->is_one()) {
                return int_const(t, apint::zero(w));
            }
            break;
        case opcode::and_:
            if (c != nullptr && c->is_zero()) {
                return y;
            }
            if (c != nullptr && c->is_all_ones()) {
                return x;
            }
            break;
        default:
            break;
        }
        if (i.op() == opcode::or_ && c != nullptr && c->is_all_ones()) {
            return y;
        }
        if (x == y) {
            switch (i.op()) {
            case opcode::sub:
            case opcode::xor_:
                return int_const(t, apint::zero(w));
            case opcode::and_:
            case opcode::or_:
                return x;
            default:
                break;
            }
        }
        return nullptr;
    }

    lil::value* simplify_compare(lil::instruction& i) {
        using lil::int_predicate;
        lil::value* x = i.operand(0);
        lil::value* y = i.operand(1);
        int_predicate p = i.int_pred();
        if (x == y) {
            bool r = p == int_predicate::eq || p == int_predicate::ule || p == int_predicate::uge ||
                     p == int_predicate::sle || p == int_predicate::sge;
            return m_->get_bool(r);
        }
        const apint* c = int_of(y);
        if (c == nullptr) {
            return nullptr;
        }
        if (c->is_zero() && p == int_predicate::ult) {
            return m_->get_bool(false);
        }
        if (c->is_zero() && p == int_predicate::uge) {
            return m_->get_bool(true);
        }
        if (x->ty()->is_integer(1) &&
            ((p == int_predicate::ne && c->is_zero()) || (p == int_predicate::eq && c->is_one()))) {
            return x;
        }
        return nullptr;
    }

    lil::value* simplify_cast(lil::instruction& i) {
        lil::instruction* inner = as_instruction(i.operand(0));
        if (i.op() == opcode::trunc && inner != nullptr &&
            (inner->op() == opcode::zext || inner->op() == opcode::sext) &&
            inner->operand(0)->ty() == i.ty()) {
            return inner->operand(0); // trunc (ext x) back to x's type
        }
        return nullptr;
    }

    /// Rewrites i in place or replaces it with a new instruction. Returns whether it changed.
    bool rewrite(lil::instruction& i) {
        lil::opcode_category cat = lil::category(i.op());
        if (cat == lil::opcode_category::int_binary) {
            return rewrite_binary(i);
        }
        if (cat == lil::opcode_category::int_compare && is_constant(i.operand(0)) &&
            !is_constant(i.operand(1))) {
            lil::value* x = i.operand(0);
            i.set_operand(0, i.operand(1));
            i.set_operand(1, x);
            i.set_predicate(static_cast<u8>(swapped(i.int_pred())));
            work_.push_back(&i);
            return true;
        }
        if (cat == lil::opcode_category::cast) {
            lil::instruction* inner = as_instruction(i.operand(0));
            if (inner != nullptr && inner->op() == i.op() &&
                (i.op() == opcode::zext || i.op() == opcode::sext || i.op() == opcode::trunc)) {
                // ext (ext x) and trunc (trunc x) take one step.
                i.set_operand(0, inner->operand(0));
                work_.push_back(&i);
                work_.push_back(inner);
                return true;
            }
        }
        return false;
    }

    bool rewrite_binary(lil::instruction& i) {
        opcode op = i.op();
        const lil::type* t = i.ty();
        u32 w = t->integer_width();
        // Constants go on the right.
        if (commutative(op) && is_constant(i.operand(0)) && !is_constant(i.operand(1))) {
            lil::value* x = i.operand(0);
            i.set_operand(0, i.operand(1));
            i.set_operand(1, x);
            work_.push_back(&i);
            return true;
        }
        const apint* c = int_of(i.operand(1));
        if (c == nullptr) {
            return false;
        }
        // sub x, c -> add x, -c
        if (op == opcode::sub) {
            return replace_with(i, opcode::add, i.operand(0), int_const(t, c->neg()), 0);
        }
        // (x op c1) op c2 -> x op (c1 op c2), when the inner result has no other use.
        lil::instruction* inner = as_instruction(i.operand(0));
        if (commutative(op) && inner != nullptr && inner->op() == op && int_of(inner->operand(1)) &&
            inner->first_use()->next_use() == nullptr) {
            const apint& c1 = *int_of(inner->operand(1));
            apint combined = op == opcode::add    ? c1.add(*c)
                             : op == opcode::mul  ? c1.mul(*c)
                             : op == opcode::and_ ? c1.bit_and(*c)
                             : op == opcode::or_  ? c1.bit_or(*c)
                                                  : c1.bit_xor(*c);
            // Wrapping flags may not hold for the combined constant.
            u16 flags = (op == opcode::add || op == opcode::mul) ? 0 : i.flags();
            return replace_with(i, op, inner->operand(0), int_const(t, combined), flags);
        }
        // Powers of two.
        if (c->is_power_of_two()) {
            u32 k = c->count_trailing_zeros();
            lil::value* amount = int_const(t, apint(w, k));
            if (op == opcode::mul && k > 0) {
                u16 flags = i.flags() & lil::flag::nuw;
                if (k + 1 < w) {
                    flags |= i.flags() & lil::flag::nsw;
                }
                return replace_with(i, opcode::shl, i.operand(0), amount, flags);
            }
            if (op == opcode::udiv && k > 0) {
                return replace_with(i, opcode::lshr, i.operand(0), amount,
                                    i.flags() & lil::flag::exact);
            }
            if (op == opcode::urem) {
                return replace_with(i, opcode::and_, i.operand(0),
                                    int_const(t, c->sub(apint::one(w))), 0);
            }
        }
        return false;
    }

    bool replace_with(lil::instruction& i, opcode op, lil::value* x, lil::value* y, u16 flags) {
        lil::builder b(*m_);
        b.set_insert_point(&i);
        lil::instruction* next = b.binary(op, x, y, flags, i.name());
        next->set_location(i.location());
        replace(i, next);
        return true;
    }
};

} // namespace

std::unique_ptr<function_pass> create_instcombine() {
    return std::make_unique<instcombine>();
}

} // namespace alpine::opt
