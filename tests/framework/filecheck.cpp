#include "filecheck.hpp"

#include <vector>

namespace alpine::test {

namespace {

using usize = std::size_t;

enum class directive_kind { check, next, not_ };

struct directive {
    directive_kind kind;
    std::string text;
    usize line;
};

std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
        usize end = text.find('\n');
        lines.push_back(text.substr(0, end));
        if (end == std::string_view::npos) {
            break;
        }
        text.remove_prefix(end + 1);
    }
    return lines;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

} // namespace

std::string filecheck(std::string_view checks, std::string_view output,
                      std::string_view comment_prefix) {
    std::vector<directive> directives;
    std::vector<std::string_view> check_lines = split_lines(checks);
    for (usize n = 0; n < check_lines.size(); ++n) {
        std::string_view line = trim(check_lines[n]);
        if (!line.starts_with(comment_prefix)) {
            continue;
        }
        line = trim(line.substr(comment_prefix.size()));
        static constexpr std::pair<std::string_view, directive_kind> prefixes[] = {
            {"CHECK-NEXT:", directive_kind::next},
            {"CHECK-NOT:", directive_kind::not_},
            {"CHECK:", directive_kind::check},
        };
        for (const auto& [prefix, kind] : prefixes) {
            if (line.starts_with(prefix)) {
                directives.push_back({kind, std::string(trim(line.substr(prefix.size()))), n + 1});
                break;
            }
        }
    }

    std::vector<std::string_view> lines = split_lines(output);
    usize cursor = 0; // first line a CHECK may match
    bool matched_any = false;
    std::vector<const directive*> pending_not;
    for (const directive& d : directives) {
        if (d.kind == directive_kind::not_) {
            pending_not.push_back(&d);
            continue;
        }
        usize found = lines.size();
        if (d.kind == directive_kind::next) {
            if (!matched_any) {
                return "check line " + std::to_string(d.line) +
                       ": CHECK-NEXT without a previous match";
            }
            if (cursor < lines.size() && lines[cursor].find(d.text) != std::string_view::npos) {
                found = cursor;
            } else {
                return "check line " + std::to_string(d.line) +
                       ": expected on the next line: " + d.text + "\n  next line is: " +
                       (cursor < lines.size() ? std::string(lines[cursor])
                                              : std::string("<end of output>"));
            }
        } else {
            for (usize n = cursor; n < lines.size(); ++n) {
                if (lines[n].find(d.text) != std::string_view::npos) {
                    found = n;
                    break;
                }
            }
            if (found == lines.size()) {
                return "check line " + std::to_string(d.line) + ": not found: " + d.text;
            }
        }
        for (const directive* n : pending_not) {
            for (usize l = cursor; l < found; ++l) {
                if (lines[l].find(n->text) != std::string_view::npos) {
                    return "check line " + std::to_string(n->line) +
                           ": found excluded text: " + n->text;
                }
            }
        }
        pending_not.clear();
        cursor = found + 1;
        matched_any = true;
    }
    for (const directive* n : pending_not) {
        for (usize l = cursor; l < lines.size(); ++l) {
            if (lines[l].find(n->text) != std::string_view::npos) {
                return "check line " + std::to_string(n->line) +
                       ": found excluded text: " + n->text;
            }
        }
    }
    return {};
}

} // namespace alpine::test
