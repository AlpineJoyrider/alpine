#pragma once

#include "alpine/support/common.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace alpine {

/// A position in a source buffer. File id 0 means "no location".
struct source_location {
    u32 file = 0;
    u32 offset = 0;

    [[nodiscard]] bool valid() const { return file != 0; }
};

struct line_column {
    u32 line = 0;   ///< 1-based.
    u32 column = 0; ///< 1-based, in bytes.
};

/// Owns source buffers and maps offsets to lines and columns.
class source_manager {
public:
    /// Adds a buffer and returns its file id.
    u32 add_buffer(std::string name, std::string text);

    [[nodiscard]] std::string_view name(u32 file) const;
    [[nodiscard]] std::string_view text(u32 file) const;
    [[nodiscard]] line_column position(source_location location) const;
    /// The full text of the line containing location, without the line break.
    [[nodiscard]] std::string_view line_text(source_location location) const;

private:
    struct buffer {
        std::string name;
        std::string text;
        std::vector<u32> line_starts;
    };

    [[nodiscard]] const buffer& get(u32 file) const;

    std::vector<std::unique_ptr<buffer>> buffers_;
};

} // namespace alpine
