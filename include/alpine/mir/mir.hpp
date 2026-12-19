#pragma once

#include "alpine/support/common.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace alpine::mir {

/// A register: 0 is "none", 1 to 255 are physical registers of the target, and values from
/// first_virtual up are virtual registers that register allocation replaces.
using reg = u32;
inline constexpr reg no_reg = 0;
inline constexpr reg first_virtual = 1024;
[[nodiscard]] inline bool is_virtual(reg r) {
    return r >= first_virtual;
}
[[nodiscard]] inline bool is_physical(reg r) {
    return r != no_reg && r < first_virtual;
}

/// A memory reference: [base + index * scale + disp], optionally relative to a symbol
/// (the instruction pointer form) or to a frame object of the function.
struct memory {
    reg base = no_reg;
    reg index = no_reg;
    u8 scale = 1;
    i32 disp = 0;
    i32 symbol = -1;  ///< Module symbol index for a pc-relative reference, or -1.
    i32 frame = -1;   ///< Frame object index, resolved during frame lowering, or -1.
    bool got = false; ///< Refers to the symbol's GOT entry instead of the symbol.
};

enum class operand_kind : u8 { reg_ref, imm, mem, block, symbol };

/// One operand. size is the access width in bytes for registers, memory and immediates.
struct operand {
    operand_kind kind = operand_kind::imm;
    u8 size = 8;
    bool def = false; ///< The instruction writes this register.
    bool use = true;  ///< The instruction reads this register.
    reg r = no_reg;
    i64 imm = 0; ///< Immediate value, block index or symbol index.
    memory mem;

    static operand use_reg(reg r, u8 size) {
        return {operand_kind::reg_ref, size, false, true, r, 0, {}};
    }
    static operand def_reg(reg r, u8 size) {
        return {operand_kind::reg_ref, size, true, false, r, 0, {}};
    }
    /// A register that is read and then written, as in x86 two-address arithmetic.
    static operand use_def_reg(reg r, u8 size) {
        return {operand_kind::reg_ref, size, true, true, r, 0, {}};
    }
    static operand immediate(i64 v, u8 size) {
        return {operand_kind::imm, size, false, false, no_reg, v, {}};
    }
    static operand mem_ref(const memory& m, u8 size) {
        return {operand_kind::mem, size, false, false, no_reg, 0, m};
    }
    static operand block_ref(u32 block) {
        return {operand_kind::block, 0, false, false, no_reg, block, {}};
    }
    static operand symbol_ref(u32 symbol) {
        return {operand_kind::symbol, 0, false, false, no_reg, symbol, {}};
    }
};

/// A target instruction. The meaning of op and cond belongs to the target.
struct instr {
    u16 op = 0;
    u8 cond = 0; ///< Condition code for conditional instructions.
    std::vector<operand> ops;
    /// Physical registers the instruction reads or writes without naming them, such as the
    /// argument and return registers of a call.
    std::vector<reg> implicit_uses;
    std::vector<reg> implicit_defs;
};

struct block {
    std::string name;
    std::vector<instr> instrs;
};

struct frame_object {
    u64 size = 0;
    u64 align = 1;
    i64 offset = 0; ///< Assigned by frame lowering, relative to the frame pointer.
};

class function {
public:
    explicit function(std::string name) : name_(std::move(name)) {}

    [[nodiscard]] const std::string& name() const { return name_; }
    [[nodiscard]] std::vector<block>& blocks() { return blocks_; }
    [[nodiscard]] const std::vector<block>& blocks() const { return blocks_; }
    u32 add_block(std::string name) {
        blocks_.push_back({std::move(name), {}});
        return static_cast<u32>(blocks_.size() - 1);
    }

    /// A new virtual register of a register class: 0 for the target's general-purpose
    /// registers, other values as the target defines them.
    reg new_vreg(u8 size, u8 reg_class = 0) {
        vreg_sizes_.push_back(size);
        vreg_classes_.push_back(reg_class);
        return first_virtual + static_cast<reg>(vreg_sizes_.size() - 1);
    }
    [[nodiscard]] usize vreg_count() const { return vreg_sizes_.size(); }
    [[nodiscard]] u8 vreg_size(reg r) const { return vreg_sizes_[r - first_virtual]; }
    [[nodiscard]] u8 vreg_class(reg r) const { return vreg_classes_[r - first_virtual]; }

    i32 add_frame_object(u64 size, u64 align) {
        frames_.push_back({size, align, 0});
        return static_cast<i32>(frames_.size() - 1);
    }
    [[nodiscard]] std::vector<frame_object>& frame_objects() { return frames_; }
    [[nodiscard]] const std::vector<frame_object>& frame_objects() const { return frames_; }

    /// Bytes reserved at the bottom of the frame for arguments passed on the stack.
    [[nodiscard]] u64 outgoing_args_size() const { return outgoing_args_; }
    void reserve_outgoing_args(u64 bytes) { outgoing_args_ = std::max(outgoing_args_, bytes); }
    /// The alignment the stack pointer needs at calls: 16, or more when outgoing arguments
    /// need it (32-byte vectors passed on the stack), which frame lowering then realigns to.
    [[nodiscard]] u64 stack_alignment() const { return stack_alignment_; }
    void require_stack_alignment(u64 a) { stack_alignment_ = std::max(stack_alignment_, a); }

    /// Callee-saved registers the function uses, which frame lowering saves and restores.
    [[nodiscard]] const std::vector<reg>& saved_registers() const { return saved_; }
    void set_saved_registers(std::vector<reg> r) { saved_ = std::move(r); }

    [[nodiscard]] bool is_global() const { return global_; }
    void set_global(bool g) { global_ = g; }

private:
    std::string name_;
    std::vector<block> blocks_;
    std::vector<u8> vreg_sizes_;
    std::vector<u8> vreg_classes_;
    std::vector<frame_object> frames_;
    u64 outgoing_args_ = 0;
    u64 stack_alignment_ = 16;
    std::vector<reg> saved_;
    bool global_ = true;
};

/// A data object placed in a data section.
struct data_object {
    /// relro: read-only after relocation (.data.rel.ro), for constants that hold pointers.
    enum class kind : u8 { data, rodata, relro, bss };
    std::string name;
    data_object::kind section = kind::data;
    bool global = false;
    u64 align = 1;
    u64 size = 0;
    std::vector<u8> bytes; ///< Contents; empty for bss.
    struct fixup {
        u64 offset;
        u32 symbol;
        i64 addend;
    };
    std::vector<fixup> pointers; ///< 64-bit absolute addresses stored in the contents.
};

/// Machine code for one module, before encoding.
class module {
public:
    /// Returns the index of a symbol name, adding it if new.
    u32 symbol(std::string_view name);
    [[nodiscard]] const std::vector<std::string>& symbols() const { return symbols_; }
    /// The index of an existing symbol.
    [[nodiscard]] u32 symbol_index(std::string_view name) const {
        return symbol_index_.at(std::string(name));
    }

    std::vector<std::unique_ptr<function>> functions;
    std::vector<data_object> data;

private:
    std::vector<std::string> symbols_;
    std::unordered_map<std::string, u32> symbol_index_;
};

} // namespace alpine::mir
