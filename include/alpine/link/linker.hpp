#pragma once

#include "alpine/obj/archive.hpp"
#include "alpine/obj/elf.hpp"
#include "alpine/obj/object.hpp"

#include <expected>
#include <span>
#include <string>
#include <vector>

namespace alpine::link {

struct options {
    std::string entry = "_start";
    u64 base_address = 0x400000;
    /// Leave out the symbol table (and, for static executables, the section headers).
    bool strip = false;
    /// The dynamic linker that loads dynamic executables; empty for the machine's usual one
    /// (/lib64/ld-linux-x86-64.so.2 or /lib/ld-linux-aarch64.so.1).
    std::string interpreter{};
    /// DT_SONAME for shared libraries; left out when empty.
    std::string soname{};
};

/// The archive members that define symbols the objects need, read as objects. A member is
/// taken when it defines a symbol that is still undefined and not weak; the members it brings
/// in can pull in more, from any archive, until nothing changes (like GNU ld's --start-group).
[[nodiscard]] std::expected<std::vector<obj::object_file>, std::string>
select_archive_members(std::span<const obj::object_file> objects,
                       std::span<const obj::archive> archives);

/// Links relocatable objects, the members of archives they need, and shared libraries into an
/// x86-64 or AArch64 Linux ELF executable at opts.base_address, for the machine of the objects.
///
/// The executable is static unless a shared library provides a symbol, in which case it is a
/// dynamic executable: calls go through PLT entries, other references through a GOT, data the
/// code addresses directly is copied into the executable (copy relocations), and every
/// library that provides a symbol is recorded as needed, with the symbol versions it was
/// linked against. All bindings happen at load time (BIND_NOW).
[[nodiscard]] std::expected<std::vector<u8>, std::string>
link_executable(std::span<const obj::object_file> objects, const options& opts = {},
                std::span<const obj::archive> archives = {},
                std::span<const obj::shared_library> libraries = {});

/// Links position-independent objects into an x86-64 or AArch64 Linux ELF shared library. Every
/// global symbol the objects define is exported. Symbols that nothing defines are left for the
/// dynamic linker to find, as GNU ld does by default.
[[nodiscard]] std::expected<std::vector<u8>, std::string>
link_shared_library(std::span<const obj::object_file> objects, const options& opts = {},
                    std::span<const obj::archive> archives = {},
                    std::span<const obj::shared_library> libraries = {});

} // namespace alpine::link
