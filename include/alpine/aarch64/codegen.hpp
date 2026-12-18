#pragma once

#include "alpine/lil/ir.hpp"
#include "alpine/mir/mir.hpp"
#include "alpine/mir/regalloc.hpp"
#include "alpine/obj/object.hpp"

#include <expected>
#include <string>
#include <string_view>

namespace alpine::aarch64 {

/// What the backend optimizes for.
struct compile_options {
    /// O1 and up: linear-scan register allocation instead of a stack slot for every value.
    bool optimize = false;
    /// Os and Oz: functions are not padded to 16 bytes.
    bool size = false;
};

/// The AArch64 registers, for the shared register allocators. x0 to x14 and v0 to v7 and
/// v16 to v29 are caller-saved; x19 to x28 and v8 to v15 (their low 64 bits) are
/// callee-saved. x16 and x17 (v30 and v31) are the scratch registers for values in stack
/// slots, x15 is frame lowering's, and x18 (the platform register), the frame pointer x29,
/// the link register x30, sp and the zero register are never allocated.
[[nodiscard]] const mir::register_target& registers();

/// Rewrites the module for the backend: every vector becomes one scalar per lane (see
/// codegen::scalarize_vectors), as the backend does not use SIMD registers for vectors yet.
/// Internal functions that pass vectors pass arrays instead; for functions other modules can
/// call it is an error.
std::expected<usize, std::string> scalarize_vectors(lil::module& m);

/// Lowers a verified LIL module (whose vectors are scalarized) to AArch64 machine IR with
/// virtual registers, following the AAPCS64 calling convention as Linux uses it.
///
/// Supported: integers up to 128 bits, pointers, f32 and f64, structs and arrays by value,
/// globals, memory, calls (direct, indirect and variadic) and all control flow. f16, bf16,
/// f128, frem, vectors and integers wider than 128 bits are reported as unsupported.
[[nodiscard]] std::expected<mir::module, std::string>
select_instructions(const lil::module& m, const compile_options& options = {});

/// Lets blocks fall through to the next one, then assigns frame offsets, saves and restores
/// the callee-saved registers the function uses, rewrites frame references to sp-relative
/// memory, and inserts the prologue and epilogues.
void lower_frame(mir::function& f);

/// Encodes machine functions and data into a relocatable AArch64 object.
[[nodiscard]] std::expected<obj::object_file, std::string>
emit_object(const mir::module& m, std::string name, const compile_options& options = {});

/// The whole pipeline: vector scalarization (which rewrites m), instruction selection,
/// register allocation (the fast O0 allocator, or linear scan when optimizing), frame
/// lowering, encoding.
[[nodiscard]] std::expected<obj::object_file, std::string>
compile(lil::module& m, const compile_options& options = {});

/// The startup code and system call wrappers that Linux executables need: _start, which calls
/// main_symbol and exits with its result, alpine_rt_write, alpine_rt_exit, alpine_rt_mmap and
/// alpine_rt_madvise. With memory_runtime, _start first calls alpine_rt_memory_init.
[[nodiscard]] obj::object_file linux_runtime(std::string_view main_symbol = "main",
                                             bool memory_runtime = false);

} // namespace alpine::aarch64
