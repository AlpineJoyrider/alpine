#include "alpine/lil/data_layout.hpp"

#include <algorithm>
#include <bit>

namespace alpine::lil {

namespace {

u64 align_to(u64 value, u64 alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

u64 scalar_alignment(u64 bytes) {
    return std::min<u64>(std::bit_ceil(std::max<u64>(bytes, 1)), 16);
}

} // namespace

u64 data_layout::store_size(const type* t) const {
    switch (t->kind()) {
    case type_kind::integer:
    case type_kind::floating:
        return (t->scalar_bits() + 7) / 8;
    case type_kind::pointer:
        return pointer_bytes();
    case type_kind::vector:
        if (t->element()->is_integer() && t->element()->integer_width() == 1) {
            return (t->count() + 7) / 8;
        }
        return store_size(t->element()) * t->count();
    case type_kind::array:
    case type_kind::structure:
    case type_kind::union_type:
        return alloc_size(t);
    case type_kind::void_type:
    case type_kind::function:
        break;
    }
    ALPINE_UNREACHABLE("type has no size");
}

u64 data_layout::alloc_size(const type* t) const {
    switch (t->kind()) {
    case type_kind::integer:
    case type_kind::floating:
    case type_kind::pointer:
    case type_kind::vector:
        return align_to(store_size(t), alignment(t));
    case type_kind::array:
        return alloc_size(t->element()) * t->count();
    case type_kind::structure: {
        u64 offset = 0;
        for (const type* field : t->fields()) {
            if (!t->is_packed()) {
                offset = align_to(offset, alignment(field));
            }
            offset += alloc_size(field);
        }
        return align_to(offset, alignment(t));
    }
    case type_kind::union_type: {
        u64 size = 0;
        for (const type* member : t->fields()) {
            size = std::max(size, alloc_size(member));
        }
        return align_to(size, alignment(t));
    }
    case type_kind::void_type:
    case type_kind::function:
        break;
    }
    ALPINE_UNREACHABLE("type has no size");
}

u64 data_layout::alignment(const type* t) const {
    switch (t->kind()) {
    case type_kind::integer:
        if (t->integer_width() > 128) {
            return wide_integer_align_;
        }
        return scalar_alignment(store_size(t));
    case type_kind::floating:
        return scalar_alignment(store_size(t));
    case type_kind::pointer:
        return pointer_bytes();
    case type_kind::vector:
        return scalar_alignment(store_size(t));
    case type_kind::array:
        return alignment(t->element());
    case type_kind::structure: {
        if (t->is_packed()) {
            return 1;
        }
        u64 result = 1;
        for (const type* field : t->fields()) {
            result = std::max(result, alignment(field));
        }
        return result;
    }
    case type_kind::union_type: {
        u64 result = 1;
        for (const type* member : t->fields()) {
            result = std::max(result, alignment(member));
        }
        return result;
    }
    case type_kind::void_type:
    case type_kind::function:
        break;
    }
    ALPINE_UNREACHABLE("type has no alignment");
}

std::vector<u64> data_layout::field_offsets(const type* t) const {
    std::vector<u64> offsets;
    if (t->is_union()) {
        offsets.assign(t->fields().size(), 0);
        return offsets;
    }
    u64 offset = 0;
    for (const type* field : t->fields()) {
        if (!t->is_packed()) {
            offset = align_to(offset, alignment(field));
        }
        offsets.push_back(offset);
        offset += alloc_size(field);
    }
    return offsets;
}

} // namespace alpine::lil
