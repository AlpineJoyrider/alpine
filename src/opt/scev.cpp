#include "alpine/opt/scev.hpp"

#include "loop_utils.hpp"

#include "alpine/lil/dominators.hpp"
#include "alpine/opt/fold.hpp"

#include <algorithm>
#include <functional>

namespace alpine::opt {

namespace {

const lil::constant_int* as_constant(const lil::value* v) {
    return v->kind() == lil::value_kind::constant_int ? static_cast<const lil::constant_int*>(v)
                                                      : nullptr;
}

lil::instruction* as_instruction(lil::value* v) {
    return v->kind() == lil::value_kind::instruction ? static_cast<lil::instruction*>(v) : nullptr;
}

affine scaled(const affine& a, const apint& k) {
    affine r{a.scale.mul(k), a.constant.mul(k), {}};
    for (const auto& [v, c] : a.terms) {
        r.terms.emplace_back(v, c.mul(k));
    }
    return r;
}

affine sum(const affine& a, const affine& b) {
    affine r{a.scale.add(b.scale), a.constant.add(b.constant), a.terms};
    for (const auto& [v, c] : b.terms) {
        bool merged = false;
        for (auto& [w, d] : r.terms) {
            if (w == v) {
                d = d.add(c);
                merged = true;
            }
        }
        if (!merged) {
            r.terms.emplace_back(v, c);
        }
    }
    std::erase_if(r.terms, [](const auto& t) { return t.second.is_zero(); });
    return r;
}

} // namespace

bool affine::same_offset(const affine& other) const {
    return constant == other.constant && same_terms(other);
}

bool affine::same_terms(const affine& other) const {
    if (terms.size() != other.terms.size()) {
        return false;
    }
    for (const auto& [v, c] : terms) {
        bool found = false;
        for (const auto& [w, d] : other.terms) {
            found = found || (v == w && c == d);
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

scalar_evolution::scalar_evolution(const loop& l) : loop_(l) {
    if (l.preheader() == nullptr || l.latches().size() != 1) {
        return;
    }
    lil::basic_block* head = l.header();
    latch_ = l.latches()[0];
    const lil::instruction* back = latch_->terminator();
    usize back_edge = back->target_count();
    for (usize t = 0; t < back->target_count(); ++t) {
        if (back->target(t) == head) {
            if (back_edge != back->target_count()) {
                return; // two edges back to the header
            }
            back_edge = t;
        } else if (!l.contains(back->target(t))) {
            exit_ = back->target(t);
        }
    }
    const lil::instruction* enter = l.preheader()->terminator();
    if (back_edge == back->target_count() || enter->op() != lil::opcode::jmp) {
        return;
    }
    canonical_ = true;
    std::span<const lil::use> next = back->target_args(back_edge);
    for (usize n = 0; n < head->params().size(); ++n) {
        lil::block_param* p = head->param(n);
        if (!p->ty()->is_integer()) {
            continue;
        }
        // The next value is p plus or minus constants, perhaps through a chain of them (as
        // unrolling leaves behind).
        apint s = apint::zero(p->ty()->integer_width());
        lil::value* v = next[n].get();
        bool found = false;
        for (usize depth = 0; depth < 64 && !found; ++depth) {
            lil::instruction* update = as_instruction(v);
            if (update == nullptr || update->operand_count() != 2 ||
                (update->op() != lil::opcode::add && update->op() != lil::opcode::sub)) {
                break;
            }
            const lil::constant_int* step = as_constant(update->operand(1));
            lil::value* from = update->operand(0);
            if (step == nullptr && update->op() == lil::opcode::add) {
                step = as_constant(update->operand(0));
                from = update->operand(1);
            }
            if (step == nullptr) {
                break;
            }
            s = update->op() == lil::opcode::add ? s.add(step->get()) : s.sub(step->get());
            v = from;
            found = v == p;
        }
        if (!found) {
            continue;
        }
        inductions_.push_back({p, enter->operand(n), s});
    }
}

const induction* scalar_evolution::induction_of(const lil::value* v) const {
    for (const induction& iv : inductions_) {
        if (iv.param == v) {
            return &iv;
        }
    }
    return nullptr;
}

std::optional<affine> scalar_evolution::evaluate(lil::value* v, const induction& iv) const {
    u32 width = iv.param->ty()->integer_width();
    if (!v->ty()->is_integer(width)) {
        return std::nullopt;
    }
    if (v == iv.param) {
        return affine{apint::one(width), apint::zero(width), {}};
    }
    if (const lil::constant_int* c = as_constant(v)) {
        return affine{apint::zero(width), c->get(), {}};
    }
    if (!detail::defined_in(v, loop_)) {
        if (v->kind() == lil::value_kind::constant_poison) {
            return std::nullopt;
        }
        return affine{apint::zero(width), apint::zero(width), {{v, apint::one(width)}}};
    }
    lil::instruction* i = as_instruction(v);
    if (i == nullptr || i->operand_count() != 2) {
        return std::nullopt;
    }
    switch (i->op()) {
    case lil::opcode::add:
    case lil::opcode::sub: {
        auto a = evaluate(i->operand(0), iv);
        auto b = evaluate(i->operand(1), iv);
        if (!a || !b) {
            return std::nullopt;
        }
        return sum(*a, i->op() == lil::opcode::add ? *b : scaled(*b, apint::all_ones(width)));
    }
    case lil::opcode::mul: {
        for (usize k = 0; k < 2; ++k) {
            if (const lil::constant_int* c = as_constant(i->operand(k))) {
                auto a = evaluate(i->operand(1 - k), iv);
                return a ? std::optional<affine>(scaled(*a, c->get())) : std::nullopt;
            }
        }
        return std::nullopt;
    }
    case lil::opcode::shl: {
        const lil::constant_int* c = as_constant(i->operand(1));
        if (c == nullptr || !c->get().fits_u64() || c->get().low_u64() >= width) {
            return std::nullopt;
        }
        auto a = evaluate(i->operand(0), iv);
        if (!a) {
            return std::nullopt;
        }
        return scaled(*a, apint::one(width).shl(static_cast<u32>(c->get().low_u64())));
    }
    default:
        return std::nullopt;
    }
}

std::optional<u64> scalar_evolution::trip_count(u64 limit) const {
    if (!canonical_ || exit_ == nullptr) {
        return std::nullopt;
    }
    // The latch must be the only way out.
    for (lil::basic_block* b : loop_.blocks()) {
        if (b == latch_) {
            continue;
        }
        for (lil::basic_block* s : lil::successors(b)) {
            if (!loop_.contains(s)) {
                return std::nullopt;
            }
        }
    }
    const lil::instruction* test = latch_->terminator();
    if (test->op() != lil::opcode::br) {
        return std::nullopt;
    }
    lil::module& m = *latch_->parent()->parent();
    std::unordered_map<const lil::value*, lil::value*> current;
    for (const induction& iv : inductions_) {
        if (as_constant(iv.init) != nullptr) {
            current[iv.param] = iv.init;
        }
    }
    for (u64 trip = 1; trip <= limit; ++trip) {
        std::unordered_map<const lil::value*, lil::value*> memo;
        // Evaluates a value of this trip from the variables, with constant folding.
        std::function<lil::value*(lil::value*)> value_of = [&](lil::value* v) -> lil::value* {
            if (v->kind() == lil::value_kind::constant_int) {
                return v;
            }
            if (auto it = current.find(v); it != current.end()) {
                return it->second;
            }
            if (auto it = memo.find(v); it != memo.end()) {
                return it->second;
            }
            lil::instruction* i = as_instruction(v);
            if (i == nullptr || !loop_.contains(i->parent()) || i->op() == lil::opcode::load ||
                i->op() == lil::opcode::call) {
                return nullptr;
            }
            std::vector<lil::value*> ops;
            for (const lil::use& u : i->operands()) {
                lil::value* o = value_of(u.get());
                if (o == nullptr) {
                    return nullptr;
                }
                ops.push_back(o);
            }
            lil::value* r = fold(*i, ops, m);
            if (r != nullptr && r->kind() != lil::value_kind::constant_int) {
                r = nullptr; // poison
            }
            memo[v] = r;
            return r;
        };
        lil::value* c = value_of(test->operand(0));
        if (c == nullptr) {
            return std::nullopt;
        }
        usize taken = static_cast<const lil::constant_int*>(c)->get().is_zero() ? 1 : 0;
        if (test->target(taken) != loop_.header()) {
            return trip;
        }
        for (const induction& iv : inductions_) {
            auto it = current.find(iv.param);
            if (it != current.end()) {
                it->second = m.get_int(iv.param->ty(), as_constant(it->second)->get().add(iv.step));
            }
        }
    }
    return std::nullopt;
}

} // namespace alpine::opt
