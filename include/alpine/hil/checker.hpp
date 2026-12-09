#pragma once

#include "alpine/hil/ast.hpp"
#include "alpine/support/diagnostics.hpp"

namespace alpine::hil {

/// Resolves names and types and checks every rule of HIL, filling in the checker fields of the
/// tree. Reports every error it finds; returns false if there were any.
[[nodiscard]] bool check(module& m, diagnostic_engine& diags);

} // namespace alpine::hil
