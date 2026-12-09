#pragma once

#include "alpine/lil/ir.hpp"
#include "alpine/mir/mir.hpp"
#include "alpine/obj/object.hpp"

#include <expected>
#include <string>

namespace alpine::x86 {

/// Lowers a verified LIL module to x86-64 machine IR with virtual registers, using the fast
/// O0 strategy: every value lives in its own virtual register, and nothing is optimized.
///
/// Supported for now: integers up to 64 bits, pointers, memory, calls (SysV ABI) and all
/// control flow. Floats, vectors and wider integers are reported as unsupported.
[[nodiscard]] std::expected<mir::module, std::string> select_instructions(const lil::module& m);

/// The O0 register allocator: gives every virtual register a stack slot, and loads and
/// stores it around each instruction through the scratch registers r10 and r11.
[[nodiscard]] std::expected<void, std::string> allocate_registers_fast(mir::function& f);

/// The O1 register allocator: linear scan over live intervals. Values that do not fit in
/// registers are spilled to stack slots and accessed through r10 and r11.
[[nodiscard]] std::expected<void, std::string> allocate_registers_linear(mir::function& f);

/// Cleans up allocated machine code (O1 and up): small peephole rewrites, then block
/// placement that lets the common path fall through and drops unreachable blocks.
void optimize_machine_code(mir::function& f);

/// Assigns frame offsets, saves and restores the callee-saved registers the function uses, rewrites
/// frame references to rbp-relative memory, and inserts the prologue and epilogues.
void lower_frame(mir::function& f);

/// Encodes machine functions and data into a relocatable object.
[[nodiscard]] std::expected<obj::object_file, std::string> emit_object(const mir::module& m,
                                                                       std::string name);

/// The whole pipeline: instruction selection, register allocation (the fast O0 allocator, or
/// linear scan when optimize is set), frame lowering, encoding.
[[nodiscard]] std::expected<obj::object_file, std::string> compile(const lil::module& m,
                                                                   bool optimize = false);

/// The startup code and system call wrappers that Linux executables need: _start, which calls
/// main_symbol and exits with its result, alpine_rt_write and alpine_rt_exit. With with_libc,
/// _start goes through glibc's __libc_start_main instead, so that the C library is set up and
/// exit() flushes its buffers.
[[nodiscard]] obj::object_file linux_runtime(std::string_view main_symbol = "main",
                                             bool with_libc = false);

} // namespace alpine::x86
