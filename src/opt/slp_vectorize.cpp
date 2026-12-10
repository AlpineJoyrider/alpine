// Superword-level parallelism: straight-line code that does the same thing to neighboring
// memory becomes vector code.
//
// Seeds are runs of stores in one block to consecutive addresses (the same base plus offsets
// one element apart) of VF = 128 / W elements of W bits. From the stored values, the pass grows
// a tree of bundles, one value per lane, bottom-up through the operands:
//
// - instructions of the same block with the same operation, type and flags, each used only by
//   its lane of the bundle above, become one vector instruction (commutative operands are
//   swapped to line up with the previous lane's, loads of the next element first);
// - loads from consecutive addresses become one vector load;
// - constants become a vector constant, one value in every lane a splat, and anything else is
//   gathered with insertelement.
//
// The tree is vectorized when it costs fewer instructions than the scalar code (a gather
// costs one per lane). Each vector instruction goes where the last scalar of its bundle was,
// and the vector store where the last store of the seed was. So loads move down to the last
// load of their bundle, and the seed's stores to the last of them: no store in between may
// overlap the loads, no access in between may overlap the stores, every load of the tree
// must stay ahead of the stores it now precedes, and no call may sit among them. The
// operations are the ones SSE2 does in a few instructions, as for loop-vectorize.
//
// With AVX2 (the module's CPU is x86-64-v3 or later), seeds of 256 / W stores are tried first,
// then seeds of 128 / W.

#include "alpine/lil/builder.hpp"
#include "alpine/opt/alias.hpp"
#include "alpine/opt/passes.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace alpine::opt {

namespace {

/// Bundles below this depth are gathered.
constexpr usize max_depth = 12;

lil::instruction* as_instruction(lil::value* v) {
    return v->kind() == lil::value_kind::instruction ? static_cast<lil::instruction*>(v) : nullptr;
}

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

/// An address as a base, the non-constant offsets added to it, and a constant offset. Two
/// addresses with the same base and terms are a known distance apart.
struct address {
    lil::value* base = nullptr;
    std::vector<lil::value*> terms;
    i64 offset = 0;

    [[nodiscard]] bool same_object(const address& o) const {
        return base == o.base && terms == o.terms;
    }
};

address address_of(lil::value* pointer) {
    address a;
    lil::value* p = pointer;
    for (lil::instruction* i = as_instruction(p); i != nullptr && i->op() == lil::opcode::ptradd;
         i = as_instruction(p)) {
        lil::value* o = i->operand(1);
        // o = x + c, x or c possibly absent.
        for (int depth = 0; depth < 4; ++depth) {
            lil::instruction* add = as_instruction(o);
            if (add == nullptr || add->op() != lil::opcode::add ||
                add->operand(1)->kind() != lil::value_kind::constant_int) {
                break;
            }
            const apint& c = static_cast<lil::constant_int*>(add->operand(1))->get();
            if (!c.fits_i64()) {
                break;
            }
            a.offset += c.low_i64();
            o = add->operand(0);
        }
        if (o->kind() == lil::value_kind::constant_int &&
            static_cast<lil::constant_int*>(o)->get().fits_i64()) {
            a.offset += static_cast<lil::constant_int*>(o)->get().low_i64();
        } else {
            a.terms.push_back(o);
        }
        p = i->operand(0);
    }
    a.base = p;
    std::ranges::sort(a.terms);
    return a;
}

class slp_tree {
public:
    enum class kind : u8 { operation, load, constant, splat, gather };

    struct node {
        kind k = kind::gather;
        std::vector<lil::value*> scalars;
        std::vector<node*> operands;
    };

    slp_tree(lil::basic_block& b, std::vector<lil::instruction*> stores, alias_analysis& aa,
             const std::unordered_map<const lil::instruction*, usize>& position)
        : block_(b), stores_(std::move(stores)), aa_(aa), position_(position) {}

    /// Builds the tree and decides whether vectorizing it pays and is safe.
    bool analyze();
    void transform();

private:
    lil::basic_block& block_;
    std::vector<lil::instruction*> stores_;
    alias_analysis& aa_;
    const std::unordered_map<const lil::instruction*, usize>& position_;
    std::vector<std::unique_ptr<node>> nodes_;
    node* root_ = nullptr;
    u32 vf_ = 0;
    u32 width_ = 0;
    std::unordered_set<const lil::value*> in_tree_;
    std::vector<lil::instruction*> loads_;
    /// For each load of the tree, the position of the last load of its bundle.
    std::unordered_map<const lil::instruction*, usize> load_end_;

    node* build(std::vector<lil::value*> scalars, const std::vector<lil::instruction*>& users,
                usize depth);
    node* make(kind k, std::vector<lil::value*> scalars) {
        nodes_.push_back(std::make_unique<node>());
        node* n = nodes_.back().get();
        n->k = k;
        n->scalars = std::move(scalars);
        return n;
    }
    bool supported(const lil::instruction& i) const;
    bool consecutive(const std::vector<lil::value*>& loads) const;
    bool memory_safe() const;
    lil::value* emit(node* n, lil::builder& b);
};

bool slp_tree::supported(const lil::instruction& i) const {
    auto constant_amount = [&](const lil::value* v) {
        if (v->kind() != lil::value_kind::constant_int) {
            return false;
        }
        const apint& c = static_cast<const lil::constant_int*>(v)->get();
        return c.ult(apint(c.width(), width_));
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
        return i.ty()->is_float() && lane_width(i.ty()) == width_;
    default:
        return false;
    }
}

bool slp_tree::consecutive(const std::vector<lil::value*>& loads) const {
    auto* first = static_cast<lil::instruction*>(loads[0]);
    address a0 = address_of(first->operand(0));
    for (usize k = 0; k < loads.size(); ++k) {
        auto* l = static_cast<lil::instruction*>(loads[k]);
        address a = address_of(l->operand(0));
        if (!a.same_object(a0) || a.offset != a0.offset + static_cast<i64>(k * width_ / 8)) {
            return false;
        }
    }
    return true;
}

slp_tree::node* slp_tree::build(std::vector<lil::value*> scalars,
                                const std::vector<lil::instruction*>& users, usize depth) {
    lil::value* first = scalars[0];
    if (std::ranges::all_of(scalars, [](const lil::value* v) {
            return v->kind() == lil::value_kind::constant_int ||
                   v->kind() == lil::value_kind::constant_float;
        })) {
        return make(kind::constant, std::move(scalars));
    }
    if (std::ranges::all_of(scalars, [&](const lil::value* v) { return v == first; })) {
        return make(kind::splat, std::move(scalars));
    }
    auto gather = [&] { return make(kind::gather, std::move(scalars)); };
    lil::instruction* i0 = as_instruction(first);
    if (depth >= max_depth || i0 == nullptr) {
        return gather();
    }
    std::unordered_set<const lil::value*> distinct(scalars.begin(), scalars.end());
    if (distinct.size() != scalars.size()) {
        return gather();
    }
    for (usize k = 0; k < scalars.size(); ++k) {
        lil::instruction* i = as_instruction(scalars[k]);
        if (i == nullptr || i->parent() != &block_ || i->op() != i0->op() || i->ty() != i0->ty() ||
            i->flags() != i0->flags() || in_tree_.contains(i)) {
            return gather();
        }
        // Each value is used only by its own lane above.
        for (lil::use* u = i->first_use(); u != nullptr; u = u->next_use()) {
            if (u->user() != users[k]) {
                return gather();
            }
        }
    }
    if (i0->op() == lil::opcode::load) {
        for (lil::value* v : scalars) {
            if (static_cast<lil::instruction*>(v)->has_flag(lil::flag::volatile_)) {
                return gather();
            }
        }
        if (!consecutive(scalars)) {
            return gather();
        }
        usize end = 0;
        for (lil::value* v : scalars) {
            end = std::max(end, position_.at(static_cast<lil::instruction*>(v)));
        }
        for (lil::value* v : scalars) {
            in_tree_.insert(v);
            loads_.push_back(static_cast<lil::instruction*>(v));
            load_end_[static_cast<lil::instruction*>(v)] = end;
        }
        return make(kind::load, std::move(scalars));
    }
    if (!supported(*i0)) {
        return gather();
    }
    // Shifts take the same constant amount in every lane.
    if (i0->op() == lil::opcode::shl || i0->op() == lil::opcode::lshr ||
        i0->op() == lil::opcode::ashr) {
        for (lil::value* v : scalars) {
            if (static_cast<lil::instruction*>(v)->operand(1) != i0->operand(1)) {
                return gather();
            }
        }
    }
    std::vector<lil::instruction*> lanes;
    for (lil::value* v : scalars) {
        lanes.push_back(static_cast<lil::instruction*>(v));
    }
    // Line up commutative operands with the previous lane's: a load of the next element
    // matches best, then an instruction of the same opcode or the same value.
    std::vector<std::array<lil::value*, 2>> ops;
    auto score = [&](lil::value* prev, lil::value* cur) -> int {
        if (prev == cur) {
            return 2;
        }
        lil::instruction* p = as_instruction(prev);
        lil::instruction* c = as_instruction(cur);
        if (p == nullptr || c == nullptr) {
            return prev->kind() == cur->kind() ? 1 : 0;
        }
        if (p->op() != c->op()) {
            return 0;
        }
        if (p->op() == lil::opcode::load) {
            address a = address_of(p->operand(0));
            address b = address_of(c->operand(0));
            return a.same_object(b) && b.offset == a.offset + static_cast<i64>(width_ / 8) ? 3 : 1;
        }
        return 1;
    };
    for (lil::instruction* i : lanes) {
        std::array<lil::value*, 2> o{i->operand(0), i->operand(1)};
        if (is_commutative(i->op()) && !ops.empty()) {
            const auto& prev = ops.back();
            int straight = score(prev[0], o[0]) + score(prev[1], o[1]);
            int crossed = score(prev[0], o[1]) + score(prev[1], o[0]);
            if (crossed > straight) {
                std::swap(o[0], o[1]);
            }
        }
        ops.push_back(o);
    }
    for (lil::value* v : scalars) {
        in_tree_.insert(v);
    }
    node* n = make(kind::operation, std::move(scalars));
    for (usize k = 0; k < 2; ++k) {
        std::vector<lil::value*> bundle;
        for (const auto& o : ops) {
            bundle.push_back(o[k]);
        }
        n->operands.push_back(build(std::move(bundle), lanes, depth + 1));
    }
    return n;
}

bool slp_tree::memory_safe() const {
    usize first = position_.at(stores_[0]);
    usize last = first;
    for (lil::instruction* s : stores_) {
        first = std::min(first, position_.at(s));
        last = std::max(last, position_.at(s));
    }
    for (lil::instruction* l : loads_) {
        first = std::min(first, position_.at(l));
    }
    auto overlaps = [&](const lil::instruction& x, const lil::instruction& y) {
        return aa_.alias(alias_analysis::location_of(x), alias_analysis::location_of(y)) !=
               alias_result::no;
    };
    std::unordered_set<const lil::instruction*> stores(stores_.begin(), stores_.end());
    // Every tree load now happens before the seed's stores.
    for (lil::instruction* s : stores_) {
        for (lil::instruction* l : loads_) {
            if (position_.at(l) > position_.at(s) && overlaps(*s, *l)) {
                return false;
            }
        }
    }
    for (const lil::instruction& i : block_.instructions()) {
        usize p = position_.at(&i);
        if (p < first || p > last || in_tree_.contains(&i) || stores.contains(&i)) {
            continue;
        }
        if (i.op() == lil::opcode::call) {
            return false;
        }
        // A load moves down to the last load of its bundle, past stores in between.
        if (i.op() == lil::opcode::store) {
            for (lil::instruction* l : loads_) {
                if (position_.at(l) < p && p < load_end_.at(l) && overlaps(i, *l)) {
                    return false;
                }
            }
        }
        // The seed's stores move down to the last of them, past accesses in between.
        if (i.op() == lil::opcode::store || i.op() == lil::opcode::load) {
            for (lil::instruction* s : stores_) {
                if (position_.at(s) < p && overlaps(i, *s)) {
                    return false;
                }
            }
        }
    }
    return true;
}

bool slp_tree::analyze() {
    const lil::type* t = stores_[0]->operand(0)->ty();
    width_ = lane_width(t);
    vf_ = static_cast<u32>(stores_.size());
    std::vector<lil::value*> values;
    for (lil::instruction* s : stores_) {
        values.push_back(s->operand(0));
    }
    root_ = build(std::move(values), stores_, 0);
    // Scalar instructions replaced against vector instructions made.
    usize scalar = vf_;
    usize vector = 1;
    for (const auto& n : nodes_) {
        switch (n->k) {
        case kind::operation:
        case kind::load:
            scalar += vf_;
            vector += 1;
            break;
        case kind::splat:
            vector += 2;
            break;
        case kind::gather:
            // A lane is inserted into a 256-bit vector through memory.
            vector += vf_ * width_ == 256 ? 3 * vf_ : vf_;
            break;
        case kind::constant:
            break;
        }
    }
    return vector < scalar && memory_safe();
}

/// Emits n's vector in front of its last scalar (for instructions and loads), or at the
/// builder's position (its user's), and returns it.
lil::value* slp_tree::emit(node* n, lil::builder& b) {
    lil::module& m = b.mod();
    lil::type_table& types = m.types();
    const lil::type* t = types.vector(n->scalars[0]->ty(), vf_);
    lil::value* r = nullptr;
    switch (n->k) {
    case kind::constant:
        r = m.get_vector(t, n->scalars);
        break;
    case kind::splat:
    case kind::gather: {
        r = m.get_poison(t);
        for (u32 k = 0; k < vf_; ++k) {
            r = b.insert_element(r, n->scalars[k], m.get_int(types.i64(), k));
            if (n->k == kind::splat) {
                lil::value* zeros =
                    m.get_splat(types.vector(types.i32(), vf_), m.get_int(types.i32(), 0));
                r = b.shuffle_vector(r, m.get_poison(t), zeros);
                break;
            }
        }
        break;
    }
    case kind::load:
    case kind::operation: {
        lil::instruction* at = nullptr;
        for (lil::value* v : n->scalars) {
            auto* i = static_cast<lil::instruction*>(v);
            if (at == nullptr || position_.at(i) > position_.at(at)) {
                at = i;
            }
        }
        lil::builder here(m);
        here.set_insert_point(at);
        here.set_location(at->location());
        auto* i0 = static_cast<lil::instruction*>(n->scalars[0]);
        if (n->k == kind::load) {
            r = here.load(t, i0->operand(0), i0->align() != 0 ? i0->align() : width_ / 8);
        } else {
            lil::value* x = emit(n->operands[0], here);
            lil::value* y = emit(n->operands[1], here);
            r = here.binary(i0->op(), x, y, i0->flags());
        }
        break;
    }
    }
    return r;
}

void slp_tree::transform() {
    lil::instruction* last = stores_[0];
    for (lil::instruction* s : stores_) {
        if (position_.at(s) > position_.at(last)) {
            last = s;
        }
    }
    lil::builder b(*block_.parent()->parent());
    b.set_insert_point(last);
    b.set_location(stores_[0]->location());
    lil::value* v = emit(root_, b);
    lil::instruction* s0 = stores_[0];
    b.store(v, s0->operand(1), s0->align() != 0 ? s0->align() : width_ / 8);
    for (lil::instruction* s : stores_) {
        s->erase_from_parent();
    }
    // The scalar code is dead now, from the top of the tree down.
    for (const auto& n : nodes_) {
        if (n->k != kind::operation && n->k != kind::load) {
            continue;
        }
        for (lil::value* v2 : n->scalars) {
            auto* i = static_cast<lil::instruction*>(v2);
            if (!i->has_uses()) {
                i->erase_from_parent();
            }
        }
    }
}

class slp_vectorize final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "slp-vectorize"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        bool changed = false;
        alias_analysis aa(f);
        for (lil::basic_block& b : f.blocks()) {
            while (vectorize_one(b, aa)) {
                changed = true;
            }
        }
        return changed ? preserved_analyses::none() : preserved_analyses::all();
    }

private:
    /// Vectorizes the first seed in b that pays. Returns whether it found one.
    static bool vectorize_one(lil::basic_block& b, alias_analysis& aa) {
        std::unordered_map<const lil::instruction*, usize> position;
        // Stores by object and type, with their addresses, in the order of each group's first
        // store (not of the keys, which hold pointers, so the output does not depend on where
        // the compiler's memory happens to be).
        using key = std::tuple<lil::value*, std::vector<lil::value*>, const lil::type*>;
        std::map<key, usize> index;
        std::vector<std::pair<key, std::vector<std::pair<i64, lil::instruction*>>>> groups;
        usize n = 0;
        for (lil::instruction& i : b.instructions()) {
            position[&i] = n++;
            if (i.op() != lil::opcode::store || i.has_flag(lil::flag::volatile_) ||
                lane_width(i.operand(0)->ty()) == 0) {
                continue;
            }
            address a = address_of(i.operand(1));
            key k{a.base, a.terms, i.operand(0)->ty()};
            auto [it, added] = index.try_emplace(k, groups.size());
            if (added) {
                groups.emplace_back(k, std::vector<std::pair<i64, lil::instruction*>>{});
            }
            groups[it->second].second.emplace_back(a.offset, &i);
        }
        // 32-byte vectors first where the CPU has them, then 16-byte ones.
        u32 widest = b.parent()->parent()->cpu().vector_bits() / 8;
        for (u32 bytes = widest; bytes >= 16; bytes /= 2) {
            if (vectorize_seeds(groups, bytes, b, aa, position)) {
                return true;
            }
        }
        return false;
    }

    using store_groups =
        std::vector<std::pair<std::tuple<lil::value*, std::vector<lil::value*>, const lil::type*>,
                              std::vector<std::pair<i64, lil::instruction*>>>>;

    /// Vectorizes the first seed of vectors of the given bytes that pays.
    static bool
    vectorize_seeds(const store_groups& groups, u32 bytes, lil::basic_block& b, alias_analysis& aa,
                    const std::unordered_map<const lil::instruction*, usize>& position) {
        for (const auto& [group, stores] : groups) {
            u64 size = lane_width(std::get<2>(group)) / 8;
            u32 vf = static_cast<u32>(bytes / size);
            if (stores.size() < vf) {
                continue;
            }
            // Each store starts a seed with the stores to the next elements nearest to it (an
            // object may be stored to more than once in a block).
            for (const auto& [offset, first] : stores) {
                std::vector<lil::instruction*> seed{first};
                for (usize k = 1; k < vf; ++k) {
                    lil::instruction* best = nullptr;
                    usize distance = 0;
                    for (const auto& [o, s] : stores) {
                        if (o != offset + static_cast<i64>(k * size)) {
                            continue;
                        }
                        usize p = position.at(s);
                        usize q = position.at(first);
                        usize d = p > q ? p - q : q - p;
                        if (best == nullptr || d < distance) {
                            best = s;
                            distance = d;
                        }
                    }
                    if (best == nullptr) {
                        break;
                    }
                    seed.push_back(best);
                }
                if (seed.size() != vf) {
                    continue;
                }
                slp_tree tree(b, seed, aa, position);
                if (tree.analyze()) {
                    tree.transform();
                    return true;
                }
            }
        }
        return false;
    }
};

} // namespace

std::unique_ptr<function_pass> create_slp_vectorize() {
    return std::make_unique<slp_vectorize>();
}

} // namespace alpine::opt
