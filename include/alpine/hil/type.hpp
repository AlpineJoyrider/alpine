#pragma once

#include "alpine/support/arena.hpp"
#include "alpine/support/common.hpp"
#include "alpine/support/float_format.hpp"

#include <map>
#include <span>
#include <string>
#include <tuple>
#include <vector>

namespace alpine::hil {

struct struct_decl;
struct enum_decl;

enum class type_kind : u8 {
    error, ///< The type of an expression that already has an error; suppresses follow-on errors.
    void_type,
    never,
    boolean,
    integer,
    floating,
    pointer,     ///< ^T, ?^T, ^const T; the pointee may be a function type.
    array,       ///< [N]T
    slice,       ///< []T or []const T: a pointer and a length.
    vector,      ///< <N>T: N lanes of an integer, float or bool, operated on together.
    structure,   ///< A struct or a union; see is_union().
    enumeration, ///< enum Name : T { ... }: a distinct type stored as its integer type T.
    function,    ///< Only as the pointee of a pointer: ^fun(A, B) -> R.
    va_list,     ///< The C va_list of the target: where @va_arg finds the next argument.
};

/// A HIL type. Types are uniqued by their type_table, so they compare by address.
class type {
public:
    [[nodiscard]] type_kind kind() const { return kind_; }
    [[nodiscard]] bool is_error() const { return kind_ == type_kind::error; }
    [[nodiscard]] bool is_void() const { return kind_ == type_kind::void_type; }
    [[nodiscard]] bool is_never() const { return kind_ == type_kind::never; }
    [[nodiscard]] bool is_bool() const { return kind_ == type_kind::boolean; }
    [[nodiscard]] bool is_integer() const { return kind_ == type_kind::integer; }
    [[nodiscard]] bool is_float() const { return kind_ == type_kind::floating; }
    [[nodiscard]] bool is_pointer() const { return kind_ == type_kind::pointer; }
    [[nodiscard]] bool is_array() const { return kind_ == type_kind::array; }
    [[nodiscard]] bool is_slice() const { return kind_ == type_kind::slice; }
    [[nodiscard]] bool is_vector() const { return kind_ == type_kind::vector; }
    /// Structs and unions: types with named fields.
    [[nodiscard]] bool is_struct() const { return kind_ == type_kind::structure; }
    /// A union: every field starts at offset 0.
    [[nodiscard]] bool is_union() const;
    /// A packed struct: its fields are bit fields of one integer.
    [[nodiscard]] bool is_packed() const;
    [[nodiscard]] bool is_enum() const { return kind_ == type_kind::enumeration; }
    [[nodiscard]] bool is_function() const { return kind_ == type_kind::function; }
    [[nodiscard]] bool is_va_list() const { return kind_ == type_kind::va_list; }
    [[nodiscard]] bool is_numeric() const { return is_integer() || is_float(); }
    /// Arrays, structs and unions: values that live in memory and are copied as a whole.
    /// Packed structs are not aggregates: they are stored and passed like integers.
    [[nodiscard]] bool is_aggregate() const {
        return is_array() || is_slice() || is_va_list() || (is_struct() && !is_packed());
    }
    /// A type a variable, field or element can have.
    [[nodiscard]] bool is_object() const {
        return !is_void() && !is_never() && !is_function() && !is_error();
    }

    // Integers.
    [[nodiscard]] u32 width() const { return width_; }
    [[nodiscard]] bool is_signed() const { return signed_; }
    /// usize and isize: as wide as a pointer on the target, and distinct from u64 and i64.
    [[nodiscard]] bool is_pointer_sized() const { return pointer_sized_; }

    // Floats.
    [[nodiscard]] float_format format() const { return format_; }

    // Pointers, arrays, slices and vectors (element(), count() and is_const()).
    [[nodiscard]] const type* pointee() const { return element_; }
    [[nodiscard]] const type* element() const { return element_; }
    [[nodiscard]] bool is_nullable() const { return nullable_; }
    [[nodiscard]] bool is_const() const { return const_; }
    [[nodiscard]] u64 count() const { return count_; }

    // Structs and unions.
    [[nodiscard]] struct_decl* decl() const { return decl_; }

    // Enums.
    [[nodiscard]] enum_decl* enumeration() const { return enum_; }
    /// The integer type an enum is stored as.
    [[nodiscard]] const type* backing() const { return element_; }

    // Functions.
    [[nodiscard]] const type* return_type() const { return element_; }
    [[nodiscard]] std::span<const type* const> params() const { return params_; }
    /// A C variadic function, fun(A, ...): calls may pass more arguments after the params.
    [[nodiscard]] bool is_variadic() const { return variadic_; }

    [[nodiscard]] std::string to_string() const;

private:
    friend class type_table;
    type() = default;

    type_kind kind_ = type_kind::error;
    u32 width_ = 0;
    bool signed_ = false;
    bool pointer_sized_ = false;
    bool nullable_ = false;
    bool const_ = false;
    float_format format_ = float_format::f64;
    const type* element_ = nullptr;
    u64 count_ = 0;
    struct_decl* decl_ = nullptr;
    enum_decl* enum_ = nullptr;
    std::vector<const type*> params_;
    bool variadic_ = false;
};

/// Creates and uniques HIL types. Each hil::module has its own table.
class type_table {
public:
    explicit type_table(u32 pointer_bits = 64);
    type_table(const type_table&) = delete;
    type_table& operator=(const type_table&) = delete;

    [[nodiscard]] const type* error() const { return error_; }
    [[nodiscard]] const type* void_type() const { return void_; }
    [[nodiscard]] const type* never() const { return never_; }
    [[nodiscard]] const type* boolean() const { return bool_; }
    [[nodiscard]] const type* va_list() const { return va_list_; }
    /// iN or uN; width is 1 to 65535.
    [[nodiscard]] const type* integer(u32 width, bool is_signed);
    [[nodiscard]] const type* usize() const { return usize_; }
    [[nodiscard]] const type* isize() const { return isize_; }
    [[nodiscard]] const type* floating(float_format format) const;
    [[nodiscard]] const type* pointer(const type* pointee, bool nullable = false,
                                      bool is_const = false);
    [[nodiscard]] const type* array(const type* element, u64 count);
    [[nodiscard]] const type* slice(const type* element, bool is_const = false);
    [[nodiscard]] const type* vector(const type* element, u64 count);
    [[nodiscard]] const type* structure(struct_decl* decl);
    /// An enum whose backing integer type is known.
    [[nodiscard]] const type* enumeration(enum_decl* decl, const type* backing);
    [[nodiscard]] const type* function(const type* return_type, std::span<const type* const> params,
                                       bool variadic = false);

    /// The width of usize and isize, from the module's target.
    [[nodiscard]] u32 pointer_bits() const { return pointer_bits_; }

private:
    type* make(type_kind kind);

    arena arena_;
    const type* error_;
    const type* void_;
    const type* never_;
    const type* bool_;
    const type* va_list_;
    const type* usize_;
    const type* isize_;
    const type* floats_[5];
    u32 pointer_bits_ = 64;
    std::map<std::pair<u32, bool>, const type*> integers_;
    std::map<std::tuple<const type*, bool, bool>, const type*> pointers_;
    std::map<std::pair<const type*, u64>, const type*> arrays_;
    std::map<std::pair<const type*, bool>, const type*> slices_;
    std::map<std::pair<const type*, u64>, const type*> vectors_;
    std::map<struct_decl*, const type*> structs_;
    std::map<enum_decl*, const type*> enums_;
    std::map<std::vector<const type*>, const type*> functions_; ///< Key: return type, then params,
                                                                ///< then null if variadic.
};

} // namespace alpine::hil
