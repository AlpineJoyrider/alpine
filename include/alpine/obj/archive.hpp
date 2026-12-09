#pragma once

#include "alpine/support/common.hpp"

#include <expected>
#include <span>
#include <string>
#include <vector>

namespace alpine::obj {

/// One file inside a static archive.
struct archive_member {
    std::string name;
    std::vector<u8> bytes;
};

/// A static archive (`.a`): member files plus an index of the global symbols they define.
struct archive {
    std::string name;
    std::vector<archive_member> members;
    /// Symbol name and the index of the member that defines it, in archive order.
    std::vector<std::pair<std::string, u32>> symbols;
};

/// Whether bytes start with the `!<arch>` magic.
[[nodiscard]] bool is_archive(std::span<const u8> bytes);

/// Reads a System V / GNU archive, as written by GNU ar, llvm-ar and Alpine, or a BSD archive
/// as written on macOS. When the archive has no symbol index, one is built by reading each
/// ELF member.
[[nodiscard]] std::expected<archive, std::string> read_archive(std::span<const u8> bytes,
                                                               std::string name);

/// Writes a GNU-format archive with a symbol index of the global symbols that the ELF
/// members define. The output is deterministic: timestamps, owners and modes are fixed.
[[nodiscard]] std::vector<u8> write_archive(std::span<const archive_member> members);

} // namespace alpine::obj
