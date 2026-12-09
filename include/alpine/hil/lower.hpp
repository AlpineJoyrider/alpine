#pragma once

#include "alpine/context.hpp"
#include "alpine/hil/ast.hpp"
#include "alpine/lil/ir.hpp"
#include "alpine/support/diagnostics.hpp"

#include <memory>

namespace alpine::hil {

/// Lowers a checked HIL module to LIL. hil::check must have succeeded on m.
///
/// Locals live in stack slots (alloca), which the optimizer promotes to SSA values later.
/// Structs and arrays are passed to and returned from Alpine functions by address: the caller
/// makes a copy for each argument and passes a result slot as a hidden first parameter.
[[nodiscard]] std::unique_ptr<lil::module> lower(const module& m, context& ctx);

/// Parses, checks and lowers a HIL source buffer, then verifies the LIL. Returns null after
/// reporting errors.
[[nodiscard]] std::unique_ptr<lil::module> compile(context& ctx, const source_manager& sources,
                                                   u32 file, diagnostic_engine& diags);

} // namespace alpine::hil
