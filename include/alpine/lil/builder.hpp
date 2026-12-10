#pragma once

#include "alpine/lil/ir.hpp"

#include <functional>
#include <initializer_list>
#include <span>

namespace alpine::lil {

/// A destination block together with the arguments passed to its parameters.
struct jump_to {
    basic_block* block;
    std::span<value* const> args = {};
};

struct switch_case {
    apint value;
    jump_to target;
};

/// Creates instructions at an insertion point. The builder does not check types;
/// run the verifier on the result.
class builder {
public:
    explicit builder(module& m) : module_(m) {}

    [[nodiscard]] module& mod() const { return module_; }
    [[nodiscard]] type_table& types() const { return module_.types(); }

    /// Appends new instructions to the end of block.
    void set_insert_point(basic_block* block) {
        block_ = block;
        before_ = nullptr;
    }
    /// Inserts new instructions before position.
    void set_insert_point(instruction* position) {
        block_ = position->parent();
        before_ = position;
    }
    [[nodiscard]] basic_block* insert_block() const { return block_; }
    /// Location attached to every instruction created from now on.
    void set_location(source_location l) { location_ = l; }

    // Constants.
    value* int_const(const type* t, u64 v) { return module_.get_int(t, v); }
    value* int_const(const type* t, const apint& v) { return module_.get_int(t, v); }
    value* bool_const(bool v) { return module_.get_bool(v); }
    value* float_const(const type* t, double v) { return module_.get_float(t, v); }
    value* null() { return module_.get_null(); }
    value* poison(const type* t) { return module_.get_poison(t); }

    // Arithmetic.
    instruction* binary(opcode op, value* lhs, value* rhs, u16 flags = 0,
                        std::string_view name = {});
    instruction* add(value* a, value* b, u16 flags = 0) { return binary(opcode::add, a, b, flags); }
    instruction* sub(value* a, value* b, u16 flags = 0) { return binary(opcode::sub, a, b, flags); }
    instruction* mul(value* a, value* b, u16 flags = 0) { return binary(opcode::mul, a, b, flags); }
    instruction* fneg(value* v, u16 flags = 0, std::string_view name = {});
    instruction* icmp(int_predicate p, value* lhs, value* rhs, std::string_view name = {});
    instruction* fcmp(float_predicate p, value* lhs, value* rhs, u16 flags = 0,
                      std::string_view name = {});
    instruction* cast(opcode op, value* v, const type* to, std::string_view name = {});
    instruction* select(value* condition, value* if_true, value* if_false,
                        std::string_view name = {});
    instruction* freeze(value* v, std::string_view name = {});

    // Vector lanes.
    /// Lane index of vector v; an index past the end gives poison.
    instruction* extract_element(value* v, value* index, std::string_view name = {});
    /// v with lane index replaced by element; an index past the end gives poison.
    instruction* insert_element(value* v, value* element, value* index, std::string_view name = {});
    /// Lanes of a and b (numbered 0 to 2N-1, a first) picked by a constant mask of i32 lanes; a
    /// poison mask lane gives a poison lane. The result has as many lanes as the mask.
    instruction* shuffle_vector(value* a, value* b, value* mask, std::string_view name = {});

    // Memory.
    instruction* alloca_(const type* t, u64 align = 0, std::string_view name = {});
    instruction* load(const type* t, value* pointer, u64 align = 0, u16 flags = 0,
                      std::string_view name = {});
    instruction* store(value* v, value* pointer, u64 align = 0, u16 flags = 0);
    instruction* ptradd(value* pointer, value* offset, u16 flags = 0, std::string_view name = {});

    // Calls. The signature describes the call site; for variadic callees it lists every argument.
    instruction* call(const type* signature, value* callee, std::span<value* const> args,
                      u16 flags = 0, std::string_view name = {});
    instruction* call(function* callee, std::span<value* const> args, std::string_view name = {}) {
        return call(callee->signature(), callee, args, 0, name);
    }

    // Terminators.
    instruction* ret(value* v = nullptr);
    instruction* jmp(jump_to target);
    instruction* br(value* condition, jump_to if_true, jump_to if_false);
    instruction* switch_(value* v, jump_to default_target, std::span<const switch_case> cases);
    instruction* unreachable();

    /// Copies i (opcode, type, flags, predicate, auxiliary type, alignment and location) with
    /// its operands mapped by map_value and its branch targets by map_block.
    instruction* clone(const instruction& i, const std::function<value*(value*)>& map_value,
                       const std::function<basic_block*(basic_block*)>& map_block);
    instruction* trap();

private:
    instruction* insert(instruction* inst, std::string_view name);
    instruction* terminator(opcode op, value* leading, std::span<const value* const> leading_extra,
                            std::span<const jump_to> targets);

    module& module_;
    basic_block* block_ = nullptr;
    instruction* before_ = nullptr;
    source_location location_;
};

} // namespace alpine::lil
