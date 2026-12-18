#pragma once

#include "alpine/mir/mir.hpp"

#include <expected>
#include <span>
#include <string>

namespace alpine::mir {

/// What the register allocators need to know about a target's registers and instructions.
/// Each backend describes itself with one of these; the allocators are shared.
class register_target {
public:
    register_target() = default;
    register_target(const register_target&) = default;
    register_target& operator=(const register_target&) = default;
    virtual ~register_target() = default;

    /// The registers linear scan may assign to virtual registers of a class, caller-saved
    /// first (they cost nothing to use), then callee-saved.
    [[nodiscard]] virtual std::span<const reg> allocatable(u8 reg_class) const = 0;
    /// Two registers of a class, never allocated, that hold values from stack slots around
    /// the instruction that uses them.
    [[nodiscard]] virtual std::span<const reg> scratch(u8 reg_class) const = 0;
    /// Whether a function that uses r must save and restore it.
    [[nodiscard]] virtual bool callee_saved(reg r) const = 0;
    /// Physical registers that instructions name but allocation leaves alone, such as the
    /// stack and frame pointers.
    [[nodiscard]] virtual bool reserved(reg r) const = 0;
    /// Whether control never continues after i to the next instruction (jumps, returns, traps).
    [[nodiscard]] virtual bool ends_block(const instr& i) const = 0;
    /// Whether i copies one register to another of the same class, so that the two prefer
    /// the same register.
    [[nodiscard]] virtual bool is_copy(const function& f, const instr& i) const = 0;
    /// Whether a copy (is_copy) whose two registers ended up equal does nothing and can go.
    [[nodiscard]] virtual bool removable_copy(const instr& i) const = 0;
    /// An instruction that loads the physical register r (of a virtual register of reg_class
    /// whose stack slot is slot and size bytes wide) from that slot, or stores it there.
    [[nodiscard]] virtual instr load(reg r, const operand& slot, u8 size, u8 reg_class) const = 0;
    [[nodiscard]] virtual instr store(reg r, const operand& slot, u8 size,
                                      u8 reg_class) const = 0;
    /// Whether a virtual register an instruction only writes may share a scratch register with
    /// one it reads. True for three-address targets (each instruction reads all its operands
    /// before it writes its result), where two scratch registers then always suffice.
    [[nodiscard]] virtual bool defs_share_scratch() const { return false; }
};

/// The O0 register allocator: gives every virtual register a stack slot, and loads and
/// stores it around each instruction through the target's scratch registers.
[[nodiscard]] std::expected<void, std::string> allocate_registers_fast(function& f,
                                                                       const register_target& t);

/// The O1 register allocator: linear scan over live intervals. Values that do not fit in
/// registers are spilled to stack slots and accessed through the scratch registers. Records
/// the callee-saved registers it used in f.saved_registers().
[[nodiscard]] std::expected<void, std::string> allocate_registers_linear(function& f,
                                                                         const register_target& t);

} // namespace alpine::mir
