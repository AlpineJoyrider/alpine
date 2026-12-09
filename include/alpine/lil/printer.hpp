#pragma once

#include "alpine/lil/ir.hpp"

#include <string>

namespace alpine::lil {

/// Prints a module in LIL text form. parse(print(m)) reproduces m, and printing that
/// again gives identical text.
[[nodiscard]] std::string print(const module& m);
void print(const module& m, std::string& out);
/// Prints one function, numbering unnamed values the same way the module printer does.
[[nodiscard]] std::string print(const function& f);

/// True when text can be written after a sigil without quotes.
[[nodiscard]] bool is_plain_identifier(std::string_view text);

} // namespace alpine::lil
