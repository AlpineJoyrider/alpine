#include "alpine/obj/archive.hpp"

#include "alpine/obj/elf.hpp"

#include <algorithm>
#include <charconv>
#include <string_view>
#include <unordered_map>

namespace alpine::obj {

namespace {

constexpr std::string_view magic = "!<arch>\n";
constexpr usize header_size = 60;

std::unexpected<std::string> fail(std::string message) {
    return std::unexpected(std::move(message));
}

std::string_view field(std::span<const u8> bytes, usize offset, usize size) {
    std::string_view s(reinterpret_cast<const char*>(bytes.data()) + offset, size);
    while (!s.empty() && s.back() == ' ') {
        s.remove_suffix(1);
    }
    return s;
}

std::optional<u64> decimal(std::string_view s) {
    u64 value = 0;
    auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (error != std::errc() || end != s.data() + s.size() || s.empty()) {
        return std::nullopt;
    }
    return value;
}

u64 big_endian(std::span<const u8> bytes, usize offset, usize size) {
    u64 value = 0;
    for (usize i = 0; i < size; ++i) {
        value = value << 8 | bytes[offset + i];
    }
    return value;
}

/// The global symbols an ELF relocatable member defines, or none if it is not one.
std::vector<std::string> defined_symbols(const archive_member& m) {
    std::vector<std::string> names;
    auto object = read_elf_relocatable(m.bytes, m.name);
    if (!object) {
        return names;
    }
    for (const symbol& s : object->symbols) {
        if (s.binding != symbol_binding::local && s.defined() && !s.name.empty()) {
            names.push_back(s.name);
        }
    }
    return names;
}

void build_index(archive& a) {
    a.symbols.clear();
    for (u32 m = 0; m < a.members.size(); ++m) {
        for (std::string& name : defined_symbols(a.members[m])) {
            a.symbols.emplace_back(std::move(name), m);
        }
    }
}

} // namespace

bool is_archive(std::span<const u8> bytes) {
    return bytes.size() >= magic.size() &&
           std::equal(magic.begin(), magic.end(), reinterpret_cast<const char*>(bytes.data()));
}

std::expected<archive, std::string> read_archive(std::span<const u8> bytes, std::string name) {
    if (!is_archive(bytes)) {
        return fail(name + ": not an archive");
    }
    archive out;
    out.name = std::move(name);
    std::string_view long_names;
    std::vector<std::pair<std::string, u64>> index; // symbol, member header offset
    bool has_index = false;
    std::unordered_map<u64, u32> member_at; // header offset -> member
    usize pos = magic.size();
    while (pos < bytes.size()) {
        if (bytes[pos] == '\n') { // stray padding
            ++pos;
            continue;
        }
        if (pos + header_size > bytes.size()) {
            return fail(out.name + ": truncated member header");
        }
        if (bytes[pos + 58] != '`' || bytes[pos + 59] != '\n') {
            return fail(out.name + ": bad member header at offset " + std::to_string(pos));
        }
        std::string_view member_name = field(bytes, pos, 16);
        auto size = decimal(field(bytes, pos + 48, 10));
        usize data = pos + header_size;
        if (!size || *size > bytes.size() - data) {
            return fail(out.name + ": bad member size at offset " + std::to_string(pos));
        }
        std::span<const u8> contents = bytes.subspan(data, *size);
        usize header = pos;
        pos = data + *size + (*size & 1);

        if (member_name == "/" || member_name == "/SYM64/") {
            usize width = member_name == "/" ? 4 : 8;
            if (contents.size() < width) {
                return fail(out.name + ": truncated symbol index");
            }
            u64 count = big_endian(contents, 0, width);
            if (count > (contents.size() - width) / width) {
                return fail(out.name + ": truncated symbol index");
            }
            usize names = width + count * width;
            for (u64 i = 0; i < count; ++i) {
                u64 offset = big_endian(contents, width + i * width, width);
                usize end = names;
                while (end < contents.size() && contents[end] != 0) {
                    ++end;
                }
                if (end >= contents.size()) {
                    return fail(out.name + ": truncated symbol index");
                }
                index.emplace_back(
                    std::string(reinterpret_cast<const char*>(contents.data()) + names,
                                end - names),
                    offset);
                names = end + 1;
            }
            has_index = true;
            continue;
        }
        if (member_name == "//") {
            long_names = {reinterpret_cast<const char*>(contents.data()), contents.size()};
            continue;
        }
        if (member_name == "__.SYMDEF" || member_name == "__.SYMDEF SORTED") {
            continue; // a BSD index; rebuilt below
        }
        archive_member m;
        if (member_name.starts_with("#1/")) {
            // BSD: the name follows the header, and counts toward the size.
            auto length = decimal(member_name.substr(3));
            if (!length || *length > contents.size()) {
                return fail(out.name + ": bad BSD member name at offset " + std::to_string(header));
            }
            std::string_view n(reinterpret_cast<const char*>(contents.data()), *length);
            m.name = std::string(n.substr(0, n.find('\0')));
            if (m.name.starts_with("__.SYMDEF")) {
                continue;
            }
            contents = contents.subspan(*length);
        } else if (member_name.size() > 1 && member_name[0] == '/') {
            auto offset = decimal(member_name.substr(1));
            if (!offset || *offset >= long_names.size()) {
                return fail(out.name + ": bad long member name at offset " +
                            std::to_string(header));
            }
            std::string_view n = long_names.substr(*offset);
            m.name = std::string(n.substr(0, n.find_first_of("/\n")));
        } else {
            if (member_name.ends_with('/')) {
                member_name.remove_suffix(1);
            }
            m.name = std::string(member_name);
        }
        m.bytes.assign(contents.begin(), contents.end());
        member_at.emplace(header, static_cast<u32>(out.members.size()));
        out.members.push_back(std::move(m));
    }
    if (!has_index) {
        build_index(out);
        return out;
    }
    for (auto& [symbol, offset] : index) {
        auto it = member_at.find(offset);
        if (it == member_at.end()) {
            return fail(out.name + ": the symbol index points at offset " + std::to_string(offset) +
                        ", which is not a member");
        }
        out.symbols.emplace_back(std::move(symbol), it->second);
    }
    return out;
}

std::vector<u8> write_archive(std::span<const archive_member> members) {
    auto header = [](std::vector<u8>& out, std::string_view name, u64 size) {
        std::string h(header_size, ' ');
        auto put = [&](usize offset, std::string_view value) {
            std::copy(value.begin(), value.end(), h.begin() + static_cast<std::ptrdiff_t>(offset));
        };
        put(0, name);
        put(16, "0");   // modification time
        put(28, "0");   // owner
        put(34, "0");   // group
        put(40, "644"); // mode
        put(48, std::to_string(size));
        put(58, "`\n");
        out.insert(out.end(), h.begin(), h.end());
    };

    // Long names go in the "//" member, each ended by "/\n".
    std::string long_names;
    std::vector<std::string> names;
    for (const archive_member& m : members) {
        if (m.name.size() <= 15 && m.name.find('/') == std::string::npos) {
            names.push_back(m.name + "/");
        } else {
            names.push_back("/" + std::to_string(long_names.size()));
            long_names += m.name + "/\n";
        }
    }

    std::vector<std::vector<std::string>> symbols;
    usize symbol_count = 0;
    usize symbol_bytes = 0;
    for (const archive_member& m : members) {
        symbols.push_back(defined_symbols(m));
        symbol_count += symbols.back().size();
        for (const std::string& s : symbols.back()) {
            symbol_bytes += s.size() + 1;
        }
    }

    // Member offsets depend on the size of the index, which is known before it is written.
    u64 index_size = 4 + 4 * symbol_count + symbol_bytes;
    u64 offset = magic.size();
    if (symbol_count > 0) {
        offset += header_size + index_size + (index_size & 1);
    }
    if (!long_names.empty()) {
        offset += header_size + long_names.size() + (long_names.size() & 1);
    }
    std::vector<u64> member_offsets;
    for (const archive_member& m : members) {
        member_offsets.push_back(offset);
        offset += header_size + m.bytes.size() + (m.bytes.size() & 1);
    }

    std::vector<u8> out(magic.begin(), magic.end());
    auto pad = [&](u64 size) {
        if (size & 1) {
            out.push_back('\n');
        }
    };
    if (symbol_count > 0) {
        header(out, "/", index_size);
        auto be32 = [&](u64 v) {
            for (int shift = 24; shift >= 0; shift -= 8) {
                out.push_back(static_cast<u8>(v >> shift));
            }
        };
        be32(symbol_count);
        for (usize m = 0; m < members.size(); ++m) {
            for (usize s = 0; s < symbols[m].size(); ++s) {
                be32(member_offsets[m]);
            }
        }
        for (const auto& list : symbols) {
            for (const std::string& s : list) {
                out.insert(out.end(), s.begin(), s.end());
                out.push_back(0);
            }
        }
        pad(index_size);
    }
    if (!long_names.empty()) {
        header(out, "//", long_names.size());
        out.insert(out.end(), long_names.begin(), long_names.end());
        pad(long_names.size());
    }
    for (usize m = 0; m < members.size(); ++m) {
        header(out, names[m], members[m].bytes.size());
        out.insert(out.end(), members[m].bytes.begin(), members[m].bytes.end());
        pad(members[m].bytes.size());
    }
    return out;
}

} // namespace alpine::obj
