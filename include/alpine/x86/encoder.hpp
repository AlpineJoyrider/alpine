#pragma once

#include "alpine/mir/mir.hpp"
#include "alpine/obj/object.hpp"

#include <expected>
#include <string>
#include <vector>

namespace alpine::x86 {

/// Machine code for one function. Relocation symbols are indices into the mir::module's
/// symbol table.
struct encoded_function {
    std::vector<u8> code;
    std::vector<obj::relocation> relocs;
};

/// Encodes a function whose registers are all physical and whose frame objects are lowered.
[[nodiscard]] std::expected<encoded_function, std::string> encode(const mir::function& f);

/// Encodes a single instruction; branches to blocks are not allowed.
[[nodiscard]] std::expected<encoded_function, std::string> encode(const mir::instr& i);

} // namespace alpine::x86
