#pragma once

#include "alpine/mir/mir.hpp"
#include "alpine/obj/object.hpp"

#include <expected>
#include <optional>
#include <string>
#include <vector>

namespace alpine::aarch64 {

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

/// The N:immr:imms fields (13 bits, N at bit 12) that encode value as a logical immediate of
/// bits (32 or 64) bits, or nothing when it has no such encoding (0 and all ones never do).
[[nodiscard]] std::optional<u32> logical_immediate(u64 value, u32 bits);

/// Whether add and sub take value as an immediate: 0 to 4095, optionally shifted left by 12.
[[nodiscard]] bool arithmetic_immediate(i64 value);

/// Whether ldr and str of size bytes reach base + disp directly: a multiple of the size up to
/// 4095 times it, or -256 to 255.
[[nodiscard]] bool memory_offset(i64 disp, u8 size);

} // namespace alpine::aarch64
