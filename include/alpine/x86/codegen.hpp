#pragma once

#include "alpine/lil/ir.hpp"
#include "alpine/mir/mir.hpp"
#include "alpine/mir/regalloc.hpp"
#include "alpine/obj/object.hpp"

#include <expected>
#include <string>

namespace alpine::x86 {

/// What the backend optimizes for.
struct compile_options {
    /// O1 and up: linear-scan register allocation, peephole rewrites and block placement.
    bool optimize = false;
    /// Os and Oz: size over speed where the two disagree. Functions are not padded to 16
    /// bytes, and repeated instruction sequences move into shared outlined functions.
    bool size = false;
    /// O2 and up: also the machine scheduler (unless size is set).
    bool schedule = false;
    /// Oz: also where size costs speed, such as `div` instead of a multiplication by a
    /// magic constant and `push imm8; pop r` for small constants.
    bool min_size = false;
};

/// Whether t is a vector type the backend keeps in an xmm register: 128 bits of 8, 16, 32 or
/// 64-bit integers, f32, f64 or pointers, or a mask of 2, 4, 8 or 16 i1 lanes (each lane
/// 128/N bits wide, all ones or all zeros). With avx2, also 256 bits of those lanes (not
/// masks), in a ymm register.
[[nodiscard]] bool is_legal_vector(const lil::type* t, bool avx2 = false);

/// Whether instruction selection handles i directly. False for instructions on illegal vector
/// types, and for element-wise operations on legal vectors that SSE2 (or AVX2, for 256-bit
/// vectors) has no instruction for.
[[nodiscard]] bool selects_natively(const lil::instruction& i, bool avx2 = false);

/// Rewrites every value of a vector type that is not legal (see is_legal_vector) into one
/// scalar value per lane, and internal functions that pass or return such vectors, or 256-bit
/// ones, to pass arrays of the lanes instead. Fails for such vectors passed to or from
/// functions other modules can call. Runs before legalize_vectors; returns the number of
/// instructions rewritten.
std::expected<usize, std::string> scalarize_vectors(lil::module& m);

/// Rewrites element-wise operations on legal vectors that SSE2 cannot do (division, 64-bit
/// multiplication and ordering compares, shifts by varying amounts, most conversions) into one
/// scalar operation per lane between extractelement and insertelement; with AVX2 (the module's
/// CPU), also compares, selects by a mask and mask conversions on 256-bit vectors. Runs before
/// instruction selection; returns the number of instructions rewritten.
usize legalize_vectors(lil::module& m);

/// Lowers a verified LIL module to x86-64 machine IR with virtual registers, following the
/// SysV calling convention. With options.optimize, also the selection improvements of the
/// optimizing levels (floats in xmm registers, division by constants, bit tests).
///
/// Supported: integers up to 128 bits, pointers, every float format (f16 and bf16 in the low
/// bits of an xmm register, f128 whole in one), legal vectors (see is_legal_vector), structs,
/// arrays and unions by value, globals, memory, calls (direct, indirect and variadic) and all
/// control flow. Run lower_float_operations, scalarize_vectors, codegen::lower_wide_integers
/// and legalize_vectors first (compile does): frem and f128 arithmetic left as instructions,
/// illegal vectors and integers wider than 128 bits are reported as unsupported.
[[nodiscard]] std::expected<mir::module, std::string>
select_instructions(const lil::module& m, const compile_options& options = {});

/// The x86-64 registers, for the shared register allocators.
[[nodiscard]] const mir::register_target& registers();

/// The O0 register allocator: gives every virtual register a stack slot, and loads and
/// stores it around each instruction through the scratch registers r10 and r11.
[[nodiscard]] std::expected<void, std::string> allocate_registers_fast(mir::function& f);

/// The O1 register allocator: linear scan over live intervals. Values that do not fit in
/// registers are spilled to stack slots and accessed through r10 and r11.
[[nodiscard]] std::expected<void, std::string> allocate_registers_linear(mir::function& f);

/// Cleans up allocated machine code (O1 and up): small peephole rewrites, then block
/// placement that lets the common path fall through and drops unreachable blocks.
void optimize_machine_code(mir::function& f, const compile_options& options = {});

/// The machine scheduler (O2 and up, not for size), after register allocation: reorders the
/// instructions between calls and branches in each block so that loads and long-latency chains
/// start early, keeping every register, flags and memory dependence.
void schedule_machine_code(mir::function& f);

/// The machine outliner (Os and Oz), after frame lowering: instruction sequences repeated
/// across the module move into new local functions (`__alpine_outlined_N`) when that saves
/// bytes, and each copy becomes a call to it, or a jump when it ends in `ret`. Returns the
/// number of functions it created.
usize outline_machine_code(mir::module& m);

/// Assigns frame offsets, saves and restores the callee-saved registers the function uses, rewrites
/// frame references to rbp-relative memory, and inserts the prologue and epilogues.
void lower_frame(mir::function& f);

/// Encodes machine functions and data into a relocatable object.
/// Functions start at 16-byte boundaries unless options.size is set.
[[nodiscard]] std::expected<obj::object_file, std::string>
emit_object(const mir::module& m, std::string name, const compile_options& options = {});

/// The whole pipeline: vector legalization (which rewrites m), instruction selection, register
/// allocation (the fast O0 allocator, or linear scan when optimizing), machine-code
/// optimization, frame lowering, encoding.
[[nodiscard]] std::expected<obj::object_file, std::string>
compile(lil::module& m, const compile_options& options = {});

/// The startup code and system call wrappers that Linux executables need: _start, which calls
/// main_symbol and exits with its result, alpine_rt_write and alpine_rt_exit. With with_libc,
/// _start goes through glibc's __libc_start_main instead, so that the C library is set up and
/// exit() flushes its buffers. With memory_runtime, _start first calls alpine_rt_memory_init
/// (see codegen::memory_runtime). alpine_rt_mmap and alpine_rt_madvise wrap
/// the mmap and madvise system calls.
[[nodiscard]] obj::object_file linux_runtime(std::string_view main_symbol = "main",
                                             bool with_libc = false, bool memory_runtime = false);

} // namespace alpine::x86
