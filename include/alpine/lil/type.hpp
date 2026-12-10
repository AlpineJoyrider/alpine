#pragma once

#include "alpine/support/arena.hpp"
#include "alpine/support/float_format.hpp"

#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace alpine::lil {

enum class type_kind : u8 {
    void_type,
    integer,    ///< iN, sign-less, 1 <= N <= 65535.
    floating,   ///< f16, bf16, f32, f64, f128.
    pointer,    ///< Opaque pointer.
    vector,     ///< <N x T> of integers, floats or pointers.
    array,      ///< [N x T].
    structure,  ///< {T, U, ...} or packed <{T, U, ...}>.
    union_type, ///< union {T, U, ...}: every member at offset 0.
    function,   ///< Function signature, used by declarations and calls.
};

/// An immutable, uniqued LIL type. Compare types by pointer.
class type {
public:
    [[nodiscard]] type_kind kind() const { return kind_; }
    [[nodiscard]] bool is_void() const { return kind_ == type_kind::void_type; }
    [[nodiscard]] bool is_integer() const { return kind_ == type_kind::integer; }
    [[nodiscard]] bool is_integer(u32 width) const { return is_integer() && width_ == width; }
    [[nodiscard]] bool is_bool() const { return is_integer(1); }
    [[nodiscard]] bool is_float() const { return kind_ == type_kind::floating; }
    [[nodiscard]] bool is_pointer() const { return kind_ == type_kind::pointer; }
    [[nodiscard]] bool is_vector() const { return kind_ == type_kind::vector; }
    [[nodiscard]] bool is_array() const { return kind_ == type_kind::array; }
    [[nodiscard]] bool is_struct() const { return kind_ == type_kind::structure; }
    [[nodiscard]] bool is_union() const { return kind_ == type_kind::union_type; }
    [[nodiscard]] bool is_function() const { return kind_ == type_kind::function; }
    [[nodiscard]] bool is_aggregate() const { return is_array() || is_struct() || is_union(); }
    /// Scalars: integers, floats and pointers.
    [[nodiscard]] bool is_scalar() const { return is_integer() || is_float() || is_pointer(); }
    /// Types an SSA value may have.
    [[nodiscard]] bool is_first_class() const { return is_scalar() || is_vector(); }
    /// Types that can be stored to and loaded from memory.
    [[nodiscard]] bool is_sized() const { return !is_void() && !is_function(); }

    [[nodiscard]] u32 integer_width() const;
    [[nodiscard]] float_format float_kind() const;
    /// Width in bits of an integer or float type.
    [[nodiscard]] u32 scalar_bits() const;
    /// Element type of a vector or array.
    [[nodiscard]] const type* element() const;
    /// Element count of a vector or array.
    [[nodiscard]] u64 count() const;
    /// The fields of a struct or the members of a union.
    [[nodiscard]] std::span<const type* const> fields() const;
    [[nodiscard]] bool is_packed() const { return packed_; }
    [[nodiscard]] const type* return_type() const;
    [[nodiscard]] std::span<const type* const> params() const;
    [[nodiscard]] bool is_variadic() const { return variadic_; }

    [[nodiscard]] std::string to_string() const;
    void print(std::string& out) const;

private:
    friend class type_table;
    type() = default;

    type_kind kind_ = type_kind::void_type;
    bool packed_ = false;
    bool variadic_ = false;
    u32 width_ = 0; ///< Integer width or float_format.
    u64 count_ = 0;
    const type* element_ = nullptr; ///< Element, or return type for functions.
    std::span<const type* const> members_;
};

/// Creates and uniques types. Owned by alpine::context.
class type_table {
public:
    type_table();
    type_table(const type_table&) = delete;
    type_table& operator=(const type_table&) = delete;

    [[nodiscard]] const type* void_type() const { return void_; }
    [[nodiscard]] const type* ptr() const { return ptr_; }
    [[nodiscard]] const type* i1() { return integer(1); }
    [[nodiscard]] const type* i8() { return integer(8); }
    [[nodiscard]] const type* i16() { return integer(16); }
    [[nodiscard]] const type* i32() { return integer(32); }
    [[nodiscard]] const type* i64() { return integer(64); }
    [[nodiscard]] const type* i128() { return integer(128); }
    /// Integer of the given width; asserts 1 <= width <= 65535.
    [[nodiscard]] const type* integer(u32 width);
    [[nodiscard]] const type* floating(float_format format) const;
    [[nodiscard]] const type* f32() const { return floating(float_format::f32); }
    [[nodiscard]] const type* f64() const { return floating(float_format::f64); }
    [[nodiscard]] const type* vector(const type* element, u64 count);
    [[nodiscard]] const type* array(const type* element, u64 count);
    [[nodiscard]] const type* structure(std::span<const type* const> fields, bool packed = false);
    /// A union of at least one member.
    [[nodiscard]] const type* union_(std::span<const type* const> members);
    [[nodiscard]] const type* function(const type* return_type, std::span<const type* const> params,
                                       bool variadic = false);

private:
    struct key {
        type_kind kind;
        bool flag;
        u64 count;
        const type* element;
        std::vector<const type*> members;
        bool operator==(const key&) const = default;
    };
    struct key_hash {
        usize operator()(const key& k) const;
    };

    const type* intern(key k, u32 width);

    arena arena_;
    const type* void_ = nullptr;
    const type* ptr_ = nullptr;
    const type* floats_[5] = {};
    std::unordered_map<u32, const type*> integers_;
    std::unordered_map<key, const type*, key_hash> composites_;
};

} // namespace alpine::lil
