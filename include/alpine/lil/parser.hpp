#pragma once

#include "alpine/lil/ir.hpp"
#include "alpine/support/diagnostics.hpp"

#include <memory>

namespace alpine::lil {

/// Parses LIL text from a buffer in sources. Returns null and reports to diags on error.
/// The parser checks syntax, names and operand types; run the verifier for everything else.
[[nodiscard]] std::unique_ptr<module> parse(alpine::context& ctx, const source_manager& sources,
                                            u32 file, diagnostic_engine& diags);

} // namespace alpine::lil
