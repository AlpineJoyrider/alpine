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

/// The CPU code is generated for, as an x86-64 microarchitecture level: 1 is the baseline
/// (SSE2), 2 adds SSE4.2 and POPCNT, 3 adds AVX2, FMA and BMI2, and 4 adds AVX-512. Code
/// generation uses AVX2 from level 3 up; AVX-512 is not used.
struct cpu {
    u8 level = 1;

    /// "x86-64", "x86-64-v2", "x86-64-v3" or "x86-64-v4", or "native" for the host's level.
    [[nodiscard]] static std::optional<cpu> parse(std::string_view text);
    /// The level of the machine this runs on.
    [[nodiscard]] static cpu host();

    /// Whether AVX2 instructions (and 256-bit ymm registers) may be used.
    [[nodiscard]] bool avx2() const { return level >= 3; }
    /// The width of the widest vectors that fit a register: 128 bits, or 256 with AVX2.
    [[nodiscard]] u32 vector_bits() const { return avx2() ? 256 : 128; }
    [[nodiscard]] std::string to_string() const;

    bool operator==(const cpu&) const = default;
};

} // namespace alpine
