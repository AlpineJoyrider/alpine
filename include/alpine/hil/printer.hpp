#pragma once

#include "alpine/hil/ast.hpp"

#include <string>

namespace alpine::hil {

/// Prints a HIL module in the canonical layout: four-space indentation, braces around every
/// statement body, and parentheses only where precedence needs them. Comments are not kept.
/// Parsing the output gives back the same tree.
[[nodiscard]] std::string print(const module& m);

} // namespace alpine::hil
