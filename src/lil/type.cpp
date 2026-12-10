#include "alpine/lil/type.hpp"

namespace alpine::lil {

u32 type::integer_width() const {
    ALPINE_ASSERT(is_integer());
    return width_;
}

float_format type::float_kind() const {
    ALPINE_ASSERT(is_float());
    return static_cast<float_format>(width_);
}

u32 type::scalar_bits() const {
    if (is_integer()) {
        return width_;
    }
    return bit_width(float_kind());
}

const type* type::element() const {
    ALPINE_ASSERT(is_vector() || is_array());
    return element_;
}

u64 type::count() const {
    ALPINE_ASSERT(is_vector() || is_array());
    return count_;
}

std::span<const type* const> type::fields() const {
    ALPINE_ASSERT(is_struct() || is_union());
    return members_;
}

const type* type::return_type() const {
    ALPINE_ASSERT(is_function());
    return element_;
}

std::span<const type* const> type::params() const {
    ALPINE_ASSERT(is_function());
    return members_;
}

std::string type::to_string() const {
    std::string out;
    print(out);
    return out;
}

void type::print(std::string& out) const {
    switch (kind_) {
    case type_kind::void_type:
        out += "void";
        return;
    case type_kind::integer:
        out += 'i';
        out += std::to_string(width_);
        return;
    case type_kind::floating: {
        static constexpr const char* names[] = {"f16", "bf16", "f32", "f64", "f128"};
        out += names[width_];
        return;
    }
    case type_kind::pointer:
        out += "ptr";
        return;
    case type_kind::vector:
    case type_kind::array:
        out += is_vector() ? '<' : '[';
        out += std::to_string(count_);
        out += " x ";
        element_->print(out);
        out += is_vector() ? '>' : ']';
        return;
    case type_kind::structure:
        out += packed_ ? "<{" : "{";
        for (usize i = 0; i < members_.size(); ++i) {
            if (i != 0) {
                out += ", ";
            }
            members_[i]->print(out);
        }
        out += packed_ ? "}>" : "}";
        return;
    case type_kind::union_type:
        out += "union {";
        for (usize i = 0; i < members_.size(); ++i) {
            if (i != 0) {
                out += ", ";
            }
            members_[i]->print(out);
        }
        out += "}";
        return;
    case type_kind::function:
        out += "fun(";
        for (usize i = 0; i < members_.size(); ++i) {
            if (i != 0) {
                out += ", ";
            }
            members_[i]->print(out);
        }
        if (variadic_) {
            out += members_.empty() ? "..." : ", ...";
        }
        out += ") -> ";
        element_->print(out);
        return;
    }
}

usize type_table::key_hash::operator()(const key& k) const {
    usize h = static_cast<usize>(k.kind) * 31 + (k.flag ? 7 : 0);
    h = h * 1000003 ^ static_cast<usize>(k.count);
    h = h * 1000003 ^ reinterpret_cast<usize>(k.element);
    for (const type* member : k.members) {
        h = h * 1000003 ^ reinterpret_cast<usize>(member);
    }
    return h;
}

type_table::type_table() {
    type* v = arena_.make<type>(type{});
    v->kind_ = type_kind::void_type;
    void_ = v;
    type* p = arena_.make<type>(type{});
    p->kind_ = type_kind::pointer;
    ptr_ = p;
    for (u32 i = 0; i < 5; ++i) {
        type* f = arena_.make<type>(type{});
        f->kind_ = type_kind::floating;
        f->width_ = i;
        floats_[i] = f;
    }
}

const type* type_table::integer(u32 width) {
    ALPINE_ASSERT(width >= 1 && width <= 65535);
    auto it = integers_.find(width);
    if (it != integers_.end()) {
        return it->second;
    }
    type* t = arena_.make<type>(type{});
    t->kind_ = type_kind::integer;
    t->width_ = width;
    integers_.emplace(width, t);
    return t;
}

const type* type_table::floating(float_format format) const {
    return floats_[static_cast<u32>(format)];
}

const type* type_table::intern(key k, u32 width) {
    auto it = composites_.find(k);
    if (it != composites_.end()) {
        return it->second;
    }
    type* t = arena_.make<type>(type{});
    t->kind_ = k.kind;
    t->width_ = width;
    t->count_ = k.count;
    t->element_ = k.element;
    if (k.kind == type_kind::function) {
        t->variadic_ = k.flag;
    } else {
        t->packed_ = k.flag;
    }
    t->members_ = arena_.copy_array<const type*>(k.members);
    composites_.emplace(std::move(k), t);
    return t;
}

const type* type_table::vector(const type* element, u64 count) {
    ALPINE_ASSERT(element->is_scalar() && count >= 1);
    return intern({type_kind::vector, false, count, element, {}}, 0);
}

const type* type_table::array(const type* element, u64 count) {
    ALPINE_ASSERT(element->is_sized());
    return intern({type_kind::array, false, count, element, {}}, 0);
}

const type* type_table::structure(std::span<const type* const> fields, bool packed) {
    return intern({type_kind::structure, packed, 0, nullptr, {fields.begin(), fields.end()}}, 0);
}

const type* type_table::union_(std::span<const type* const> members) {
    ALPINE_ASSERT(!members.empty());
    return intern({type_kind::union_type, false, 0, nullptr, {members.begin(), members.end()}}, 0);
}

const type* type_table::function(const type* return_type, std::span<const type* const> params,
                                 bool variadic) {
    return intern({type_kind::function, variadic, 0, return_type, {params.begin(), params.end()}},
                  0);
}

} // namespace alpine::lil
