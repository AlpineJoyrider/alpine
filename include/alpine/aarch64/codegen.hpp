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
/// callee-saved. Vectors (vec_class) get only the caller-saved v registers, since a call may
/// change the high 64 bits of v8 to v15. x16 and x17 (v30 and v31) are the scratch registers for
/// values in stack slots, x15 is frame lowering's, and x18 (the platform register), the frame
/// pointer x29, the link register x30, sp and the zero register are never allocated.
[[nodiscard]] const mir::register_target& registers();

/// Bits per lane of a legal vector in a q register: the element's width, or 128/N for a mask
/// of N lanes (each all ones or all zeros).
[[nodiscard]] u32 lane_bits(const lil::type* t);

/// Whether t is a vector the backend keeps in one q register: 128 bits of 8 to 64-bit integer
/// lanes, f32 or f64 lanes, or pointers, and masks of 2, 4, 8 or 16 lanes.
[[nodiscard]] bool is_legal_vector(const lil::type* t);

/// Rewrites the module for the backend: every vector that is not legal (is_legal_vector)
/// becomes one scalar per lane (see codegen::scalarize_vectors). Internal functions that pass
/// such vectors pass arrays instead; for functions other modules can call it is an error.
std::expected<usize, std::string> scalarize_vectors(lil::module& m);

/// Rewrites operations on legal vectors that Advanced SIMD has no instruction for (division,
/// remainders, 64-bit multiplication, conversions that change the lane width) into one scalar
/// operation per lane, and loads and stores of masks, which memory holds one bit a lane, into
/// integer ones. Runs after scalarize_vectors. Returns the number of instructions rewritten.
usize legalize_vectors(lil::module& m);

/// Lowers a verified LIL module (whose vectors are legalized) to AArch64 machine IR with
/// virtual registers, following the AAPCS64 calling convention as Linux uses it.
///
/// Supported: integers up to 128 bits, pointers, f16, bf16, f32 and f64, f128 values (in q
/// registers; their arithmetic is calls, see codegen::lower_float_operations), legal vectors
/// (in q registers, with Advanced SIMD), structs and arrays by value, globals, memory, calls
/// (direct, indirect and variadic) and all control flow. frem and f128 arithmetic left as
/// instructions, and integers wider than 128 bits, are reported as unsupported.
[[nodiscard]] std::expected<mir::module, std::string>
select_instructions(const lil::module& m, const compile_options& options = {});

/// Machine code clean-up after register allocation (O1 and up): compare-and-branch and
/// test-bit-and-branch instead of a compare and b.cond, store-to-load forwarding, one shared
/// epilogue for size (Os and Oz), and block placement (see src/aarch64/peephole.cpp).
void optimize_machine_code(mir::function& f, const compile_options& options = {});

/// Whether f needs a stack frame: it has frame objects or outgoing stack arguments, saves
/// callee-saved registers, calls, or refers to the frame pointer or link register (as for
/// stack arguments). Without one, an optimized function has no prologue or epilogue.
[[nodiscard]] bool needs_frame(const mir::function& f);

/// Lets blocks fall through to the next one, then assigns frame offsets, saves and restores
/// the callee-saved registers the function uses (two at a time with stp and ldp), rewrites
/// frame references to sp-relative memory, and inserts the prologue and epilogues. When
/// optimizing, a function that needs no frame (needs_frame) gets neither.
void lower_frame(mir::function& f, const compile_options& options = {});

/// The machine outliner (Os and Oz), after frame lowering: instruction sequences repeated
/// across the module move into new local functions (`__alpine_outlined_N`) when that saves
/// bytes, each copy becoming a bl (or, for a sequence that ends in ret, a b). Returns the
/// number of functions made.
usize outline_machine_code(mir::module& m);

/// Encodes machine functions and data into a relocatable AArch64 object.
[[nodiscard]] std::expected<obj::object_file, std::string>
emit_object(const mir::module& m, std::string name, const compile_options& options = {});

/// The whole pipeline: vector scalarization and legalization (which rewrite m), instruction
/// selection, register allocation (the fast O0 allocator, or linear scan when optimizing),
/// the machine code clean-up when optimizing, frame lowering, the outliner for size,
/// encoding.
[[nodiscard]] std::expected<obj::object_file, std::string>
compile(lil::module& m, const compile_options& options = {});

/// The startup code and system call wrappers that Linux executables need: _start, which calls
/// main_symbol and exits with its result, alpine_rt_write, alpine_rt_exit, alpine_rt_mmap and
/// alpine_rt_madvise. With with_libc, _start goes through glibc's __libc_start_main instead, so
/// that the C library is set up and exit() flushes its buffers. With memory_runtime, _start
/// first calls alpine_rt_memory_init.
[[nodiscard]] obj::object_file linux_runtime(std::string_view main_symbol = "main",
                                             bool with_libc = false, bool memory_runtime = false);

} // namespace alpine::aarch64
