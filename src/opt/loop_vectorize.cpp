// Loop vectorization: runs VF trips of a loop at once in 128-bit vectors.
//
// Candidates are innermost loops of one block that test at the bottom (after loop-rotate),
// with a preheader and one exit:
//
//   body(i, acc...):
//       ...
//       %i2 = add %i, 1
//       %c = icmp.slt %i2, %n        ; or ult or ne, or the inverse with the edges swapped
//       br %c, body(%i2, %acc2...), exit(...)
//
// Every value the vector loop computes has the same lane width W (compares give masks of W-bit
// lanes), and VF = 128 / W lanes fit a register; with AVX2 (the module's CPU is x86-64-v3 or
// later), VF = 256 / W for loops without compares, whose masks the backend keeps at 128 bits.
// Each instruction of the body takes one of these forms in the vector loop:
//
// - Addresses, and the integer arithmetic on the induction variable they come from, stay
//   scalar: they are computed for the first lane of each vector trip.
// - Loads and stores whose address grows by their own size each trip become vector loads and
//   stores at that address.
// - Arithmetic, compares, selects and casts become the same operation on vectors; loop
//   invariant operands are splatted in the vector preheader, and the induction variable used
//   as a value becomes a vector <i, i+1, ...> carried around the loop.
// - Reductions (a header parameter updated by add, mul, and, or, xor, or by fadd and fmul
//   allowing reassociation) accumulate VF partial results in a vector, combined after the
//   loop by halving shuffles.
//
// The cost model is SSE2's (AVX2 has the same operations at 256 bits): operations SSE2 has no
// instruction for (64-bit multiplies, shifts by varying amounts, divisions) leave the loop
// alone, since the backend would split them into one scalar operation per lane anyway.
//
// The vector loop runs in front of the original, which finishes the last trips:
//
//   preheader: count = n - start; if start < n and count >= VF and no store overlaps
//              another access, go to vector.ph, else to scalar.ph(start, init...)
//   vector.ph: end = start + count rounded down to VF; splats; initial accumulators
//   vector.body(j, ...): one vector trip; j += VF until j == end
//   middle(...): reduce the accumulators; leave to the exit if count was a multiple of VF,
//                else go to scalar.ph(end, reduced...)
//   scalar.ph(...): jmp body(...)
//
// Stores and accesses through different base pointers that alias analysis cannot tell apart
// are checked at run time: their address ranges over the whole loop must not overlap.
// Accesses through the same base must be to the same element in each trip.

#include "edges.hpp"
#include "loop_utils.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/alias.hpp"
#include "alpine/opt/passes.hpp"
#include "alpine/opt/scev.hpp"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace alpine::opt {

namespace {

/// Most pairs of accesses checked for overlap at run time.
constexpr usize max_runtime_checks = 8;

lil::instruction* as_instruction(lil::value* v) {
    return v->kind() == lil::value_kind::instruction ? static_cast<lil::instruction*>(v) : nullptr;
}

const lil::constant_int* as_constant(const lil::value* v) {
    return v->kind() == lil::value_kind::constant_int ? static_cast<const lil::constant_int*>(v)
                                                      : nullptr;
}

/// The lane width of a scalar type that can be a vector element here: integers of 8 to 64 bits,
/// f32 and f64. 0 for anything else.
u32 lane_width(const lil::type* t) {
    if (t->is_integer()) {
        u32 w = t->integer_width();
        return w == 8 || w == 16 || w == 32 || w == 64 ? w : 0;
    }
    if (t->is_float()) {
        u32 w = t->scalar_bits();
        return w == 32 || w == 64 ? w : 0;
    }
    return 0;
}

using lil::int_predicate;

/// The predicate with the operands swapped.
int_predicate swapped(int_predicate p) {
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
        return p;
    }
}

/// The predicate that holds exactly when p does not.
int_predicate inverted(int_predicate p) {
    switch (p) {
    case int_predicate::eq:
        return int_predicate::ne;
    case int_predicate::ne:
        return int_predicate::eq;
    case int_predicate::ult:
        return int_predicate::uge;
    case int_predicate::ule:
        return int_predicate::ugt;
    case int_predicate::ugt:
        return int_predicate::ule;
    case int_predicate::uge:
        return int_predicate::ult;
    case int_predicate::slt:
        return int_predicate::sge;
    case int_predicate::sle:
        return int_predicate::sgt;
    case int_predicate::sgt:
        return int_predicate::sle;
    case int_predicate::sge:
        return int_predicate::slt;
    }
    return p;
}

bool is_commutative(lil::opcode op) {
    switch (op) {
    case lil::opcode::add:
    case lil::opcode::mul:
    case lil::opcode::and_:
    case lil::opcode::or_:
    case lil::opcode::xor_:
    case lil::opcode::fadd:
    case lil::opcode::fmul:
        return true;
    default:
        return false;
    }
}

/// A load or store whose address is base plus offset, with offset an affine function of the
/// induction variable.
struct access {
    lil::instruction* inst = nullptr;
    lil::value* base = nullptr;
    affine offset;
    [[nodiscard]] bool is_store() const { return inst->op() == lil::opcode::store; }
    [[nodiscard]] lil::value* pointer() const { return inst->operand(is_store() ? 1 : 0); }
};

/// A header parameter that accumulates op(acc, x) each trip.
struct reduction {
    lil::block_param* param = nullptr;
    lil::instruction* update = nullptr;
    lil::value* operand = nullptr; ///< x
};

class vectorizer {
public:
    vectorizer(const loop& l, alias_analysis& aa) : loop_(l), se_(l), aa_(aa) {}

    /// Checks whether the loop can be vectorized, and how.
    bool analyze();
    void transform();

private:
    const loop& loop_;
    scalar_evolution se_;
    alias_analysis& aa_;

    lil::basic_block* head_ = nullptr;
    lil::basic_block* pre_ = nullptr;
    lil::basic_block* exit_ = nullptr;
    const induction* iv_ = nullptr;
    lil::instruction* next_ = nullptr; ///< i + 1
    lil::instruction* test_ = nullptr;
    lil::value* bound_ = nullptr;
    lil::int_predicate pred_ = lil::int_predicate::ne; ///< Keep looping while next pred bound.
    usize back_ = 0;                                   ///< Index of the back edge.
    std::vector<reduction> reductions_;
    std::vector<access> accesses_;
    std::vector<std::pair<const access*, const access*>> checks_;
    u32 width_ = 0;
    u32 vf_ = 0;

    std::unordered_map<const lil::value*, bool> can_scalar_;
    std::unordered_map<const lil::value*, bool> can_vector_;

    // Transformation state.
    lil::module* m_ = nullptr;
    lil::basic_block* vector_ph_ = nullptr;
    lil::basic_block* vector_body_ = nullptr;
    lil::value* j_ = nullptr;
    lil::value* end_ = nullptr;
    std::unordered_map<const lil::value*, lil::value*> scalar_;
    std::unordered_map<const lil::value*, lil::value*> vector_;
    std::unordered_map<const lil::value*, lil::value*> splats_;
    /// Vector header parameters: the parameter, its value on entry and on the back edge.
    struct carried {
        lil::block_param* param;
        lil::value* init;
        lil::value* next = nullptr;
    };
    std::vector<carried> carried_;
    lil::block_param* vector_iv_ = nullptr;

    bool invariant(const lil::value* v) const { return !detail::defined_in(v, loop_); }
    bool reduction_param(const lil::value* v) const {
        return std::ranges::any_of(reductions_, [&](const reduction& r) { return r.param == v; });
    }
    bool use_width(const lil::type* t);
    bool find_exit_test();
    bool find_reductions();
    bool find_accesses();
    bool check_dependences();
    bool can_scalar(lil::value* v);
    bool can_vector(lil::value* v);
    bool vector_operation(const lil::instruction& i);

    /// The alignment of a vector access in place of a scalar one: the scalar's, which a
    /// vector of its type would not have by default.
    u64 element_align(const lil::instruction& i) const {
        return i.align() != 0 ? i.align() : width_ / 8;
    }
    const lil::type* vector_type(const lil::type* element) const {
        return m_->types().vector(element, vf_);
    }
    lil::value* splat(lil::value* v);
    lil::value* scalar_at(lil::value* v, lil::value* iv,
                          std::unordered_map<const lil::value*, lil::value*>& memo, lil::builder& b,
                          bool keep_flags);
    lil::value* vector_of(lil::value* v, lil::builder& b);
    lil::value* reduce(const reduction& r, lil::value* v, lil::builder& b);
    lil::value* identity(const reduction& r);
};

bool vectorizer::use_width(const lil::type* t) {
    u32 w = lane_width(t);
    if (w == 0 || (width_ != 0 && w != width_)) {
        return false;
    }
    width_ = w;
    return true;
}

bool vectorizer::find_exit_test() {
    lil::instruction* term = head_->terminator();
    if (term->op() != lil::opcode::br) {
        return false;
    }
    back_ = term->target(0) == head_ ? 0 : 1;
    if (term->target(back_) != head_ || term->target(1 - back_) == head_) {
        return false;
    }
    exit_ = term->target(1 - back_);
    test_ = as_instruction(term->operand(0));
    if (test_ == nullptr || test_->op() != lil::opcode::icmp || test_->parent() != head_ ||
        test_->use_count() != 1) {
        return false;
    }
    // Find the induction variable the test compares, stepping by one.
    lil::int_predicate p = test_->int_pred();
    lil::value* lhs = test_->operand(0);
    lil::value* rhs = test_->operand(1);
    if (invariant(lhs)) {
        std::swap(lhs, rhs);
        p = swapped(p);
    }
    if (!invariant(rhs)) {
        return false;
    }
    if (back_ == 1) {
        p = inverted(p);
    }
    if (p != lil::int_predicate::slt && p != lil::int_predicate::ult &&
        p != lil::int_predicate::ne) {
        return false;
    }
    next_ = as_instruction(lhs);
    if (next_ == nullptr || next_->parent() != head_ || next_->op() != lil::opcode::add) {
        return false;
    }
    for (const induction& iv : se_.inductions()) {
        if (!iv.step.is_one()) {
            continue;
        }
        const lil::constant_int* one = nullptr;
        if (next_->operand(0) == iv.param) {
            one = as_constant(next_->operand(1));
        } else if (next_->operand(1) == iv.param) {
            one = as_constant(next_->operand(0));
        }
        if (one != nullptr && one->get().is_one() &&
            term->target_args(back_)[iv.param->index()].get() == next_) {
            iv_ = &iv;
        }
    }
    if (iv_ == nullptr) {
        return false;
    }
    bound_ = rhs;
    pred_ = p;
    return true;
}

bool vectorizer::find_reductions() {
    lil::instruction* term = head_->terminator();
    std::span<const lil::use> next = term->target_args(back_);
    for (lil::block_param* p : head_->params()) {
        if (p == iv_->param) {
            continue;
        }
        lil::instruction* u = as_instruction(next[p->index()].get());
        if (u == nullptr || u->parent() != head_ || u->operand_count() != 2 ||
            !is_commutative(u->op()) || p->use_count() != 1 || !use_width(p->ty())) {
            return false;
        }
        if ((u->op() == lil::opcode::fadd || u->op() == lil::opcode::fmul) &&
            !u->has_flag(lil::flag::reassoc)) {
            return false;
        }
        if (u->op() == lil::opcode::mul && (width_ == 8 || width_ == 64)) {
            return false;
        }
        usize k = u->operand(0) == p ? 1 : 0;
        if (u->operand(1 - k) != p || u->operand(k) == p) {
            return false;
        }
        // The update may only go around the loop and out of it.
        for (lil::use* use = u->first_use(); use != nullptr; use = use->next_use()) {
            if (use->user() != term) {
                return false;
            }
        }
        reductions_.push_back({p, u, u->operand(k)});
    }
    return true;
}

bool vectorizer::find_accesses() {
    for (lil::instruction& i : head_->instructions()) {
        if (i.op() == lil::opcode::call ||
            (i.op() == lil::opcode::load && i.has_flag(lil::flag::volatile_))) {
            return false;
        }
        if (i.op() == lil::opcode::store && i.has_flag(lil::flag::volatile_)) {
            return false;
        }
        if (i.op() != lil::opcode::store && !i.is_terminator() && has_side_effects(i)) {
            return false;
        }
        if (i.op() != lil::opcode::load && i.op() != lil::opcode::store) {
            continue;
        }
        access a{&i, nullptr, {}};
        const lil::type* t = a.is_store() ? i.operand(0)->ty() : i.ty();
        if (!use_width(t)) {
            return false;
        }
        // Walk the address back to a loop-invariant base through ptradds.
        u32 w = iv_->param->ty()->integer_width();
        affine offset{apint::zero(w), apint::zero(w), {}};
        lil::value* p = a.pointer();
        while (!invariant(p)) {
            lil::instruction* add = as_instruction(p);
            if (add == nullptr || add->op() != lil::opcode::ptradd) {
                return false;
            }
            std::optional<affine> step = se_.evaluate(add->operand(1), *iv_);
            if (!step) {
                return false;
            }
            affine sum{offset.scale.add(step->scale), offset.constant.add(step->constant),
                       offset.terms};
            for (const auto& term : step->terms) {
                auto it = std::ranges::find_if(
                    sum.terms, [&](const auto& s) { return s.first == term.first; });
                if (it != sum.terms.end()) {
                    it->second = it->second.add(term.second);
                } else {
                    sum.terms.push_back(term);
                }
            }
            offset = std::move(sum);
            p = add->operand(0);
        }
        if (offset.scale != apint(w, width_ / 8) || !can_scalar(a.pointer())) {
            return false;
        }
        a.base = p;
        a.offset = std::move(offset);
        accesses_.push_back(std::move(a));
    }
    return true;
}

bool vectorizer::check_dependences() {
    for (const access& s : accesses_) {
        if (!s.is_store()) {
            continue;
        }
        for (const access& a : accesses_) {
            if (&a == &s || (a.is_store() && &a < &s)) {
                continue; // each pair of stores once
            }
            if (a.base == s.base && a.offset.same_terms(s.offset)) {
                if (a.offset.constant != s.offset.constant) {
                    return false; // a dependence between different trips
                }
                continue;
            }
            if (aa_.alias({a.base, 0}, {s.base, 0}) == alias_result::no) {
                continue;
            }
            checks_.emplace_back(&s, &a);
            if (checks_.size() > max_runtime_checks) {
                return false;
            }
        }
    }
    return true;
}

bool vectorizer::can_scalar(lil::value* v) {
    if (invariant(v) || v == iv_->param) {
        return v->kind() != lil::value_kind::constant_poison;
    }
    if (auto it = can_scalar_.find(v); it != can_scalar_.end()) {
        return it->second;
    }
    lil::instruction* i = as_instruction(v);
    bool ok = i != nullptr && i->op() != lil::opcode::load && i->op() != lil::opcode::store &&
              i->op() != lil::opcode::alloca && !i->is_terminator() && !has_side_effects(*i) &&
              lil::category(i->op()) != lil::opcode_category::vector && !i->ty()->is_vector();
    can_scalar_[v] = false; // no cycles in a block, but be safe
    for (usize n = 0; ok && n < i->operand_count(); ++n) {
        ok = can_scalar(i->operand(n));
    }
    can_scalar_[v] = ok;
    return ok;
}

/// Whether SSE2 does the operation on vectors of the loop's lanes in a few instructions.
bool vectorizer::vector_operation(const lil::instruction& i) {
    auto constant_amount = [&](const lil::value* v) {
        const lil::constant_int* c = as_constant(v);
        return c != nullptr && c->get().ult(apint(c->get().width(), width_));
    };
    switch (i.op()) {
    case lil::opcode::add:
    case lil::opcode::sub:
    case lil::opcode::and_:
    case lil::opcode::or_:
    case lil::opcode::xor_:
        return i.ty()->is_integer(width_);
    case lil::opcode::mul:
        return i.ty()->is_integer(width_) && (width_ == 16 || width_ == 32);
    case lil::opcode::shl:
    case lil::opcode::lshr:
        return i.ty()->is_integer(width_) && width_ >= 16 && constant_amount(i.operand(1));
    case lil::opcode::ashr:
        return i.ty()->is_integer(width_) && (width_ == 16 || width_ == 32) &&
               constant_amount(i.operand(1));
    case lil::opcode::fadd:
    case lil::opcode::fsub:
    case lil::opcode::fmul:
    case lil::opcode::fdiv:
    case lil::opcode::fneg:
        return lane_width(i.ty()) == width_;
    case lil::opcode::icmp: {
        if (!i.operand(0)->ty()->is_integer(width_)) {
            return false;
        }
        auto p = i.int_pred();
        return width_ != 64 || p == lil::int_predicate::eq || p == lil::int_predicate::ne;
    }
    case lil::opcode::fcmp: {
        auto p = i.float_pred();
        return lane_width(i.operand(0)->ty()) == width_ && i.operand(0)->ty()->is_float() &&
               p != lil::float_predicate::one && p != lil::float_predicate::ueq;
    }
    case lil::opcode::select:
        return lane_width(i.ty()) == width_;
    case lil::opcode::zext:
    case lil::opcode::sext:
        // A mask to 0 or 1 (or -1) in lanes of the same width.
        return i.operand(0)->ty()->is_bool() && i.ty()->is_integer(width_);
    case lil::opcode::bitcast:
        return lane_width(i.ty()) == width_ && lane_width(i.operand(0)->ty()) == width_;
    case lil::opcode::sitofp:
        return width_ == 32 && i.operand(0)->ty()->is_integer(32) && i.ty()->is_float();
    case lil::opcode::fptosi:
        return width_ == 32 && i.operand(0)->ty()->is_float() && i.ty()->is_integer(32);
    default:
        return false;
    }
}

bool vectorizer::can_vector(lil::value* v) {
    if (invariant(v)) {
        // Masks are only made by compares in the loop.
        return lane_width(v->ty()) == width_;
    }
    if (v == iv_->param) {
        return v->ty()->is_integer(width_);
    }
    if (auto it = can_vector_.find(v); it != can_vector_.end()) {
        return it->second;
    }
    lil::instruction* i = as_instruction(v);
    bool ok = false;
    if (i != nullptr && i->op() == lil::opcode::load) {
        ok = std::ranges::any_of(accesses_, [&](const access& a) { return a.inst == i; });
    } else if (i != nullptr && i != test_ && vector_operation(*i)) {
        ok = true;
        for (usize n = 0; ok && n < i->operand_count(); ++n) {
            lil::value* o = i->operand(n);
            if (i->op() == lil::opcode::select && n == 0) {
                // The condition is a mask of the same lanes, from a compare in the loop.
                lil::instruction* c = as_instruction(o);
                ok = c != nullptr && !invariant(c) && can_vector(c);
            } else if ((i->op() == lil::opcode::zext || i->op() == lil::opcode::sext)) {
                ok = !invariant(o) && can_vector(o);
            } else if (lil::category(i->op()) == lil::opcode_category::int_binary && n == 1 &&
                       (i->op() == lil::opcode::shl || i->op() == lil::opcode::lshr ||
                        i->op() == lil::opcode::ashr)) {
                ok = true; // a constant amount, checked above
            } else {
                ok = can_vector(o);
            }
        }
    }
    can_vector_[v] = ok;
    return ok;
}

bool vectorizer::analyze() {
    if (!loop_.children().empty() || loop_.blocks().size() != 1 || !se_.canonical() ||
        loop_.preheader() == nullptr) {
        return false;
    }
    head_ = loop_.header();
    pre_ = loop_.preheader();
    if (head_ == head_->parent()->entry() || !find_exit_test()) {
        return false;
    }
    // Everything defined in the loop and used after it goes through the exit's arguments.
    for (lil::instruction& i : head_->instructions()) {
        for (lil::use* u = i.first_use(); u != nullptr; u = u->next_use()) {
            if (u->user()->parent() != head_) {
                return false;
            }
        }
    }
    for (lil::block_param* p : head_->params()) {
        for (lil::use* u = p->first_use(); u != nullptr; u = u->next_use()) {
            if (u->user()->parent() != head_) {
                return false;
            }
        }
    }
    if (!find_reductions() || !find_accesses()) {
        return false;
    }
    // The values the vector loop needs: what is stored and what is accumulated. The test
    // and the induction variable's update are replaced by the vector loop's own.
    bool any = false;
    for (const access& a : accesses_) {
        if (a.is_store()) {
            any = true;
            if (!can_vector(a.inst->operand(0))) {
                return false;
            }
        }
    }
    for (const reduction& r : reductions_) {
        any = true;
        if (!can_vector(r.operand)) {
            return false;
        }
    }
    if (!any || width_ == 0) {
        return false;
    }
    // As many lanes as fit a register: 128 bits, or 256 with AVX2. Masks are 128 bits wide
    // whatever the lanes they were made from, so loops that compare stay at 128 bits.
    u32 bits = head_->parent()->parent()->cpu().vector_bits();
    bool compares = std::ranges::any_of(can_vector_, [](const auto& entry) {
        const lil::instruction* i = as_instruction(const_cast<lil::value*>(entry.first));
        return entry.second && i != nullptr &&
               (i->op() == lil::opcode::icmp || i->op() == lil::opcode::fcmp);
    });
    vf_ = (compares ? 128 : bits) / width_;
    // Reduction parameters are only read by their update.
    for (const auto& [v, ok] : can_vector_) {
        if (ok && reduction_param(v)) {
            return false;
        }
    }
    // What leaves the loop must be computable after the vector loop.
    lil::instruction* term = head_->terminator();
    for (const lil::use& u : term->target_args(1 - back_)) {
        lil::value* v = u.get();
        bool known =
            invariant(v) || v == next_ || v == iv_->param ||
            std::ranges::any_of(reductions_, [&](const reduction& r) { return r.update == v; });
        if (!known) {
            return false;
        }
    }
    // The induction variable's update is only tested, passed back and out, or used as a value
    // the vector loop computes.
    return check_dependences();
}

lil::value* vectorizer::splat(lil::value* v) {
    if (auto it = splats_.find(v); it != splats_.end()) {
        return it->second;
    }
    const lil::type* t = vector_type(v->ty());
    lil::value* r = nullptr;
    if (v->kind() == lil::value_kind::constant_poison) {
        r = m_->get_poison(t);
    } else if (v->is_constant()) {
        r = m_->get_splat(t, v);
    } else {
        lil::builder b(*m_);
        b.set_insert_point(vector_ph_->terminator());
        lil::value* zero = m_->get_int(m_->types().i64(), 0);
        lil::value* one = b.insert_element(m_->get_poison(t), v, zero);
        lil::value* mask = m_->get_splat(m_->types().vector(m_->types().i32(), vf_),
                                         m_->get_int(m_->types().i32(), 0));
        r = b.shuffle_vector(one, m_->get_poison(t), mask);
    }
    splats_[v] = r;
    return r;
}

/// v for the trip where the induction variable is iv, computed in the scalar form at the
/// builder's position. Flags that promise no overflow are dropped unless keep_flags: they hold
/// for the trips the loop runs, but not necessarily for the bound.
lil::value* vectorizer::scalar_at(lil::value* v, lil::value* iv,
                                  std::unordered_map<const lil::value*, lil::value*>& memo,
                                  lil::builder& b, bool keep_flags) {
    if (v == iv_->param) {
        return iv;
    }
    if (invariant(v)) {
        return v;
    }
    if (auto it = memo.find(v); it != memo.end()) {
        return it->second;
    }
    lil::instruction* i = as_instruction(v);
    std::vector<lil::value*> ops;
    for (usize n = 0; n < i->operand_count(); ++n) {
        ops.push_back(scalar_at(i->operand(n), iv, memo, b, keep_flags));
    }
    usize next = 0;
    lil::instruction* c = b.clone(
        *i, [&](lil::value*) { return ops[next++]; }, [](lil::basic_block* x) { return x; });
    if (!keep_flags) {
        c->set_flags(0);
    }
    memo[v] = c;
    return c;
}

lil::value* vectorizer::vector_of(lil::value* v, lil::builder& b) {
    if (invariant(v)) {
        return splat(v);
    }
    if (auto it = vector_.find(v); it != vector_.end()) {
        return it->second;
    }
    lil::type_table& types = m_->types();
    lil::value* r = nullptr;
    if (v == iv_->param) {
        // <j, j+1, ...>, carried around the loop and stepped by VF.
        if (vector_iv_ == nullptr) {
            const lil::type* t = vector_type(v->ty());
            std::vector<lil::value*> lanes;
            for (u32 k = 0; k < vf_; ++k) {
                lanes.push_back(m_->get_int(v->ty(), k));
            }
            lil::builder pb(*m_);
            pb.set_insert_point(vector_ph_->terminator());
            lil::value* init = pb.add(splat(iv_->init), m_->get_vector(t, lanes));
            vector_iv_ = vector_body_->add_param(t, "vec.iv");
            carried_.push_back({vector_iv_, init});
        }
        r = vector_iv_;
    } else {
        lil::instruction* i = as_instruction(v);
        std::vector<lil::value*> ops;
        for (usize n = 0; n < i->operand_count(); ++n) {
            ops.push_back(i->op() == lil::opcode::load ? scalar_.at(i->operand(n))
                                                       : vector_of(i->operand(n), b));
        }
        const lil::type* t = vector_type(i->ty());
        switch (lil::category(i->op())) {
        case lil::opcode_category::memory:
            r = b.load(t, ops[0], element_align(*i));
            break;
        case lil::opcode_category::int_binary:
        case lil::opcode_category::float_binary:
            r = b.binary(i->op(), ops[0], ops[1], i->flags());
            break;
        case lil::opcode_category::float_unary:
            r = b.fneg(ops[0], i->flags());
            break;
        case lil::opcode_category::int_compare:
            r = b.icmp(i->int_pred(), ops[0], ops[1]);
            break;
        case lil::opcode_category::float_compare:
            r = b.fcmp(i->float_pred(), ops[0], ops[1], i->flags());
            break;
        case lil::opcode_category::select:
            r = b.select(ops[0], ops[1], ops[2]);
            break;
        case lil::opcode_category::cast:
            r = b.cast(i->op(), ops[0], t);
            break;
        default:
            ALPINE_UNREACHABLE("not a vectorizable instruction");
        }
        (void)types;
    }
    vector_[v] = r;
    return r;
}

lil::value* vectorizer::identity(const reduction& r) {
    const lil::type* t = r.param->ty();
    switch (r.update->op()) {
    case lil::opcode::add:
    case lil::opcode::or_:
    case lil::opcode::xor_:
        return m_->get_int(t, 0);
    case lil::opcode::mul:
        return m_->get_int(t, 1);
    case lil::opcode::and_:
        return m_->get_int(t, apint::all_ones(t->integer_width()));
    case lil::opcode::fadd:
        return m_->get_float(t, -0.0);
    case lil::opcode::fmul:
        return m_->get_float(t, 1.0);
    default:
        ALPINE_UNREACHABLE("not a reduction");
    }
}

/// Combines the lanes of v with the reduction's operation: halves the vector until one lane
/// is left. Each step moves the upper half of the lanes still in use down; the rest are
/// poison.
lil::value* vectorizer::reduce(const reduction& r, lil::value* v, lil::builder& b) {
    lil::type_table& types = m_->types();
    const lil::type* mask_type = types.vector(types.i32(), vf_);
    for (u32 half = vf_ / 2; half >= 1; half /= 2) {
        std::vector<lil::value*> lanes;
        for (u32 k = 0; k < vf_; ++k) {
            lanes.push_back(k < half ? static_cast<lil::value*>(m_->get_int(types.i32(), k + half))
                                     : m_->get_poison(types.i32()));
        }
        lil::value* moved =
            b.shuffle_vector(v, m_->get_poison(v->ty()), m_->get_vector(mask_type, lanes));
        v = b.binary(r.update->op(), v, moved,
                     r.update->flags() & ~(lil::flag::nsw | lil::flag::nuw));
    }
    return b.extract_element(v, m_->get_int(types.i64(), 0));
}

void vectorizer::transform() {
    lil::function& f = *head_->parent();
    m_ = f.parent();
    lil::type_table& types = m_->types();
    const lil::type* iv_type = iv_->param->ty();
    lil::instruction* term = head_->terminator();
    std::vector<lil::value*> inits;
    for (const lil::use& u : pre_->terminator()->operands()) {
        inits.push_back(u.get());
    }
    lil::value* start = iv_->init;

    auto place = [&](std::string_view name) {
        lil::basic_block* b =
            f.create_block(m_->intern(std::string(head_->name()) + std::string(name)));
        f.blocks().remove(b);
        f.blocks().insert_before(head_, b);
        b->set_location(head_->location());
        return b;
    };
    vector_ph_ = place(".vector.ph");
    vector_body_ = place(".vector");
    lil::basic_block* middle = place(".middle");
    lil::basic_block* scalar_ph = place(".scalar.ph");

    // The preheader decides whether the vector loop runs.
    lil::builder b(*m_);
    b.set_location(pre_->terminator()->location());
    b.set_insert_point(pre_->terminator());
    lil::value* count = b.sub(bound_, start);
    lil::value* ok = b.icmp(lil::int_predicate::uge, count, m_->get_int(iv_type, vf_));
    lil::int_predicate order =
        pred_ == lil::int_predicate::slt ? lil::int_predicate::slt : lil::int_predicate::ult;
    ok = b.binary(lil::opcode::and_, ok, b.icmp(order, start, bound_));
    std::unordered_map<const lil::value*, lil::value*> at_start;
    std::unordered_map<const lil::value*, lil::value*> at_end;
    for (const auto& [x, y] : checks_) {
        // [start, end) of each access over the whole loop; end is the address of trip n.
        auto range = [&](const access* a) {
            lil::value* lo = scalar_at(a->pointer(), start, at_start, b, false);
            lil::value* hi = scalar_at(a->pointer(), bound_, at_end, b, false);
            // One statement each: the order of function arguments is unspecified, and the
            // instructions must come out the same with every compiler.
            lil::value* lo_int = b.cast(lil::opcode::ptrtoint, lo, types.i64());
            lil::value* hi_int = b.cast(lil::opcode::ptrtoint, hi, types.i64());
            return std::pair{lo_int, hi_int};
        };
        auto [xlo, xhi] = range(x);
        auto [ylo, yhi] = range(y);
        lil::value* below = b.icmp(lil::int_predicate::ule, xhi, ylo);
        lil::value* above = b.icmp(lil::int_predicate::ule, yhi, xlo);
        lil::value* apart = b.binary(lil::opcode::or_, below, above);
        ok = b.binary(lil::opcode::and_, ok, apart);
    }
    std::vector<lil::value*> scalar_args = inits;
    lil::instruction* old = pre_->terminator();
    b.set_insert_point(old);
    b.br(ok, {vector_ph_}, {scalar_ph, scalar_args});
    old->erase_from_parent();

    // Vector preheader: where the vector loop stops.
    b.set_insert_point(vector_ph_);
    lil::value* rem = b.binary(lil::opcode::and_, count, m_->get_int(iv_type, vf_ - 1));
    end_ = b.add(start, b.sub(count, rem));
    lil::instruction* enter = b.jmp({vector_body_});

    // Vector loop.
    j_ = vector_body_->add_param(iv_type, "vec.index");
    std::vector<lil::block_param*> accs;
    for (const reduction& r : reductions_) {
        const lil::type* t = vector_type(r.param->ty());
        b.set_insert_point(enter);
        lil::value* init = b.insert_element(m_->get_splat(t, identity(r)), inits[r.param->index()],
                                            m_->get_int(types.i64(), 0));
        lil::block_param* acc = vector_body_->add_param(t, "vec.acc");
        accs.push_back(acc);
        carried_.push_back({acc, init});
        vector_[r.param] = acc;
    }
    b.set_insert_point(vector_body_);
    for (lil::instruction& i : head_->instructions()) {
        if (i.is_terminator()) {
            break;
        }
        if (i.op() == lil::opcode::load || i.op() == lil::opcode::store) {
            // The address of the first lane.
            lil::value* p = i.operand(i.op() == lil::opcode::store ? 1 : 0);
            scalar_[p] = scalar_at(p, j_, scalar_, b, true);
        }
        if (i.op() == lil::opcode::store) {
            b.store(vector_of(i.operand(0), b), scalar_.at(i.operand(1)), element_align(i));
        } else if (auto it = can_vector_.find(&i); it != can_vector_.end() && it->second) {
            vector_of(&i, b);
        }
    }
    std::vector<lil::value*> results;
    for (usize k = 0; k < reductions_.size(); ++k) {
        const reduction& r = reductions_[k];
        lil::value* acc =
            b.binary(r.update->op(), accs[k], vector_of(r.operand, b), r.update->flags());
        carried_[std::ranges::find_if(carried_,
                                      [&](const carried& c) { return c.param == accs[k]; }) -
                 carried_.begin()]
            .next = acc;
        results.push_back(acc);
    }
    lil::value* step = m_->get_int(iv_type, vf_);
    lil::value* j2 = b.add(j_, step);
    if (vector_iv_ != nullptr) {
        auto it =
            std::ranges::find_if(carried_, [&](const carried& c) { return c.param == vector_iv_; });
        it->next = b.add(vector_iv_, splat(step));
    }
    lil::value* more = b.icmp(lil::int_predicate::ne, j2, end_);
    std::vector<lil::value*> back{j2};
    std::vector<lil::value*> entry{start};
    for (const carried& c : carried_) {
        back.push_back(c.next);
        entry.push_back(c.init);
    }
    b.br(more, {vector_body_, back}, {middle, results});
    detail::replace_terminator(enter, {{vector_body_, entry}});

    // Middle: combine the accumulators, then leave or finish in the scalar loop.
    b.set_insert_point(middle);
    std::vector<lil::value*> reduced;
    for (usize k = 0; k < reductions_.size(); ++k) {
        lil::block_param* v = middle->add_param(results[k]->ty());
        reduced.push_back(reduce(reductions_[k], v, b));
    }
    std::vector<lil::value*> out;
    for (const lil::use& u : term->target_args(1 - back_)) {
        lil::value* v = u.get();
        if (v == next_) {
            v = bound_;
        } else if (v == iv_->param) {
            v = b.sub(bound_, m_->get_int(iv_type, 1));
        } else {
            for (usize k = 0; k < reductions_.size(); ++k) {
                if (reductions_[k].update == v) {
                    v = reduced[k];
                }
            }
        }
        out.push_back(v);
    }
    std::vector<lil::value*> resume;
    for (lil::block_param* p : head_->params()) {
        lil::value* v = p == iv_->param ? end_ : nullptr;
        for (usize k = 0; k < reductions_.size(); ++k) {
            if (reductions_[k].param == p) {
                v = reduced[k];
            }
        }
        resume.push_back(v);
    }
    lil::value* done = b.icmp(lil::int_predicate::eq, rem, m_->get_int(iv_type, 0));
    b.br(done, {exit_, out}, {scalar_ph, resume});

    // The scalar loop's new preheader.
    std::vector<lil::value*> params;
    for (lil::block_param* p : head_->params()) {
        params.push_back(scalar_ph->add_param(p->ty(), p->name()));
    }
    b.set_insert_point(scalar_ph);
    b.jmp({head_, params});
}

class loop_vectorize final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "loop-vectorize"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        bool changed = detail::canonicalize_loops(f);
        std::unordered_set<const lil::basic_block*> done;
        for (usize round = 0; round < 64; ++round) {
            lil::dominator_tree dom(f);
            loop_info loops(f, dom);
            alias_analysis aa(f);
            bool vectorized = false;
            for (loop* l : loops.innermost_first()) {
                if (done.contains(l->header())) {
                    continue;
                }
                done.insert(l->header());
                if (needs_lcssa(*l) && detail::form_lcssa(*l, dom)) {
                    changed = true;
                    vectorized = true; // look again with the loop in closed form
                    done.erase(l->header());
                    break;
                }
                vectorizer v(*l, aa);
                if (v.analyze()) {
                    v.transform();
                    changed = vectorized = true;
                    break;
                }
            }
            if (!vectorized) {
                break;
            }
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    /// Whether a value of a single-block loop is used outside it other than by its own
    /// terminator's exit arguments.
    static bool needs_lcssa(const loop& l) {
        if (l.blocks().size() != 1 || l.exits().size() != 1) {
            return false;
        }
        const lil::basic_block* head = l.header();
        auto outside = [&](const lil::value* v) {
            for (lil::use* u = v->first_use(); u != nullptr; u = u->next_use()) {
                if (u->user()->parent() != head) {
                    return true;
                }
            }
            return false;
        };
        for (const lil::instruction& i : head->instructions()) {
            if (outside(&i)) {
                return true;
            }
        }
        return std::ranges::any_of(head->params(), outside);
    }
};

} // namespace

std::unique_ptr<function_pass> create_loop_vectorize() {
    return std::make_unique<loop_vectorize>();
}

} // namespace alpine::opt
