#pragma once

#include "alpine/lil/ir.hpp"
#include "alpine/link/linker.hpp"
#include "alpine/obj/object.hpp"

#include <expected>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace alpine::codegen {

enum class opt_level : u8 { o0, o1, o2, o3, os, oz };

struct options {
    /// O0 uses the fast register allocator; every other level uses linear scan.
    opt_level opt = opt_level::o0;
    /// safety=full: check every load and store against shadow memory, and send malloc, calloc,
    /// realloc and free to the runtime's checking heap (see instrument_memory). The executable
    /// then needs the memory runtime, which link_executable adds.
    bool check_memory = false;
};

/// Which vectors a backend keeps whole, for scalarize_vectors.
struct vector_rules {
    /// The backend's name, for error messages ("x86-64").
    std::string_view backend;
    /// Whether instruction selection keeps a value of vector type t in one register.
    std::function<bool(const lil::type*)> in_register;
    /// Whether the calling convention passes vector type t to and from functions.
    std::function<bool(const lil::type*)> passable;
    /// For a vector type t that passable rejects, the type the C calling convention passes it
    /// as (the same bytes, in the same registers or memory as a C compiler's vector of that
    /// size), or nullptr when C has no such vector. Optional.
    std::function<const lil::type*(const lil::type*)> c_type;
};

/// Rewrites every value of a vector type the backend does not keep in a register into one
/// scalar value per lane, and functions that pass or return vectors the calling convention
/// cannot pass to pass them as their C type instead (vector_rules::c_type), or, for internal
/// functions when there is none, as arrays of the lanes. Fails for vectors with no C type
/// passed to or from functions other modules can call. Returns the number of instructions
/// rewritten.
std::expected<usize, std::string> scalarize_vectors(lil::module& m, const vector_rules& rules);

/// Rewrites integers wider than 128 bits into 64-bit limbs, so that no instruction, argument
/// or block parameter has such a type: arithmetic, compares, shifts, casts and memory on the
/// limbs, with calls to the float runtime for division, wide multiplication and conversions
/// to and from floats. Functions take and return them as C does _BitInt (an array of i64 on
/// x86-64, of i128 on AArch64). Run after scalarize_vectors, so that no vector has such lanes.
/// Returns the number of instructions rewritten.
std::expected<usize, std::string> lower_wide_integers(lil::module& m);

/// Rewrites one element-wise instruction on vectors (arithmetic, a compare, a cast or a
/// select) into one scalar instruction per lane, between extractelement and insertelement,
/// for a backend with no instruction for it.
void scalarize_lanes(lil::module& m, lil::instruction& i);

/// Rewrites loads and stores of masks (vectors of i1, which memory holds one bit a lane, as
/// many bytes as it takes) into an integer load or store and one lane at a time, for a
/// backend whose registers hold masks with wider lanes. Returns the number rewritten.
usize legalize_mask_memory(lil::module& m);

/// Rewrites m for safety=full: a shadow-memory check before every load and store whose
/// address may be invalid, and calls to malloc, calloc, realloc and free sent to the memory
/// runtime (alpine_rt_malloc and so on). Returns the number of accesses checked.
usize instrument_memory(lil::module& m);

/// The memory runtime of safety=full, compiled: shadow memory, the checking heap, guard bytes
/// for stack slots and the globals of objects, and the error reports
/// (src/codegen/memory_runtime.lil).
[[nodiscard]] std::expected<obj::object_file, std::string>
memory_runtime(std::span<const obj::object_file> objects);

/// Turns the floating-point operations no instruction does into calls to the float runtime:
/// frem becomes alpine_rt_fmod (in f64, which is exact for every format), and f128 arithmetic,
/// compares and conversions become calls to the alpine_rt_f128_* functions on the bits as
/// i128, between bitcasts (vectors of f128 first go lane by lane). f128 values themselves stay,
/// for memory and calls. Conversions between floats and integers of 65 to 128 bits go through
/// the f128 runtime too. For x86-64, which has no half-precision instructions, f16 and bf16
/// arithmetic and compares become f32 ones, and their conversions calls (bf16 widens by a
/// shift). Returns the number of instructions rewritten. compile runs it.
usize lower_float_operations(lil::module& m);

/// The float runtime (src/codegen/float_runtime.lil), compiled for the objects' machine.
[[nodiscard]] std::expected<obj::object_file, std::string>
float_runtime(std::span<const obj::object_file> objects);

/// Whether objects call into the float runtime, so an executable made of them needs it.
[[nodiscard]] bool needs_float_runtime(std::span<const obj::object_file> objects);

/// Whether objects call into the memory runtime, so an executable made of them needs it.
[[nodiscard]] bool needs_memory_runtime(std::span<const obj::object_file> objects);

/// Compiles a verified LIL module to a relocatable object for the module's target. The backend
/// may first rewrite vector operations its target has no instructions for (see
/// x86::legalize_vectors).
[[nodiscard]] std::expected<obj::object_file, std::string> compile(lil::module& m,
                                                                   const options& opts = {});

/// Links objects into an executable for x86-64 or AArch64 Linux (by the objects' machine), adding
/// Alpine's startup runtime, which calls main_symbol and exits with its result. The executable is
/// static unless the shared libraries provide symbols it uses; when they provide glibc's
/// __libc_start_main, the runtime starts the C library through it. Objects compiled with
/// check_memory also get the memory runtime, which the startup code starts before anything else.
[[nodiscard]] std::expected<std::vector<u8>, std::string>
link_executable(std::span<const obj::object_file> objects, const link::options& opts = {},
                std::string_view main_symbol = "main", std::span<const obj::archive> archives = {},
                std::span<const obj::shared_library> libraries = {});

/// Links position-independent objects into a shared library for x86-64 or AArch64 Linux. Unlike
/// link_executable, it adds no runtime: when needs_float_runtime(objects), link float_runtime
/// in too. Objects compiled with check_memory cannot go into a shared library.
[[nodiscard]] std::expected<std::vector<u8>, std::string>
link_shared_library(std::span<const obj::object_file> objects, const link::options& opts = {},
                    std::span<const obj::archive> archives = {},
                    std::span<const obj::shared_library> libraries = {});

} // namespace alpine::codegen
