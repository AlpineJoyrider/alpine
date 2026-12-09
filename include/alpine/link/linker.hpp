#pragma once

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

/// Links relocatable objects into a static x86-64 Linux ELF executable.
///
/// Every symbol must be defined by one of the objects; there is no dynamic linking yet.
/// GOT-relative references are resolved through a GOT the linker builds.
[[nodiscard]] std::expected<std::vector<u8>, std::string>
link_executable(std::span<const obj::object_file> objects, const options& opts = {});

} // namespace alpine::link
