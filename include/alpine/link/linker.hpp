#pragma once

#include "alpine/obj/archive.hpp"
#include "alpine/obj/object.hpp"

#include <expected>
#include <span>
#include <string>
#include <vector>

namespace alpine::link {

struct options {
    std::string entry = "_start";
    u64 base_address = 0x400000;
    /// Leave out the section headers and symbol table.
    bool strip = false;
};

/// The archive members that define symbols the objects need, read as objects. A member is
/// taken when it defines a symbol that is still undefined and not weak; the members it brings
/// in can pull in more, from any archive, until nothing changes (like GNU ld's --start-group).
[[nodiscard]] std::expected<std::vector<obj::object_file>, std::string>
select_archive_members(std::span<const obj::object_file> objects,
                       std::span<const obj::archive> archives);

/// Links relocatable objects, and the members of archives they need, into a static x86-64
/// Linux ELF executable.
///
/// Every symbol must be defined by one of the objects; there is no dynamic linking yet.
/// GOT-relative references are resolved through a GOT the linker builds.
[[nodiscard]] std::expected<std::vector<u8>, std::string>
link_executable(std::span<const obj::object_file> objects, const options& opts = {},
                std::span<const obj::archive> archives = {});

} // namespace alpine::link
