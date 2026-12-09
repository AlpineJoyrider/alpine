#pragma once

#include "alpine/lil/ir.hpp"

#include <span>

namespace alpine::opt {

/// Constant-folds instruction i as if its operands were `operands` (which may differ from its
/// own, as in SCCP). Returns a constant, or null when the result is not a known constant: an
/// operand is not constant, the operation is not folded yet (floats, memory, calls), or it
/// would be undefined behavior (division by zero or by poison, signed division overflow),
/// which is left for the program to reach.
///
/// Folds integer arithmetic (with the poison rules of nsw, nuw and exact), integer compares,
/// integer casts, select and freeze. Poison operands give poison, like the interpreter.
[[nodiscard]] lil::value* fold(const lil::instruction& i, std::span<lil::value* const> operands,
                               lil::module& m);

/// Folds i with its own operands.
[[nodiscard]] lil::value* fold(const lil::instruction& i, lil::module& m);

/// Whether v is a constant integer, null or poison (a value fold understands).
[[nodiscard]] bool is_foldable_constant(const lil::value* v);

} // namespace alpine::opt
