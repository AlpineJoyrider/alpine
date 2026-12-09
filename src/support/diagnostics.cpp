#include "alpine/support/diagnostics.hpp"

namespace alpine {

namespace {

const char* severity_name(severity level) {
    switch (level) {
    case severity::note:
        return "note";
    case severity::warning:
        return "warning";
    case severity::error:
        return "error";
    }
    ALPINE_UNREACHABLE("bad severity");
}

} // namespace

void diagnostic_engine::report(diagnostic d) {
    if (d.level == severity::error) {
        ++error_count_;
    }
    diagnostics_.push_back(std::move(d));
}

void diagnostic_engine::error(source_location location, std::string message) {
    report({severity::error, location, std::move(message), {}});
}

void diagnostic_engine::warning(source_location location, std::string message) {
    report({severity::warning, location, std::move(message), {}});
}

void diagnostic_engine::clear() {
    diagnostics_.clear();
    error_count_ = 0;
}

std::string diagnostic_engine::render(const diagnostic& d) const {
    std::string out;
    bool located = d.location.valid() && sources_ != nullptr;
    if (located) {
        line_column pos = sources_->position(d.location);
        out += sources_->name(d.location.file);
        out += ':' + std::to_string(pos.line) + ':' + std::to_string(pos.column) + ": ";
    }
    out += severity_name(d.level);
    out += ": ";
    out += d.message;
    out += '\n';
    if (located) {
        line_column pos = sources_->position(d.location);
        std::string_view line = sources_->line_text(d.location);
        out += "    ";
        out += line;
        out += "\n    ";
        for (u32 i = 1; i < pos.column && i - 1 < line.size(); ++i) {
            out += line[i - 1] == '\t' ? '\t' : ' ';
        }
        out += "^\n";
    }
    for (const diagnostic& note : d.notes) {
        out += render(note);
    }
    return out;
}

std::string diagnostic_engine::render() const {
    std::string out;
    for (const diagnostic& d : diagnostics_) {
        out += render(d);
    }
    return out;
}

} // namespace alpine
