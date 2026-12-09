#pragma once

#include <string>
#include <string_view>

namespace alpine::test {

/// A small FileCheck. Directives are read from comment lines of the check file:
///   CHECK: text       the text appears on a later line than the previous match
///   CHECK-NEXT: text  the text appears on the line right after the previous match
///   CHECK-NOT: text   the text does not appear between the previous and the next match
/// The prefix is "; " for LIL files. Returns an empty string on success, otherwise a report.
[[nodiscard]] std::string filecheck(std::string_view checks, std::string_view output,
                                    std::string_view comment_prefix = ";");

} // namespace alpine::test
