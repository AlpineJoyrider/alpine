// Scalarization of vectors a backend has no registers for.
//
// Instruction selection keeps a vector in one register when the backend can (on x86-64, an
// xmm register, or ymm with AVX2: vectors of 128 bits, or 256, with lanes of 8 to 64 bits, and
// masks of 2 to 16 lanes). Every other vector, such as <3 x i8>, <4 x f64> without AVX2 or
// <7 x i64> on x86-64, or any vector on a backend without vector registers, is rewritten here
// into its lanes: each such value becomes one scalar value per lane, and each instruction on it
// one scalar instruction per lane. Memory is read and written a lane at a time, in the layout
// LIL gives vectors (lanes one after another; i1 lanes packed one bit each). Block parameters
// become one parameter per lane.
//
// The calling convention has no rule for such vectors (nor, on x86-64, for 256-bit ones), so
// functions internal to the module pass and return them as arrays of their lanes ([N x T],
// with i8 for i1 lanes), which the C ABI passes like a struct. A function that other
// modules can see, or whose address is taken, cannot change its signature: passing such a
// vector to or from it is reported as an error.

#include "alpine/codegen/codegen.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/dominators.hpp"

#include <algorithm>
#include <expected>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace alpine::codegen {

namespace {

using lane_list = std::vector<lil::value*>;

class scalarizer {
public:
    scalarizer(lil::module& m, const vector_rules& rules)
        : m_(m), types_(m.types()), b_(m), layout_(m.layout()), rules_(rules) {}

    std::expected<usize, std::string> run() {
        for (lil::function* f : m_.functions()) {
            if (!f->is_declaration() && passes_vectors(f->signature())) {
                if (auto r = convert_signature(*f); !r) {
                    return std::unexpected(r.error());
                }
            }
        }
        for (lil::function* f : m_.functions()) {
            if (f->is_declaration()) {
                continue;
            }
            if (auto r = run(*f); !r) {
                return std::unexpected(r.error());
            }
        }
        return rewritten_;
    }

private:
    /// A vector instruction selection cannot keep in a register.
    bool illegal(const lil::type* t) const { return t->is_vector() && !rules_.in_register(t); }
    /// A vector the calling convention cannot pass (on x86-64: an illegal one, or a 256-bit
    /// one).
    bool unpassable(const lil::type* t) const { return t->is_vector() && !rules_.passable(t); }
    bool passes_vectors(const lil::type* signature) const {
        return unpassable(signature->return_type()) ||
               std::ranges::any_of(signature->params(),
                                   [this](const lil::type* p) { return unpassable(p); });
    }
    /// The type C passes an unpassable vector as, if there is one.
    const lil::type* c_type(const lil::type* t) const {
        return rules_.c_type ? rules_.c_type(t) : nullptr;
    }
    /// Whether every unpassable vector in signature has a C type.
    bool c_passes(const lil::type* signature) const {
        auto ok = [this](const lil::type* t) { return !unpassable(t) || c_type(t) != nullptr; };
        return ok(signature->return_type()) && std::ranges::all_of(signature->params(), ok);
    }
    /// The type an unpassable vector travels as: its C type, or an array of its lanes.
    const lil::type* carrier(const lil::type* t) const {
        if (const lil::type* c = c_type(t)) {
            return c;
        }
        const lil::type* e = t->element()->is_bool() ? types_.i8() : t->element();
        return types_.array(e, t->count());
    }
    /// The type and size of a lane of t in memory (i1 lanes take a byte each).
    const lil::type* lane_type(const lil::type* t) const {
        return t->element()->is_bool() ? types_.i8() : t->element();
    }
    const lil::type* carried_signature(const lil::type* s) const {
        std::vector<const lil::type*> params;
        for (const lil::type* p : s->params()) {
            params.push_back(unpassable(p) ? carrier(p) : p);
        }
        const lil::type* result = s->return_type();
        return types_.function(unpassable(result) ? carrier(result) : result, params,
                               s->is_variadic());
    }

    std::string error_for(const lil::function& f, const lil::type* t) const {
        return "in function '@" + std::string(f.name()) + "': the " + std::string(rules_.backend) +
               " backend cannot pass " + t->to_string() +
               " to or from a function other modules can call, or whose " +
               "address is taken; pass it through memory";
    }

    /// Whether every use of f calls it.
    static bool only_called(const lil::function& f) {
        for (lil::use* u = f.first_use(); u != nullptr; u = u->next_use()) {
            lil::instruction* user = u->user();
            if (user->op() != lil::opcode::call || &user->operands()[0] != u) {
                return false;
            }
        }
        return true;
    }

    bool address_in_globals(const lil::function& f) const {
        for (const lil::global_variable* g : m_.globals()) {
            const lil::initializer& init = g->init();
            if (init.constant == &f) {
                return true;
            }
            for (const lil::pointer_fixup& p : init.pointers) {
                if (p.target == &f) {
                    return true;
                }
            }
        }
        return false;
    }

    std::expected<void, std::string> convert_signature(lil::function& f) {
        const lil::type* old = f.signature();
        bool c_compatible = c_passes(old);
        if (!c_compatible &&
            (f.linkage() != lil::linkage::internal || !only_called(f) || address_in_globals(f))) {
            const lil::type* bad = unpassable(old->return_type()) ? old->return_type() : nullptr;
            for (const lil::type* p : old->params()) {
                bad = bad != nullptr ? bad : (unpassable(p) ? p : nullptr);
            }
            return std::unexpected(error_for(f, bad));
        }
        function_ = &f;
        std::vector<lil::argument*> args = f.replace_signature(carried_signature(old));
        converted_.insert(&f);
        b_.set_insert_point(f.entry()->instructions().front());
        for (usize n = 0; n < args.size(); ++n) {
            lil::argument* a = args[n];
            if (!unpassable(a->ty())) {
                a->replace_all_uses_with(f.arg(n));
            } else if (illegal(a->ty())) {
                lanes_[a] = from_carrier(f.arg(n), a->ty());
            } else {
                a->replace_all_uses_with(from_carrier(f.arg(n), a->ty())[0]);
            }
        }
        return {};
    }

    std::expected<void, std::string> run(lil::function& f) {
        function_ = &f;
        dead_.clear();
        lil::dominator_tree dt(f);
        std::vector<lil::basic_block*> order = dt.reverse_post_order();
        for (lil::basic_block& block : f.blocks()) {
            if (!dt.reachable(&block)) {
                order.push_back(&block);
            }
        }

        // Each illegal block parameter becomes one parameter per lane, added at the end.
        std::vector<std::pair<lil::basic_block*, usize>> old_params;
        for (lil::basic_block* block : order) {
            usize count = block->params().size();
            for (usize n = 0; n < count; ++n) {
                lil::block_param* p = block->param(n);
                if (!illegal(p->ty())) {
                    continue;
                }
                lane_list lanes;
                for (usize k = 0; k < p->ty()->count(); ++k) {
                    lanes.push_back(block->add_param(p->ty()->element()));
                }
                lanes_[p] = std::move(lanes);
                old_params.emplace_back(block, n);
            }
        }

        for (lil::basic_block* block : order) {
            std::vector<lil::instruction*> work;
            for (lil::instruction& i : block->instructions()) {
                work.push_back(&i);
            }
            for (lil::instruction* i : work) {
                if (auto r = visit(*i); !r) {
                    return r;
                }
            }
        }

        for (lil::instruction* i : dead_) {
            if (i->has_uses()) {
                i->replace_all_uses_with(m_.get_poison(i->ty()));
            }
        }
        for (lil::instruction* i : dead_) {
            i->erase_from_parent();
        }
        for (auto it = old_params.rbegin(); it != old_params.rend(); ++it) {
            lil::block_param* p = it->first->param(it->second);
            if (p->has_uses()) {
                p->replace_all_uses_with(m_.get_poison(p->ty()));
            }
            it->first->erase_param(it->second);
        }

        for (lil::basic_block& block : f.blocks()) {
            for (lil::instruction& i : block.instructions()) {
                bool left = illegal(i.ty());
                for (usize n = 0; n < i.operand_count(); ++n) {
                    bool mask = i.op() == lil::opcode::shufflevector && n == 2;
                    left = left || (!mask && illegal(i.operand(n)->ty()));
                }
                if (left) {
                    return std::unexpected("in function '@" + std::string(f.name()) + "': the " +
                                           std::string(rules_.backend) + " backend cannot split '" +
                                           std::string(lil::opcode_name(i.op())) +
                                           "' on vectors of this shape into lanes");
                }
            }
        }
        return {};
    }

    std::expected<void, std::string> visit(lil::instruction& i) {
        b_.set_insert_point(&i);
        b_.set_location(i.location());
        switch (i.op()) {
        case lil::opcode::call:
            return visit_call(i);
        case lil::opcode::ret:
            visit_ret(i);
            return {};
        case lil::opcode::jmp:
        case lil::opcode::br:
        case lil::opcode::switch_:
            visit_edges(i);
            return {};
        default:
            break;
        }
        bool any = illegal(i.ty());
        for (usize n = 0; n < i.operand_count(); ++n) {
            bool mask = i.op() == lil::opcode::shufflevector && n == 2;
            any = any || (!mask && illegal(i.operand(n)->ty()));
        }
        // Masks keep 128/N bits a lane, so a shuffle between masks of different lane counts
        // has no instruction either.
        any = any || (i.op() == lil::opcode::shufflevector && i.ty()->element()->is_bool() &&
                      i.ty()->count() != i.operand(0)->ty()->count());
        if (!any) {
            return {};
        }
        const lil::type* result = i.ty();
        switch (lil::category(i.op())) {
        case lil::opcode_category::int_binary:
        case lil::opcode_category::float_binary:
        case lil::opcode_category::float_unary:
        case lil::opcode_category::int_compare:
        case lil::opcode_category::float_compare:
        case lil::opcode_category::select:
        case lil::opcode_category::freeze:
            finish(i, element_wise(i));
            return {};
        case lil::opcode_category::cast:
            if (result->is_vector() && i.operand(0)->ty()->is_vector() &&
                result->count() == i.operand(0)->ty()->count() && i.op() != lil::opcode::bitcast) {
                finish(i, element_wise(i));
            } else {
                reinterpret(i);
            }
            return {};
        default:
            break;
        }
        switch (i.op()) {
        case lil::opcode::extractelement:
            extract(i);
            return {};
        case lil::opcode::insertelement:
            insert(i);
            return {};
        case lil::opcode::shufflevector:
            shuffle(i);
            return {};
        case lil::opcode::load: {
            u64 align = i.align() != 0 ? i.align() : layout_.alignment(result);
            finish(i, load_lanes(result, i.operand(0), align, i.flags()));
            return {};
        }
        case lil::opcode::store: {
            const lil::type* t = i.operand(0)->ty();
            u64 align = i.align() != 0 ? i.align() : layout_.alignment(t);
            store_lanes(lanes_of(i.operand(0)), t, i.operand(1), align, i.flags());
            dead_.push_back(&i);
            ++rewritten_;
            return {};
        }
        default:
            return {}; // reported by the check at the end
        }
    }

    /// One scalar instruction per lane.
    lane_list element_wise(const lil::instruction& i) {
        usize count = i.ty()->count();
        std::vector<lane_list> operands;
        for (usize k = 0; k < i.operand_count(); ++k) {
            lil::value* v = i.operand(k);
            operands.push_back(v->ty()->is_vector() ? lanes_of(v) : lane_list(count, v));
        }
        lane_list result;
        for (usize n = 0; n < count; ++n) {
            auto lane = [&](usize k) { return operands[k][n]; };
            lil::value* r = nullptr;
            switch (lil::category(i.op())) {
            case lil::opcode_category::int_binary:
            case lil::opcode_category::float_binary:
                r = b_.binary(i.op(), lane(0), lane(1), i.flags());
                break;
            case lil::opcode_category::float_unary:
                r = b_.fneg(lane(0), i.flags());
                break;
            case lil::opcode_category::int_compare:
                r = b_.icmp(i.int_pred(), lane(0), lane(1));
                break;
            case lil::opcode_category::float_compare:
                r = b_.fcmp(i.float_pred(), lane(0), lane(1), i.flags());
                break;
            case lil::opcode_category::cast:
                r = b_.cast(i.op(), lane(0), i.ty()->element());
                break;
            case lil::opcode_category::select:
                r = b_.select(lane(0), lane(1), lane(2));
                break;
            case lil::opcode_category::freeze:
                r = b_.freeze(lane(0));
                break;
            default:
                ALPINE_UNREACHABLE("not an element-wise opcode");
            }
            result.push_back(r);
        }
        return result;
    }

    /// A bitcast that regroups the bits, through a stack slot.
    void reinterpret(lil::instruction& i) {
        lil::value* v = i.operand(0);
        const lil::type* from = v->ty();
        const lil::type* to = i.ty();
        u64 size = std::max(layout_.store_size(from), layout_.store_size(to));
        lil::value* slot = make_slot(types_.array(types_.i8(), size));
        if (illegal(from)) {
            store_lanes(lanes_of(v), from, slot, 16, 0);
        } else {
            b_.store(v, slot, 16);
        }
        if (illegal(to)) {
            finish(i, load_lanes(to, slot, 16, 0));
        } else {
            replace(i, b_.load(to, slot, 16));
        }
    }

    static std::optional<u64> constant_index(const lil::value* v) {
        if (v->kind() != lil::value_kind::constant_int) {
            return std::nullopt;
        }
        const apint& k = static_cast<const lil::constant_int*>(v)->get();
        return k.fits_u64() ? k.low_u64() : ~u64{0};
    }

    void extract(lil::instruction& i) {
        lane_list lanes = lanes_of(i.operand(0));
        lil::value* index = i.operand(1);
        if (auto k = constant_index(index)) {
            replace(i, *k < lanes.size() ? lanes[*k] : m_.get_poison(i.ty()));
            return;
        }
        lil::value* r = m_.get_poison(i.ty());
        for (usize n = 0; n < lanes.size(); ++n) {
            lil::value* hit = b_.icmp(lil::int_predicate::eq, index, m_.get_int(index->ty(), n));
            r = b_.select(hit, lanes[n], r);
        }
        replace(i, r);
    }

    void insert(lil::instruction& i) {
        lane_list lanes = lanes_of(i.operand(0));
        lil::value* element = i.operand(1);
        lil::value* index = i.operand(2);
        if (auto k = constant_index(index)) {
            if (*k < lanes.size()) {
                lanes[*k] = element;
            } else {
                lanes.assign(lanes.size(), m_.get_poison(i.ty()->element()));
            }
            finish(i, std::move(lanes));
            return;
        }
        for (usize n = 0; n < lanes.size(); ++n) {
            lil::value* hit = b_.icmp(lil::int_predicate::eq, index, m_.get_int(index->ty(), n));
            lanes[n] = b_.select(hit, element, lanes[n]);
        }
        finish(i, std::move(lanes));
    }

    void shuffle(lil::instruction& i) {
        lane_list from = lanes_of(i.operand(0));
        lane_list second = lanes_of(i.operand(1));
        from.insert(from.end(), second.begin(), second.end());
        const lil::value* mask = i.operand(2);
        lil::value* poison = m_.get_poison(i.ty()->element());
        lane_list lanes;
        for (usize n = 0; n < i.ty()->count(); ++n) {
            std::optional<u64> k;
            if (mask->kind() == lil::value_kind::constant_vector) {
                k = constant_index(static_cast<const lil::constant_vector*>(mask)->element(n));
            }
            lanes.push_back(k && *k < from.size() ? from[*k] : poison);
        }
        finish(i, std::move(lanes));
    }

    std::expected<void, std::string> visit_call(lil::instruction& i) {
        lil::value* callee = i.callee();
        auto* f = callee->kind() == lil::value_kind::function ? static_cast<lil::function*>(callee)
                                                              : nullptr;
        bool carried = f != nullptr && converted_.contains(f);
        if (!carried && c_passes(i.aux_type())) {
            // A declaration or a pointer: the call passes C types, as every definition does.
            bool any = unpassable(i.ty());
            for (usize n = 0; n < i.call_arg_count(); ++n) {
                any = any || unpassable(i.call_arg(n)->ty());
            }
            carried = any;
        }
        if (!carried) {
            const lil::type* bad = illegal(i.ty()) ? i.ty() : nullptr;
            for (usize n = 0; n < i.call_arg_count(); ++n) {
                bad = bad != nullptr
                          ? bad
                          : (illegal(i.call_arg(n)->ty()) ? i.call_arg(n)->ty() : nullptr);
            }
            if (bad == nullptr) {
                return {};
            }
            std::string target = f != nullptr ? "'@" + std::string(f->name()) + "'" : "a pointer";
            return std::unexpected("in function '@" + std::string(function_->name()) + "': the " +
                                   std::string(rules_.backend) + " backend cannot pass " +
                                   bad->to_string() + " in a call to " + target +
                                   ", which other modules can call or whose address is taken; "
                                   "pass it through memory");
        }
        std::vector<lil::value*> args;
        for (usize n = 0; n < i.call_arg_count(); ++n) {
            lil::value* a = i.call_arg(n);
            args.push_back(unpassable(a->ty()) ? to_carrier(a) : a);
        }
        lil::instruction* call = b_.call(carried_signature(i.aux_type()), callee, args, i.flags());
        if (!unpassable(i.ty())) {
            replace(i, call);
        } else if (illegal(i.ty())) {
            finish(i, from_carrier(call, i.ty()));
        } else {
            replace(i, from_carrier(call, i.ty())[0]);
        }
        return {};
    }

    void visit_ret(lil::instruction& i) {
        if (i.operand_count() == 0 || !unpassable(i.operand(0)->ty()) ||
            !converted_.contains(function_)) {
            return;
        }
        b_.ret(to_carrier(i.operand(0)));
        dead_.push_back(&i);
        ++rewritten_;
    }

    /// Rebuilds a branch whose edges carry illegal vectors, passing their lanes instead, after
    /// the other arguments (as the lane parameters follow the others).
    void visit_edges(lil::instruction& i) {
        bool any = false;
        for (usize t = 0; t < i.target_count(); ++t) {
            for (const lil::use& u : i.target_args(t)) {
                any = any || illegal(u.get()->ty());
            }
        }
        if (!any) {
            return;
        }
        std::vector<std::vector<lil::value*>> args(i.target_count());
        for (usize t = 0; t < i.target_count(); ++t) {
            lane_list lanes;
            for (const lil::use& u : i.target_args(t)) {
                if (illegal(u.get()->ty())) {
                    lane_list l = lanes_of(u.get());
                    lanes.insert(lanes.end(), l.begin(), l.end());
                } else {
                    args[t].push_back(u.get());
                }
            }
            args[t].insert(args[t].end(), lanes.begin(), lanes.end());
        }
        auto to = [&](usize t) { return lil::jump_to{i.target(t), args[t]}; };
        switch (i.op()) {
        case lil::opcode::jmp:
            b_.jmp(to(0));
            break;
        case lil::opcode::br:
            b_.br(i.operand(0), to(0), to(1));
            break;
        default: {
            std::vector<lil::switch_case> cases;
            for (usize c = 0; c < i.case_count(); ++c) {
                cases.push_back({i.case_value(c)->get(), to(c + 1)});
            }
            b_.switch_(i.operand(0), to(0), cases);
            break;
        }
        }
        dead_.push_back(&i);
        ++rewritten_;
    }

    /// The lanes of v, at the builder's insertion point.
    lane_list lanes_of(lil::value* v) {
        if (auto it = lanes_.find(v); it != lanes_.end()) {
            return it->second;
        }
        const lil::type* t = v->ty();
        if (v->kind() == lil::value_kind::constant_vector) {
            return static_cast<lil::constant_vector*>(v)->elements();
        }
        if (v->kind() == lil::value_kind::constant_poison || illegal(t)) {
            // An illegal value not seen yet is only defined in unreachable code.
            return lane_list(t->count(), m_.get_poison(t->element()));
        }
        lane_list lanes;
        for (usize n = 0; n < t->count(); ++n) {
            lanes.push_back(b_.extract_element(v, m_.get_int(types_.i64(), n)));
        }
        return lanes;
    }

    /// Gives i's result as lanes: kept for its users if its type is illegal, otherwise put
    /// together into the legal vector.
    void finish(lil::instruction& i, lane_list lanes) {
        if (illegal(i.ty())) {
            lanes_[&i] = std::move(lanes);
            dead_.push_back(&i);
            ++rewritten_;
            return;
        }
        lil::value* r = m_.get_poison(i.ty());
        for (usize n = 0; n < lanes.size(); ++n) {
            r = b_.insert_element(r, lanes[n], m_.get_int(types_.i64(), n));
        }
        replace(i, r);
    }

    void replace(lil::instruction& i, lil::value* v) {
        i.replace_all_uses_with(v);
        dead_.push_back(&i);
        ++rewritten_;
    }

    lil::value* at(lil::value* pointer, u64 offset) {
        return offset == 0 ? pointer : b_.ptradd(pointer, m_.get_int(types_.i64(), offset));
    }

    /// Reads a vector of type t from memory, a lane at a time; i1 lanes are packed in bits.
    lane_list load_lanes(const lil::type* t, lil::value* pointer, u64 align, u16 flags) {
        const lil::type* e = t->element();
        lane_list lanes;
        if (e->is_bool()) {
            for (usize j = 0; j * 8 < t->count(); ++j) {
                lil::value* byte = b_.load(types_.i8(), at(pointer, j), 1, flags);
                for (usize bit = 0; bit < 8 && j * 8 + bit < t->count(); ++bit) {
                    lil::value* x =
                        bit == 0 ? byte
                                 : b_.binary(lil::opcode::lshr, byte, m_.get_int(types_.i8(), bit));
                    lanes.push_back(b_.cast(lil::opcode::trunc, x, e));
                }
            }
            return lanes;
        }
        u64 size = layout_.store_size(e);
        u64 lane_align = std::min(align, layout_.alignment(e));
        for (usize n = 0; n < t->count(); ++n) {
            lanes.push_back(b_.load(e, at(pointer, n * size), lane_align, flags));
        }
        return lanes;
    }

    void store_lanes(const lane_list& lanes, const lil::type* t, lil::value* pointer, u64 align,
                     u16 flags) {
        const lil::type* e = t->element();
        if (e->is_bool()) {
            for (usize j = 0; j * 8 < t->count(); ++j) {
                lil::value* byte = nullptr;
                for (usize bit = 0; bit < 8 && j * 8 + bit < t->count(); ++bit) {
                    lil::value* x = b_.cast(lil::opcode::zext, lanes[j * 8 + bit], types_.i8());
                    if (bit != 0) {
                        x = b_.binary(lil::opcode::shl, x, m_.get_int(types_.i8(), bit));
                    }
                    byte = byte == nullptr ? x : b_.binary(lil::opcode::or_, byte, x);
                }
                b_.store(byte, at(pointer, j), 1, flags);
            }
            return;
        }
        u64 size = layout_.store_size(e);
        u64 lane_align = std::min(align, layout_.alignment(e));
        for (usize n = 0; n < lanes.size(); ++n) {
            b_.store(lanes[n], at(pointer, n * size), lane_align, flags);
        }
    }

    /// A stack slot of type t, allocated at the start of the function.
    lil::value* make_slot(const lil::type* t) {
        lil::builder entry(m_);
        entry.set_insert_point(function_->entry()->instructions().front());
        return entry.alloca_(t, std::max<u64>(layout_.alignment(t), 16));
    }

    /// v (an unpassable vector) as the array it travels as.
    lil::value* to_carrier(lil::value* v) {
        const lil::type* t = v->ty();
        const lil::type* c = carrier(t);
        lil::value* slot = make_slot(c);
        u64 align = layout_.alignment(c);
        if (illegal(t)) {
            lane_list lanes = lanes_of(v);
            const lil::type* e = lane_type(t);
            u64 size = layout_.store_size(e);
            for (usize n = 0; n < lanes.size(); ++n) {
                lil::value* lane = lanes[n];
                if (t->element()->is_bool()) {
                    lane = b_.cast(lil::opcode::zext, lane, types_.i8());
                }
                b_.store(lane, at(slot, n * size), std::min(align, layout_.alignment(e)));
            }
        } else {
            b_.store(v, slot, 16);
        }
        return b_.load(c, slot, align);
    }

    /// The vector of type t that the array c carries: its lanes if t is illegal, otherwise
    /// the whole vector as the only element.
    lane_list from_carrier(lil::value* c, const lil::type* t) {
        lil::value* slot = make_slot(c->ty());
        b_.store(c, slot, layout_.alignment(c->ty()));
        if (!illegal(t)) {
            return {b_.load(t, slot, 16)};
        }
        const lil::type* e = lane_type(t);
        u64 size = layout_.store_size(e);
        lane_list lanes;
        for (usize n = 0; n < t->count(); ++n) {
            lil::value* lane = b_.load(e, at(slot, n * size), layout_.alignment(e));
            if (t->element()->is_bool()) {
                lane = b_.cast(lil::opcode::trunc, lane, t->element());
            }
            lanes.push_back(lane);
        }
        return lanes;
    }

    lil::module& m_;
    lil::type_table& types_;
    lil::builder b_;
    const lil::data_layout& layout_;
    const vector_rules& rules_;
    usize rewritten_ = 0;
    std::unordered_set<const lil::function*> converted_;
    std::unordered_map<const lil::value*, lane_list> lanes_;
    lil::function* function_ = nullptr;
    std::vector<lil::instruction*> dead_;
};

} // namespace

std::expected<usize, std::string> scalarize_vectors(lil::module& m, const vector_rules& rules) {
    return scalarizer(m, rules).run();
}

void scalarize_lanes(lil::module& m, lil::instruction& i) {
    lil::builder b(m);
    b.set_insert_point(&i);
    lil::type_table& types = m.types();
    const lil::type* result = i.ty();
    usize count = result->count();
    lil::value* r = m.get_poison(result);
    for (usize n = 0; n < count; ++n) {
        lil::value* index = m.get_int(types.i64(), n);
        std::vector<lil::value*> lanes;
        for (usize k = 0; k < i.operand_count(); ++k) {
            lil::value* v = i.operand(k);
            lanes.push_back(v->ty()->is_vector() ? b.extract_element(v, index) : v);
        }
        lil::value* lane = nullptr;
        switch (lil::category(i.op())) {
        case lil::opcode_category::int_binary:
        case lil::opcode_category::float_binary:
            lane = b.binary(i.op(), lanes[0], lanes[1], i.flags());
            break;
        case lil::opcode_category::float_unary:
            lane = b.fneg(lanes[0], i.flags());
            break;
        case lil::opcode_category::int_compare:
            lane = b.icmp(i.int_pred(), lanes[0], lanes[1]);
            break;
        case lil::opcode_category::float_compare:
            lane = b.fcmp(i.float_pred(), lanes[0], lanes[1], i.flags());
            break;
        case lil::opcode_category::cast:
            lane = b.cast(i.op(), lanes[0], result->element());
            break;
        case lil::opcode_category::select:
            lane = b.select(lanes[0], lanes[1], lanes[2]);
            break;
        default:
            ALPINE_UNREACHABLE("not a scalarizable opcode");
        }
        r = b.insert_element(r, lane, index);
    }
    i.replace_all_uses_with(r);
    i.erase_from_parent();
}

namespace {

/// A mask's bits in memory as an integer of its store size.
const lil::type* mask_carrier(lil::module& m, const lil::type* t) {
    return m.types().integer(static_cast<u32>(8 * m.layout().store_size(t)));
}

bool is_mask(const lil::type* t) {
    return t->is_vector() && t->element()->is_bool();
}

/// load <N x i1>: the packed bits, then one lane at a time.
void legalize_mask_load(lil::module& m, lil::instruction& i) {
    lil::builder b(m);
    b.set_insert_point(&i);
    b.set_location(i.location());
    const lil::type* t = i.ty();
    const lil::type* carrier = mask_carrier(m, t);
    lil::value* bits = b.load(carrier, i.operand(0), 1, i.flags());
    lil::value* r = m.get_poison(t);
    for (u64 n = 0; n < t->count(); ++n) {
        lil::value* shifted =
            n == 0 ? bits : b.binary(lil::opcode::lshr, bits, m.get_int(carrier, n));
        lil::value* lane = b.cast(lil::opcode::trunc, shifted, m.types().i1());
        r = b.insert_element(r, lane, m.get_int(m.types().i64(), n));
    }
    i.replace_all_uses_with(r);
    i.erase_from_parent();
}

/// store <N x i1>: the lanes packed into bits, then one integer store.
void legalize_mask_store(lil::module& m, lil::instruction& i) {
    lil::builder b(m);
    b.set_insert_point(&i);
    b.set_location(i.location());
    const lil::type* t = i.operand(0)->ty();
    const lil::type* carrier = mask_carrier(m, t);
    lil::value* bits = nullptr;
    for (u64 n = 0; n < t->count(); ++n) {
        lil::value* lane = b.extract_element(i.operand(0), m.get_int(m.types().i64(), n));
        lil::value* x = b.cast(lil::opcode::zext, lane, carrier);
        if (n != 0) {
            x = b.binary(lil::opcode::shl, x, m.get_int(carrier, n));
        }
        bits = bits == nullptr ? x : b.binary(lil::opcode::or_, bits, x);
    }
    b.store(bits, i.operand(1), 1, i.flags());
    i.erase_from_parent();
}

} // namespace

usize legalize_mask_memory(lil::module& m) {
    usize rewritten = 0;
    for (lil::function* f : m.functions()) {
        std::vector<lil::instruction*> loads;
        std::vector<lil::instruction*> stores;
        for (lil::basic_block& block : f->blocks()) {
            for (lil::instruction& i : block.instructions()) {
                if (i.op() == lil::opcode::load && is_mask(i.ty())) {
                    loads.push_back(&i);
                } else if (i.op() == lil::opcode::store && is_mask(i.operand(0)->ty())) {
                    stores.push_back(&i);
                }
            }
        }
        for (lil::instruction* i : loads) {
            legalize_mask_load(m, *i);
        }
        for (lil::instruction* i : stores) {
            legalize_mask_store(m, *i);
        }
        rewritten += loads.size() + stores.size();
    }
    return rewritten;
}

} // namespace alpine::codegen
