#pragma once

#include "alpine/support/source.hpp"

#include <string>
#include <vector>

namespace alpine {

enum class severity : u8 { note, warning, error };

struct diagnostic {
    severity level = severity::error;
    source_location location;
    std::string message;
    std::vector<diagnostic> notes;
};

/// Collects diagnostics. Nothing is printed until the caller asks for it.
class diagnostic_engine {
public:
    explicit diagnostic_engine(const source_manager* sources = nullptr) : sources_(sources) {}

    void report(diagnostic d);
    void error(source_location location, std::string message);
    void warning(source_location location, std::string message);

    [[nodiscard]] bool has_errors() const { return error_count_ != 0; }
    [[nodiscard]] usize error_count() const { return error_count_; }
    [[nodiscard]] const std::vector<diagnostic>& all() const { return diagnostics_; }
    [[nodiscard]] const source_manager* sources() const { return sources_; }
    void clear();

    /// Renders every diagnostic as "file:line:column: error: message", followed by the
    /// source line and a caret when a location is known.
    [[nodiscard]] std::string render() const;
    [[nodiscard]] std::string render(const diagnostic& d) const;

private:
    const source_manager* sources_;
    std::vector<diagnostic> diagnostics_;
    usize error_count_ = 0;
};

} // namespace alpine
