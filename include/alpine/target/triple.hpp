#pragma once

#include "alpine/support/common.hpp"

#include <optional>
#include <string>
#include <string_view>

// GNU dialects predefine "linux" as a macro, which would break the enumerator below.
#ifdef linux
#undef linux
#endif

namespace alpine {

enum class arch : u8 { x86_64, aarch64, riscv64 };
enum class operating_system : u8 { none, linux, macos, windows };
enum class environment : u8 { none, gnu, musl, msvc };
enum class object_format : u8 { elf, macho, coff };

/// Identifies a compilation target, written as "arch-os[-environment]", for example
/// "x86_64-linux-gnu", "aarch64-macos" or "x86_64-windows-msvc".
struct triple {
    alpine::arch arch = arch::x86_64;
    operating_system os = operating_system::linux;
    alpine::environment env = environment::none;

    [[nodiscard]] static std::optional<triple> parse(std::string_view text);
    /// The target this library was built for.
    [[nodiscard]] static triple host();

    [[nodiscard]] u32 pointer_bits() const { return 64; }
    [[nodiscard]] bool big_endian() const { return false; }
    [[nodiscard]] object_format default_object_format() const;
    [[nodiscard]] std::string to_string() const;

    bool operator==(const triple&) const = default;
};

} // namespace alpine
