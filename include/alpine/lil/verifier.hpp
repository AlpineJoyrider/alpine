#pragma once

#include "alpine/lil/ir.hpp"
#include "alpine/support/diagnostics.hpp"

namespace alpine::lil {

/// Checks every structural, type and SSA rule of LIL. Reports each problem to diags and
/// returns true when the module is valid.
bool verify(const module& m, diagnostic_engine& diags);
bool verify(const function& f, diagnostic_engine& diags);

} // namespace alpine::lil
