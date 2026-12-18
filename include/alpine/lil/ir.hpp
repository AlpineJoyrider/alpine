#pragma once

#include "alpine/lil/data_layout.hpp"
#include "alpine/lil/opcode.hpp"
#include "alpine/lil/type.hpp"
#include "alpine/support/apint.hpp"
#include "alpine/support/arena.hpp"
#include "alpine/support/ilist.hpp"
#include "alpine/support/source.hpp"
#include "alpine/target/triple.hpp"

#include <map>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace alpine {
class context;
}

namespace alpine::lil {

class basic_block;
class function;
class instruction;
class module;
class value;

enum class value_kind : u8 {
    constant_int,
    constant_float,
    constant_null,
    constant_vector,
    constant_poison,
    global_variable,
    function,
    argument,
    block_param,
    instruction,
};

/// One operand slot of an instruction. Every use of a value is linked into that value's use list.
class use {
public:
    [[nodiscard]] value* get() const { return value_; }
    [[nodiscard]] instruction* user() const { return user_; }
    [[nodiscard]] use* next_use() const { return next_; }
    /// Points this slot at a new value (or nothing), updating both use lists.
    void set(value* v);

private:
    friend class instruction;
    friend class module;

    value* value_ = nullptr;
    instruction* user_ = nullptr;
    use* prev_ = nullptr;
    use* next_ = nullptr;
};

/// Anything that can be an operand.
class value {
public:
    value(const value&) = delete;
    value& operator=(const value&) = delete;

    [[nodiscard]] value_kind kind() const { return kind_; }
    [[nodiscard]] const type* ty() const { return type_; }
    /// The value's name without its sigil, or empty if unnamed.
    [[nodiscard]] std::string_view name() const { return name_; }
    /// Sets the name. The text must outlive the module; module::intern copies it into the module.
    void set_name(std::string_view name) { name_ = name; }

    [[nodiscard]] bool is_constant() const { return kind_ <= value_kind::constant_poison; }
    [[nodiscard]] bool is_global() const {
        return kind_ == value_kind::global_variable || kind_ == value_kind::function;
    }

    [[nodiscard]] use* first_use() const { return first_use_; }
    [[nodiscard]] bool has_uses() const { return first_use_ != nullptr; }
    [[nodiscard]] usize use_count() const;
    void replace_all_uses_with(value* replacement);

protected:
    value(value_kind kind, const type* t) : kind_(kind), type_(t) {}
    ~value() = default;

private:
    friend class use;

    value_kind kind_;
    const type* type_;
    std::string_view name_;
    use* first_use_ = nullptr;
};

class constant_int final : public value {
public:
    constant_int(const type* t, apint v)
        : value(value_kind::constant_int, t), value_(std::move(v)) {}
    [[nodiscard]] const apint& get() const { return value_; }

private:
    apint value_;
};

/// A float constant, stored as its exact bit pattern.
class constant_float final : public value {
public:
    constant_float(const type* t, apint bits)
        : value(value_kind::constant_float, t), bits_(std::move(bits)) {}
    [[nodiscard]] const apint& bits() const { return bits_; }
    [[nodiscard]] double to_double() const { return decode_float(ty()->float_kind(), bits_); }

private:
    apint bits_;
};

class constant_null final : public value {
public:
    explicit constant_null(const type* t) : value(value_kind::constant_null, t) {}
};

/// A vector constant: one constant (integer, float, null or poison) per lane.
class constant_vector final : public value {
public:
    constant_vector(const type* t, std::vector<value*> elements)
        : value(value_kind::constant_vector, t), elements_(std::move(elements)) {}
    [[nodiscard]] usize count() const { return elements_.size(); }
    [[nodiscard]] value* element(usize i) const { return elements_[i]; }
    [[nodiscard]] const std::vector<value*>& elements() const { return elements_; }

private:
    std::vector<value*> elements_;
};

/// A value whose use makes the result poison. Created by operations with violated flags.
class constant_poison final : public value {
public:
    explicit constant_poison(const type* t) : value(value_kind::constant_poison, t) {}
};

enum class linkage : u8 {
    internal, ///< Visible only inside the module.
    external, ///< Exported, or imported if the global is a declaration.
};

/// Functions and global variables. Their value is their address, so their type is ptr.
class global_value : public value {
public:
    [[nodiscard]] lil::linkage linkage() const { return linkage_; }
    void set_linkage(lil::linkage l) { linkage_ = l; }
    [[nodiscard]] module* parent() const { return parent_; }

protected:
    global_value(value_kind kind, const type* ptr_type, module* parent, lil::linkage l)
        : value(kind, ptr_type), parent_(parent), linkage_(l) {}

private:
    module* parent_;
    lil::linkage linkage_;
};

/// A pointer inside a byte initializer: the address of target plus addend, written over the
/// pointer-sized zero bytes at offset.
struct pointer_fixup {
    u64 offset = 0;
    global_value* target = nullptr;
    i64 addend = 0;
};

struct initializer {
    enum class kind : u8 { none, zero, constant, bytes };
    initializer::kind which = kind::none;
    value* constant = nullptr; ///< For kind::constant: a constant or a global's address.
    std::string_view bytes;    ///< For kind::bytes: raw contents, exactly the global's size.
    std::span<const pointer_fixup> pointers; ///< For kind::bytes: pointers, by offset.
};

class global_variable final : public global_value {
public:
    global_variable(const type* ptr_type, module* parent, lil::linkage l, const type* value_type,
                    bool is_const)
        : global_value(value_kind::global_variable, ptr_type, parent, l), value_type_(value_type),
          is_const_(is_const) {}

    [[nodiscard]] const type* value_type() const { return value_type_; }
    [[nodiscard]] bool is_const() const { return is_const_; }
    void set_const(bool c) { is_const_ = c; }
    /// A global without an initializer is a declaration of a global defined elsewhere.
    [[nodiscard]] bool is_declaration() const { return init_.which == initializer::kind::none; }
    [[nodiscard]] const lil::initializer& init() const { return init_; }
    void set_initializer(lil::initializer init) { init_ = init; }
    /// Requested alignment, or 0 for the natural alignment of the value type.
    [[nodiscard]] u64 align() const { return align_; }
    void set_align(u64 align) { align_ = align; }
    /// Zero bytes the object file puts after the value, such as the guard bytes of
    /// safety=full. Only the code generator sets it; LIL text does not show it.
    [[nodiscard]] u64 padding() const { return padding_; }
    void set_padding(u64 bytes) { padding_ = bytes; }

private:
    const type* value_type_;
    bool is_const_;
    lil::initializer init_;
    u64 align_ = 0;
    u64 padding_ = 0;
};

class argument final : public value {
public:
    argument(const type* t, function* parent, u32 index)
        : value(value_kind::argument, t), parent_(parent), index_(index) {}
    [[nodiscard]] function* parent() const { return parent_; }
    [[nodiscard]] u32 index() const { return index_; }

private:
    friend class function;

    function* parent_;
    u32 index_;
};

/// A block argument: the SSA alternative to a phi node.
class block_param final : public value {
public:
    block_param(const type* t, basic_block* parent, u32 index)
        : value(value_kind::block_param, t), parent_(parent), index_(index) {}
    [[nodiscard]] basic_block* parent() const { return parent_; }
    [[nodiscard]] u32 index() const { return index_; }

private:
    friend class basic_block;

    basic_block* parent_;
    u32 index_;
};

/// A branch destination and the arguments passed to the destination's parameters.
struct branch_target {
    basic_block* block = nullptr;
    u32 first_arg = 0; ///< Index of the first argument in the operand list.
    u32 arg_count = 0;
};

class instruction final : public value, public ilist_node<instruction> {
public:
    instruction(opcode op, const type* result_type)
        : value(value_kind::instruction, result_type), op_(op) {}

    [[nodiscard]] opcode op() const { return op_; }
    [[nodiscard]] bool is_terminator() const { return lil::is_terminator(op_); }
    [[nodiscard]] basic_block* parent() const { return parent_; }
    [[nodiscard]] u16 flags() const { return flags_; }
    [[nodiscard]] bool has_flag(u16 f) const { return (flags_ & f) != 0; }
    void set_flags(u16 f) { flags_ = f; }

    [[nodiscard]] int_predicate int_pred() const { return static_cast<int_predicate>(predicate_); }
    [[nodiscard]] float_predicate float_pred() const {
        return static_cast<float_predicate>(predicate_);
    }
    void set_predicate(u8 p) { predicate_ = p; }

    /// For alloca: the allocated type. For load: the loaded type. For store: the stored type.
    /// For call: the call-site signature.
    [[nodiscard]] const type* aux_type() const { return aux_type_; }
    void set_aux_type(const type* t) { aux_type_ = t; }
    /// For alloca, load and store: requested alignment, or 0 for natural alignment.
    [[nodiscard]] u64 align() const { return align_; }
    void set_align(u64 a) { align_ = a; }

    [[nodiscard]] usize operand_count() const { return operands_.size(); }
    [[nodiscard]] value* operand(usize i) const { return operands_[i].get(); }
    void set_operand(usize i, value* v) { operands_[i].set(v); }
    [[nodiscard]] std::span<use> operands() { return operands_; }
    [[nodiscard]] std::span<const use> operands() const { return operands_; }

    [[nodiscard]] usize target_count() const { return targets_.size(); }
    [[nodiscard]] basic_block* target(usize i) const { return targets_[i].block; }
    void set_target(usize i, basic_block* b) { targets_[i].block = b; }
    [[nodiscard]] const branch_target& target_info(usize i) const { return targets_[i]; }
    [[nodiscard]] std::span<const use> target_args(usize i) const {
        return std::span<const use>(operands_).subspan(targets_[i].first_arg,
                                                       targets_[i].arg_count);
    }

    /// For call: the callee and the arguments.
    [[nodiscard]] value* callee() const { return operand(0); }
    [[nodiscard]] usize call_arg_count() const { return operand_count() - 1; }
    [[nodiscard]] value* call_arg(usize i) const { return operand(i + 1); }
    /// For switch: number of cases, and each case's value. Target 0 is the default.
    [[nodiscard]] usize case_count() const { return targets_.size() - 1; }
    [[nodiscard]] const constant_int* case_value(usize i) const;

    [[nodiscard]] source_location location() const { return location_; }
    void set_location(source_location l) { location_ = l; }

    /// Detaches from all operands and removes this instruction from its block.
    /// The instruction must have no remaining uses.
    void erase_from_parent();
    /// Moves this instruction, keeping its operands and uses, to just before position, which
    /// may be in another block.
    void move_before(instruction* position);

private:
    friend class module;
    friend class basic_block;
    friend class builder;

    opcode op_;
    u8 predicate_ = 0;
    u16 flags_ = 0;
    const type* aux_type_ = nullptr;
    u64 align_ = 0;
    std::span<use> operands_;
    std::span<branch_target> targets_;
    basic_block* parent_ = nullptr;
    source_location location_;
};

class basic_block final : public ilist_node<basic_block> {
public:
    basic_block(function* parent, std::string_view name) : parent_(parent), name_(name) {}
    basic_block(const basic_block&) = delete;
    basic_block& operator=(const basic_block&) = delete;

    [[nodiscard]] function* parent() const { return parent_; }
    [[nodiscard]] std::string_view name() const { return name_; }
    void set_name(std::string_view name) { name_ = name; }

    [[nodiscard]] std::span<block_param* const> params() const { return params_; }
    [[nodiscard]] block_param* param(usize i) const { return params_[i]; }
    block_param* add_param(const type* t, std::string_view name = {});
    /// Removes parameter i, which must have no uses, and renumbers the rest. Every edge into
    /// this block must then drop the matching argument.
    void erase_param(usize i);

    [[nodiscard]] intrusive_list<instruction>& instructions() { return instructions_; }
    [[nodiscard]] const intrusive_list<instruction>& instructions() const { return instructions_; }
    [[nodiscard]] bool empty() const { return instructions_.empty(); }
    /// The last instruction if it is a terminator, otherwise null.
    [[nodiscard]] instruction* terminator() const;

    void append(instruction* inst);
    void insert_before(instruction* position, instruction* inst);
    /// Moves every instruction of other to the end of this block, keeping their operands.
    void splice_from(basic_block& other);
    /// Moves first and every instruction after it to the end of dest.
    void move_tail_to(instruction* first, basic_block& dest);

    [[nodiscard]] source_location location() const { return location_; }
    void set_location(source_location l) { location_ = l; }

private:
    function* parent_;
    std::string_view name_;
    std::vector<block_param*> params_;
    intrusive_list<instruction> instructions_;
    source_location location_;
};

/// The name of the built-in function `void @alpine.va_start(ptr list)`, declared like any
/// external function. Called in a variadic function, it fills the target's C va_list at list
/// so that it reaches the first variadic argument (on x86-64 SysV, the 24-byte
/// { i32 gp_offset, i32 fp_offset, ptr overflow_arg_area, ptr reg_save_area }). Reading the
/// arguments is ordinary code on that structure, as the C ABI describes.
inline constexpr std::string_view va_start_name = "alpine.va_start";
/// `i32 @alpine.cpuid(i32 leaf, i32 subleaf, i32 register)`: one register of the x86 cpuid
/// instruction's result, where register is a constant: 0 for eax, 1 ebx, 2 ecx, 3 edx.
inline constexpr std::string_view cpuid_name = "alpine.cpuid";
/// `i64 @alpine.xgetbv(i32 index)`: the extended control register index (XCR0 for 0), which
/// says which register state the operating system saves. Only valid when cpuid reports
/// OSXSAVE.
inline constexpr std::string_view xgetbv_name = "alpine.xgetbv";
/// `i1 @alpine.cpu_at_least(i32 level)`: whether the module's CPU (see module::cpu) is at
/// least the given x86-64 level, a constant. Folds to a constant once the CPU is known.
inline constexpr std::string_view cpu_at_least_name = "alpine.cpu_at_least";

/// `i64 @alpine.aarch64_id_reg(i32 which)`: an AArch64 ID register, which says what the CPU
/// has: 0 for ID_AA64ISAR0_EL1, 1 for ID_AA64ISAR1_EL1, 2 for ID_AA64PFR0_EL1 (which a
/// constant). Linux lets programs read them (mrs), and fills in the fields it supports.
inline constexpr std::string_view aarch64_id_reg_name = "alpine.aarch64_id_reg";

/// Whether f is one of the built-in functions above, which the backends expand in place and
/// emit no symbol for.
[[nodiscard]] inline bool is_builtin_name(std::string_view name) {
    return name == va_start_name || name == cpuid_name || name == xgetbv_name ||
           name == cpu_at_least_name || name == aarch64_id_reg_name;
}

class function final : public global_value {
public:
    function(const type* ptr_type, module* parent, lil::linkage l, const type* signature);

    [[nodiscard]] const type* signature() const { return signature_; }
    [[nodiscard]] const type* return_type() const { return signature_->return_type(); }
    [[nodiscard]] std::span<argument* const> args() const { return args_; }
    [[nodiscard]] argument* arg(usize i) const { return args_[i]; }

    /// A function without blocks is a declaration of a function defined elsewhere.
    [[nodiscard]] bool is_declaration() const { return blocks_.empty(); }
    [[nodiscard]] intrusive_list<basic_block>& blocks() { return blocks_; }
    [[nodiscard]] const intrusive_list<basic_block>& blocks() const { return blocks_; }
    [[nodiscard]] basic_block* entry() const { return blocks_.front(); }
    /// Creates a block at the end of the function.
    basic_block* create_block(std::string_view name = {});
    /// Changes the signature to one whose parameters are those of the arguments at the indices
    /// in keep, in order; the other arguments must be unused and are dropped. Calls are not
    /// updated.
    void change_signature(const type* signature, std::span<const usize> keep);
    /// Changes the signature to any other, giving the function new arguments of the new
    /// parameter types. Returns the old arguments, which keep their uses until the caller
    /// replaces them. Calls are not updated.
    std::vector<argument*> replace_signature(const type* signature);

    [[nodiscard]] source_location location() const { return location_; }
    void set_location(source_location l) { location_ = l; }

    /// Whether the inliner must leave calls to this function alone (`noinline`).
    [[nodiscard]] bool is_noinline() const { return noinline_; }
    void set_noinline(bool v) { noinline_ = v; }

private:
    friend class module;

    bool noinline_ = false;
    const type* signature_;
    std::vector<argument*> args_;
    intrusive_list<basic_block> blocks_;
    source_location location_;
};

/// A unit of LIL: functions, global variables and the uniqued constants they use.
///
/// Declare variables as `lil::module m(...)`, not `module m(...)`: since C++20, a line that
/// starts with `module name` is a module declaration, and MSVC rejects it.
class module {
public:
    module(alpine::context& ctx, std::string_view name, triple target = triple::host());
    module(const module&) = delete;
    module& operator=(const module&) = delete;
    ~module();

    [[nodiscard]] alpine::context& ctx() const { return ctx_; }
    [[nodiscard]] type_table& types() const;
    [[nodiscard]] std::string_view name() const { return name_; }
    void set_name(std::string_view name) { name_ = intern(name); }
    [[nodiscard]] const triple& target() const { return target_; }
    void set_target(const triple& t);
    /// The CPU code is generated for; it decides, for one, how wide vectors are made.
    [[nodiscard]] const alpine::cpu& cpu() const { return cpu_; }
    void set_cpu(const alpine::cpu& c) { cpu_ = c; }
    [[nodiscard]] const data_layout& layout() const { return layout_; }

    /// Copies text into memory owned by the module.
    std::string_view intern(std::string_view text) { return arena_.copy_string(text); }
    [[nodiscard]] arena& memory() { return arena_; }

    constant_int* get_int(const type* t, const apint& v);
    constant_int* get_int(const type* t, u64 v);
    constant_int* get_bool(bool v) { return get_int(types().i1(), v ? 1 : 0); }
    constant_float* get_float_bits(const type* t, const apint& bits);
    constant_float* get_float(const type* t, double v);
    constant_null* get_null() { return null_; }
    constant_poison* get_poison(const type* t);
    /// A vector constant of type t (a vector type) with one constant per lane.
    constant_vector* get_vector(const type* t, std::span<value* const> elements);
    /// A vector constant of type t with every lane equal to element.
    constant_vector* get_splat(const type* t, value* element);

    /// Creates a function. The name must be new in the module.
    function* create_function(std::string_view name, const type* signature,
                              lil::linkage l = linkage::external);
    /// Creates a global variable. The name must be new in the module.
    global_variable* create_global(std::string_view name, const type* value_type,
                                   lil::linkage l = linkage::internal, bool is_const = false);
    [[nodiscard]] global_value* find_global(std::string_view name) const;
    [[nodiscard]] function* find_function(std::string_view name) const;

    [[nodiscard]] const std::vector<function*>& functions() const { return functions_; }
    /// Deletes a function that nothing uses any more, body included.
    void erase_function(function* f);
    [[nodiscard]] const std::vector<global_variable*>& globals() const { return globals_; }
    /// Deletes a global variable that nothing uses any more.
    void erase_global(global_variable* g);

    /// Creates a detached instruction with room for the given operands and targets.
    instruction* create_instruction(opcode op, const type* result_type, usize operand_count,
                                    usize target_count);

private:
    struct apint_key {
        const type* t;
        apint v;
        bool operator==(const apint_key& o) const { return t == o.t && v == o.v; }
    };
    struct apint_key_hash {
        usize operator()(const apint_key& k) const {
            return static_cast<usize>(k.v.hash() ^ reinterpret_cast<usize>(k.t));
        }
    };

    alpine::context& ctx_;
    arena arena_;
    std::string_view name_;
    triple target_;
    alpine::cpu cpu_;
    data_layout layout_;
    constant_null* null_;
    std::unordered_map<apint_key, constant_int*, apint_key_hash> ints_;
    std::unordered_map<apint_key, constant_float*, apint_key_hash> floats_;
    std::unordered_map<const type*, constant_poison*> poisons_;
    std::map<std::pair<const type*, std::vector<value*>>, constant_vector*> vectors_;
    std::unordered_map<std::string_view, global_value*> symbols_;
    std::vector<function*> functions_;
    std::vector<global_variable*> globals_;
};

} // namespace alpine::lil
