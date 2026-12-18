#pragma once

#include "alpine/context.hpp"
#include "alpine/hil/ast.hpp"
#include "alpine/lil/ir.hpp"
#include "alpine/support/diagnostics.hpp"

#include <memory>
#include <optional>

namespace alpine::hil {

/// How much checking the lowered code does at run time.
enum class safety : u8 {
    /// No checks beyond the ones every HIL operation has (division by zero, shift amounts):
    /// + - * wrap, and out-of-bounds indexes and null dereferences are not caught.
    none,
    /// Also traps on integer overflow of + - * (and unary -), on array and slice indexes and
    /// slice bounds out of range, and on dereferencing a null ?^T.
    checks,
    /// Also catches invalid memory accesses at run time: every load and store checks shadow
    /// memory, and the heap gets guard bytes and keeps freed memory poisoned. The HIL lowering
    /// is the same as for checks; the code generator adds the memory checks
    /// (codegen::options::check_memory).
    full,
};

struct lower_options {
    hil::safety safety = safety::none;
    /// The target to lower for, which decides the layout of va_list and how @va_arg reads it;
    /// the module's own target when unset.
    std::optional<triple> target;
};

/// Lowers a checked HIL module to LIL. hil::check must have succeeded on m.
///
/// Locals live in stack slots (alloca), which the optimizer promotes to SSA values later.
/// Structs and arrays are passed to and returned from Alpine functions by address: the caller
/// makes a copy for each argument and passes a result slot as a hidden first parameter.
[[nodiscard]] std::unique_ptr<lil::module> lower(const module& m, context& ctx,
                                                 const lower_options& options = {});

/// Parses, checks and lowers a HIL source buffer, then verifies the LIL. Returns null after
/// reporting errors.
[[nodiscard]] std::unique_ptr<lil::module> compile(context& ctx, const source_manager& sources,
                                                   u32 file, diagnostic_engine& diags,
                                                   const lower_options& options = {});

} // namespace alpine::hil
