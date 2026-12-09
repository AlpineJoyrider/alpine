#pragma once

#include "alpine/hil/ast.hpp"
#include "alpine/support/diagnostics.hpp"

#include <memory>

namespace alpine::hil {

/// Parses a HIL source buffer. Returns null after reporting the first syntax error.
/// The result is not checked yet: run hil::check before lowering it.
[[nodiscard]] std::unique_ptr<module> parse(const source_manager& sources, u32 file,
                                            diagnostic_engine& diags,
                                            triple target = triple::host());

/// True for the names of built-in types: void, never, bool, iN, uN, usize, isize and the floats.
[[nodiscard]] bool is_primitive_type_name(std::string_view name);

/// True for words that cannot be used as names.
[[nodiscard]] bool is_keyword(std::string_view name);

} // namespace alpine::hil
