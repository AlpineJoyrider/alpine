#include "alpine/support/source.hpp"

#include <algorithm>

namespace alpine {

u32 source_manager::add_buffer(std::string name, std::string text) {
    auto entry = std::make_unique<buffer>();
    entry->name = std::move(name);
    entry->text = std::move(text);
    entry->line_starts.push_back(0);
    for (u32 i = 0; i < entry->text.size(); ++i) {
        if (entry->text[i] == '\n') {
            entry->line_starts.push_back(i + 1);
        }
    }
    buffers_.push_back(std::move(entry));
    return static_cast<u32>(buffers_.size());
}

const source_manager::buffer& source_manager::get(u32 file) const {
    ALPINE_ASSERT(file >= 1 && file <= buffers_.size());
    return *buffers_[file - 1];
}

std::string_view source_manager::name(u32 file) const {
    return get(file).name;
}
std::string_view source_manager::text(u32 file) const {
    return get(file).text;
}

line_column source_manager::position(source_location location) const {
    const buffer& b = get(location.file);
    auto it = std::ranges::upper_bound(b.line_starts, location.offset);
    auto line = static_cast<u32>(it - b.line_starts.begin());
    u32 column = location.offset - b.line_starts[line - 1] + 1;
    return {line, column};
}

std::string_view source_manager::line_text(source_location location) const {
    const buffer& b = get(location.file);
    line_column pos = position(location);
    u32 start = b.line_starts[pos.line - 1];
    usize end = b.text.find('\n', start);
    if (end == std::string::npos) {
        end = b.text.size();
    }
    std::string_view line(b.text.data() + start, end - start);
    if (!line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }
    return line;
}

} // namespace alpine
