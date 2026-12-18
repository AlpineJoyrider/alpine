#pragma once

#include "alpine/hil/type.hpp"
#include "alpine/support/apint.hpp"
#include "alpine/support/arena.hpp"
#include "alpine/support/source.hpp"
#include "alpine/target/triple.hpp"

#include <span>
#include <string_view>
#include <vector>

/// The HIL syntax tree. The parser (or a frontend) builds it; the checker fills in the fields
/// marked "set by the checker"; lowering turns a checked tree into LIL.
namespace alpine::hil {

// ---------------------------------------------------------------------------------------------
// Type syntax

enum class type_expr_kind : u8 { named, pointer, array, slice, vector, function };

/// A type as written in the source. The checker resolves it to a hil::type.
struct type_expr {
    type_expr_kind kind = type_expr_kind::named;
    source_location location;
    std::string_view name;          ///< named: a primitive ("i32", "usize") or a struct name.
    bool nullable = false;          ///< pointer: ?^T
    bool is_const = false;          ///< pointer: ^const T; slice: []const T
    type_expr* element = nullptr;   ///< pointer: the pointee; array: the element; function: the
                                    ///< return type, or null for void.
    u64 count = 0;                  ///< array: the length; vector: the lane count.
    std::vector<type_expr*> params; ///< function: the parameter types.
    bool variadic = false;          ///< function: ends with '...'.
    const type* resolved = nullptr; ///< Set by the checker.
};

// ---------------------------------------------------------------------------------------------
// Expressions

enum class expr_kind : u8 {
    int_literal,
    float_literal,
    bool_literal,
    null_literal,
    string_literal,
    name,
    unary,
    binary,
    call,
    index,
    slice,
    field,
    deref,
    cast,
    aggregate,
    intrinsic,
};

enum class unary_op : u8 { neg, bit_not, logical_not, address_of };

enum class binary_op : u8 {
    add, ///< Traps on overflow under safety=checks; wraps otherwise.
    sub,
    mul,
    add_wrap, ///< +% always wraps.
    sub_wrap, ///< -%
    mul_wrap, ///< *%
    div,
    rem,
    shl,
    shr,
    bit_and,
    bit_or,
    bit_xor,
    eq,
    ne,
    lt,
    le,
    gt,
    ge,
    logical_and,
    logical_or,
};

[[nodiscard]] std::string_view spelling(unary_op op);
[[nodiscard]] std::string_view spelling(binary_op op);
[[nodiscard]] bool is_comparison(binary_op op);

struct decl;

struct expr {
    expr_kind kind;
    source_location location;
    const type* ty = nullptr; ///< Set by the checker.

    template <typename T>
    [[nodiscard]] T& as() {
        ALPINE_ASSERT(kind == T::static_kind);
        return static_cast<T&>(*this);
    }
    template <typename T>
    [[nodiscard]] const T& as() const {
        ALPINE_ASSERT(kind == T::static_kind);
        return static_cast<const T&>(*this);
    }

protected:
    expr(expr_kind k, source_location l) : kind(k), location(l) {}
};

/// An integer literal; also character literals like 'a'. It has no type of its own: the
/// checker gives it the type its context expects, or i32.
struct int_literal_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::int_literal;
    int_literal_expr(source_location l, apint v) : expr(static_kind, l), value(std::move(v)) {}
    apint value;           ///< The magnitude, as written.
    bool negative = false; ///< Set by the checker when a unary minus folds into the literal.
    bool is_char = false;  ///< Written as a character literal; only affects printing.
};

/// A float literal; f64 unless the context expects another float type.
struct float_literal_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::float_literal;
    float_literal_expr(source_location l, double v, std::string_view t)
        : expr(static_kind, l), value(v), text(t) {}
    double value;
    std::string_view text; ///< As written, for printing.
};

struct bool_literal_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::bool_literal;
    bool_literal_expr(source_location l, bool v) : expr(static_kind, l), value(v) {}
    bool value;
};

struct null_literal_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::null_literal;
    explicit null_literal_expr(source_location l) : expr(static_kind, l) {}
};

/// A string literal: a ^const u8 pointing at the bytes followed by a zero byte.
struct string_literal_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::string_literal;
    string_literal_expr(source_location l, std::string_view v) : expr(static_kind, l), value(v) {}
    std::string_view value; ///< The decoded bytes, without the terminating zero.
};

struct name_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::name;
    name_expr(source_location l, std::string_view n) : expr(static_kind, l), name(n) {}
    std::string_view name;
    decl* target = nullptr; ///< Set by the checker: a variable or a function.
};

struct unary_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::unary;
    unary_expr(source_location l, unary_op o, expr* e) : expr(static_kind, l), op(o), operand(e) {}
    unary_op op;
    expr* operand;
};

struct binary_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::binary;
    binary_expr(source_location l, binary_op o, expr* a, expr* b)
        : expr(static_kind, l), op(o), lhs(a), rhs(b) {}
    binary_op op;
    expr* lhs;
    expr* rhs;
};

struct call_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::call;
    call_expr(source_location l, expr* c) : expr(static_kind, l), callee(c) {}
    expr* callee;
    std::vector<expr*> args;
};

/// a[i] on an array, or p[i] on a pointer (the i-th element after p).
struct index_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::index;
    index_expr(source_location l, expr* b, expr* i) : expr(static_kind, l), base(b), index(i) {}
    expr* base;
    expr* index;
};

/// base[low..high]: a slice of an array, a slice or a pointer. low defaults to 0 and high to
/// the length; a pointer needs high.
struct slice_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::slice;
    slice_expr(source_location l, expr* b, expr* lo, expr* hi)
        : expr(static_kind, l), base(b), low(lo), high(hi) {}
    expr* base;
    expr* low;  ///< May be null.
    expr* high; ///< May be null.
};

/// s.f on a struct, or p.f on a pointer to a struct; s.ptr and s.len on a slice.
struct field_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::field;
    field_expr(source_location l, expr* b, std::string_view n)
        : expr(static_kind, l), base(b), name(n) {}
    expr* base;
    std::string_view name;
    u32 field_index = 0;          ///< Set by the checker; for enum members, the member index.
    bool through_pointer = false; ///< Set by the checker: base is a pointer to the struct.
    bool enum_member = false;     ///< Set by the checker: Name.member names an enum constant.
    bool slice_field = false;     ///< Set by the checker: .ptr (index 0) or .len (1) of a slice.
};

/// p^: the value p points to.
struct deref_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::deref;
    deref_expr(source_location l, expr* p) : expr(static_kind, l), pointer(p) {}
    expr* pointer;
};

/// e as T
struct cast_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::cast;
    cast_expr(source_location l, expr* e, type_expr* t)
        : expr(static_kind, l), operand(e), target(t) {}
    expr* operand;
    type_expr* target;
};

/// Point{x: 1, y: 2}, Point{1, 2} or [3]i32{1, 2, 3}. Missing fields and elements are zero.
struct aggregate_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::aggregate;
    aggregate_expr(source_location l, type_expr* t) : expr(static_kind, l), type_syntax(t) {}
    type_expr* type_syntax;
    struct element {
        std::string_view field; ///< Empty for positional elements.
        source_location location;
        expr* value;
        u32 index = 0; ///< Set by the checker: the field or element index.
    };
    std::vector<element> elements;
};

enum class intrinsic_kind : u8 {
    size_of,  ///< @sizeof(T)
    align_of, ///< @alignof(T)
    trap,     ///< @trap()
    splat,    ///< @splat(<N>T, x): every lane x
    select,   ///< @select(mask, a, b): lane by lane, a where mask is true
    shuffle,  ///< @shuffle(a, b, 0, 5, ...): lanes of a (0..N-1) and b (N..2N-1)
    reduce_add,
    reduce_mul,
    reduce_min,
    reduce_max,
    reduce_and,
    reduce_or,
    reduce_xor,
    any,      ///< @any(mask): some lane is true
    all,      ///< @all(mask): every lane is true
    va_start, ///< @va_start(list): list reaches the first variadic argument
    va_arg,   ///< @va_arg(T, list): the next variadic argument, as a T
    va_end,   ///< @va_end(list): done with list
    cpu_has,  ///< @cpu_has(avx2): whether the CPU running the program has the feature
};

/// Where cpuid reports a CPU feature that @cpu_has can test.
struct cpu_feature {
    std::string_view name;
    u8 level;    ///< The x86-64 level that guarantees it (1 to 4), or 0 if none does.
    u32 leaf;    ///< cpuid leaf (the subleaf is 0).
    u8 reg;      ///< 0 eax, 1 ebx, 2 ecx, 3 edx.
    u8 bit;      ///< The bit in that register.
    u8 os_state; ///< 0, or 1 if the OS must save AVX state, 2 if AVX-512 state.
};

/// The x86-64 features @cpu_has knows, in a fixed order (their index is their bit in the
/// runtime feature mask).
[[nodiscard]] std::span<const cpu_feature> cpu_features();

/// Where an AArch64 ID register reports a CPU feature that @cpu_has can test: a 4-bit field
/// that is at least min.
struct aarch64_cpu_feature {
    std::string_view name;
    u8 reg;            ///< As @alpine.aarch64_id_reg numbers them: 0 ISAR0, 1 ISAR1, 2 PFR0.
    u8 shift;          ///< The field's lowest bit.
    u8 min;            ///< The smallest field value that means the feature is there.
    bool signed_field; ///< A signed field, where 0xf (-1) means "not implemented".
    bool baseline;     ///< Every AArch64 Linux system has it, so it is known at compile time.
};

/// The AArch64 features @cpu_has knows, in a fixed order (their index is their bit in the
/// runtime feature mask).
[[nodiscard]] std::span<const aarch64_cpu_feature> aarch64_cpu_features();

/// The names of the features @cpu_has knows on a target.
[[nodiscard]] std::vector<std::string_view> cpu_feature_names(const triple& target);

/// The name after '@'.
[[nodiscard]] std::string_view intrinsic_name(intrinsic_kind k);
/// Intrinsics written with a type as their first argument.
[[nodiscard]] bool intrinsic_takes_type(intrinsic_kind k);

/// @name(...): built-in operations.
struct intrinsic_expr final : expr {
    static constexpr expr_kind static_kind = expr_kind::intrinsic;
    intrinsic_expr(source_location l, intrinsic_kind k) : expr(static_kind, l), which(k) {}
    intrinsic_kind which;
    type_expr* type_arg = nullptr;
    std::vector<expr*> args;
};

// ---------------------------------------------------------------------------------------------
// Declarations

enum class decl_kind : u8 { variable, function, structure, enumeration };

struct decl {
    decl_kind kind;
    source_location location;
    std::string_view name;

protected:
    decl(decl_kind k, source_location l, std::string_view n) : kind(k), location(l), name(n) {}
};

enum class variable_kind : u8 { local, param, global };

/// A local variable, a parameter or a global.
struct variable_decl final : decl {
    variable_decl(source_location l, std::string_view n, variable_kind k)
        : decl(decl_kind::variable, l, n), which(k) {}
    variable_kind which;
    type_expr* type_syntax = nullptr;
    expr* init = nullptr; ///< Optional; variables without one start as zero.
    bool is_const = false;
    bool is_export = false;   ///< Globals only.
    bool is_extern = false;   ///< Globals only: defined in another object.
    const type* ty = nullptr; ///< Set by the checker.
};

struct stmt;
struct block_stmt;

struct function_decl final : decl {
    function_decl(source_location l, std::string_view n) : decl(decl_kind::function, l, n) {}
    type_expr* return_syntax = nullptr;
    std::vector<variable_decl*> params;
    block_stmt* body = nullptr; ///< Null for an extern declaration.
    bool is_export = false;
    bool is_extern = false;
    bool is_variadic = false; ///< The parameters end with '...'.
    const type* ty = nullptr; ///< Set by the checker: the function type (not a pointer).
};

struct field_decl {
    std::string_view name;
    source_location location;
    type_expr* type_syntax = nullptr;
    const type* ty = nullptr; ///< Set by the checker.
    u32 bit_offset = 0;       ///< Set by the checker in packed structs: the lowest bit.
};

/// A struct, or a union when is_union is set. A packed struct's fields are bit fields of one
/// integer, the first field in the lowest bits.
struct struct_decl final : decl {
    struct_decl(source_location l, std::string_view n) : decl(decl_kind::structure, l, n) {}
    std::vector<field_decl> fields;
    bool is_union = false;
    bool is_packed = false;
    u32 bit_width = 0; ///< Set by the checker for packed structs: the sum of the field widths.
    const type* ty = nullptr; ///< Set by the checker.
    /// Set by the checker once the field types are known; used to find recursive structs.
    enum class state : u8 { unresolved, resolving, resolved } status = state::unresolved;
};

struct enum_member {
    std::string_view name;
    source_location location;
    expr* value = nullptr; ///< Optional: an integer literal, possibly negated.
    apint resolved;        ///< Set by the checker: the value, in the backing type's width.
};

/// enum Name : T { a, b = 5, c }. Without '= value' a member is one more than the one before,
/// and the first is 0.
struct enum_decl final : decl {
    enum_decl(source_location l, std::string_view n) : decl(decl_kind::enumeration, l, n) {}
    type_expr* backing_syntax = nullptr; ///< Optional; i32 when left out.
    std::vector<enum_member> members;
    const type* ty = nullptr; ///< Set by the checker.
};

// ---------------------------------------------------------------------------------------------
// Statements

enum class stmt_kind : u8 {
    block,
    declaration,
    expression,
    assign,
    if_,
    while_,
    for_,
    break_,
    continue_,
    return_,
};

struct stmt {
    stmt_kind kind;
    source_location location;

    template <typename T>
    [[nodiscard]] T& as() {
        ALPINE_ASSERT(kind == T::static_kind);
        return static_cast<T&>(*this);
    }
    template <typename T>
    [[nodiscard]] const T& as() const {
        ALPINE_ASSERT(kind == T::static_kind);
        return static_cast<const T&>(*this);
    }

protected:
    stmt(stmt_kind k, source_location l) : kind(k), location(l) {}
};

struct block_stmt final : stmt {
    static constexpr stmt_kind static_kind = stmt_kind::block;
    explicit block_stmt(source_location l) : stmt(static_kind, l) {}
    std::vector<stmt*> stmts;
};

struct declaration_stmt final : stmt {
    static constexpr stmt_kind static_kind = stmt_kind::declaration;
    declaration_stmt(source_location l, variable_decl* v) : stmt(static_kind, l), variable(v) {}
    variable_decl* variable;
};

struct expression_stmt final : stmt {
    static constexpr stmt_kind static_kind = stmt_kind::expression;
    expression_stmt(source_location l, expr* e) : stmt(static_kind, l), value(e) {}
    expr* value;
};

/// target = value, or a compound assignment like target += value when op is set.
struct assign_stmt final : stmt {
    static constexpr stmt_kind static_kind = stmt_kind::assign;
    assign_stmt(source_location l, expr* t, expr* v) : stmt(static_kind, l), target(t), value(v) {}
    expr* target;
    expr* value;
    bool compound = false;
    binary_op op = binary_op::add; ///< For compound assignments.
};

struct if_stmt final : stmt {
    static constexpr stmt_kind static_kind = stmt_kind::if_;
    if_stmt(source_location l, expr* c, stmt* t, stmt* e)
        : stmt(static_kind, l), condition(c), then_branch(t), else_branch(e) {}
    expr* condition;
    stmt* then_branch;
    stmt* else_branch; ///< May be null.
};

struct while_stmt final : stmt {
    static constexpr stmt_kind static_kind = stmt_kind::while_;
    while_stmt(source_location l, expr* c, stmt* b) : stmt(static_kind, l), condition(c), body(b) {}
    expr* condition;
    stmt* body;
};

/// for (init; condition; step) body. Each part may be missing.
struct for_stmt final : stmt {
    static constexpr stmt_kind static_kind = stmt_kind::for_;
    explicit for_stmt(source_location l) : stmt(static_kind, l) {}
    stmt* init = nullptr;
    expr* condition = nullptr;
    stmt* step = nullptr;
    stmt* body = nullptr;
};

struct break_stmt final : stmt {
    static constexpr stmt_kind static_kind = stmt_kind::break_;
    explicit break_stmt(source_location l) : stmt(static_kind, l) {}
};

struct continue_stmt final : stmt {
    static constexpr stmt_kind static_kind = stmt_kind::continue_;
    explicit continue_stmt(source_location l) : stmt(static_kind, l) {}
};

struct return_stmt final : stmt {
    static constexpr stmt_kind static_kind = stmt_kind::return_;
    return_stmt(source_location l, expr* v) : stmt(static_kind, l), value(v) {}
    expr* value; ///< May be null.
};

// ---------------------------------------------------------------------------------------------
// Module

/// One HIL translation unit. Nodes are allocated in the module's arena with make().
class module {
public:
    explicit module(std::string_view name, triple target = triple::host());
    module(const module&) = delete;
    module& operator=(const module&) = delete;

    [[nodiscard]] std::string_view name() const { return name_; }
    [[nodiscard]] const triple& target() const { return target_; }
    /// Retargets the module before it is checked (the pointer size stays 64 bits).
    void set_target(const triple& t) { target_ = t; }
    [[nodiscard]] type_table& types() { return types_; }
    [[nodiscard]] const type_table& types() const { return types_; }

    template <typename T, typename... Args>
    T* make(Args&&... args) {
        return arena_.make<T>(std::forward<Args>(args)...);
    }
    std::string_view intern(std::string_view text) { return arena_.copy_string(text); }

    /// Top-level declarations in source order.
    std::vector<decl*> decls;

private:
    arena arena_;
    std::string_view name_;
    triple target_;
    type_table types_;
};

} // namespace alpine::hil
