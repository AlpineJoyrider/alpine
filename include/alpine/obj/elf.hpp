#pragma once

#include "alpine/obj/object.hpp"

#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace alpine::obj {

/// Writes an ELF64 little-endian relocatable object (ET_REL) for x86-64 or AArch64.
[[nodiscard]] std::vector<u8> write_elf_relocatable(const object_file& object);

/// Reads an ELF64 little-endian x86-64 or AArch64 relocatable object, such as one produced
/// by Alpine, GCC or Clang. Only allocated sections are kept; debug and note sections are dropped.
[[nodiscard]] std::expected<object_file, std::string>
read_elf_relocatable(std::span<const u8> bytes, std::string name);

/// A symbol that a shared library defines or needs.
struct dynamic_symbol {
    std::string name;
    symbol_binding binding = symbol_binding::global;
    symbol_type type = symbol_type::none;
    bool defined = false;
    u64 size = 0;
    std::string version; ///< The version that defines it by default, or empty if unversioned.
};

/// What the linker needs from a shared library: its name and its dynamic symbols.
struct shared_library {
    std::string name;   ///< The path it was read from.
    std::string soname; ///< DT_SONAME, or the file name when it has none.
    arch machine = arch::x86_64;
    std::vector<dynamic_symbol> symbols;
};

/// Reads the dynamic symbol table of an ELF64 x86-64 or AArch64 shared library (ET_DYN). Symbols
/// defined only under hidden (non-default) versions are left out.
[[nodiscard]] std::expected<shared_library, std::string> read_elf_shared(std::span<const u8> bytes,
                                                                         std::string name);

/// The SysV ELF hash of a name, as used by DT_HASH tables and symbol versioning.
[[nodiscard]] u32 elf_hash(std::string_view name);

/// ELF constants shared by the reader, the writer and the linker.
namespace elf {
inline constexpr u16 et_rel = 1;
inline constexpr u16 et_exec = 2;
inline constexpr u16 et_dyn = 3;
inline constexpr u16 em_x86_64 = 62;
inline constexpr u16 em_aarch64 = 183;
inline constexpr u32 sht_progbits = 1;
inline constexpr u32 sht_symtab = 2;
inline constexpr u32 sht_strtab = 3;
inline constexpr u32 sht_rela = 4;
inline constexpr u32 sht_hash = 5;
inline constexpr u32 sht_dynamic = 6;
inline constexpr u32 sht_nobits = 8;
inline constexpr u32 sht_dynsym = 11;
inline constexpr u32 sht_gnu_verdef = 0x6ffffffd;
inline constexpr u32 sht_gnu_verneed = 0x6ffffffe;
inline constexpr u32 sht_gnu_versym = 0x6fffffff;
inline constexpr u64 shf_write = 1;
inline constexpr u64 shf_alloc = 2;
inline constexpr u64 shf_execinstr = 4;
inline constexpr u32 pt_load = 1;
inline constexpr u32 pt_dynamic = 2;
inline constexpr u32 pt_interp = 3;
inline constexpr u32 pt_phdr = 6;
inline constexpr u32 pt_gnu_stack = 0x6474e551;
inline constexpr u32 pf_x = 1;
inline constexpr u32 pf_w = 2;
inline constexpr u32 pf_r = 4;
inline constexpr u32 r_x86_64_64 = 1;
inline constexpr u32 r_x86_64_pc32 = 2;
inline constexpr u32 r_x86_64_plt32 = 4;
inline constexpr u32 r_x86_64_gotpcrel = 9;
inline constexpr u32 r_x86_64_32 = 10;
inline constexpr u32 r_x86_64_32s = 11;
inline constexpr u32 r_x86_64_copy = 5;
inline constexpr u32 r_x86_64_glob_dat = 6;
inline constexpr u32 r_x86_64_relative = 8;
inline constexpr u32 r_x86_64_gotpcrelx = 41;
inline constexpr u32 r_x86_64_rex_gotpcrelx = 42;
inline constexpr u32 r_aarch64_abs64 = 257;
inline constexpr u32 r_aarch64_copy = 1024;
inline constexpr u32 r_aarch64_glob_dat = 1025;
inline constexpr u32 r_aarch64_jump_slot = 1026;
inline constexpr u32 r_aarch64_relative = 1027;
inline constexpr u32 r_aarch64_abs32 = 258;
inline constexpr u32 r_aarch64_prel32 = 261;
inline constexpr u32 r_aarch64_adr_prel_pg_hi21 = 275;
inline constexpr u32 r_aarch64_adr_prel_pg_hi21_nc = 276;
inline constexpr u32 r_aarch64_add_abs_lo12_nc = 277;
inline constexpr u32 r_aarch64_ldst8_abs_lo12_nc = 278;
inline constexpr u32 r_aarch64_jump26 = 282;
inline constexpr u32 r_aarch64_call26 = 283;
inline constexpr u32 r_aarch64_ldst16_abs_lo12_nc = 284;
inline constexpr u32 r_aarch64_ldst32_abs_lo12_nc = 285;
inline constexpr u32 r_aarch64_ldst64_abs_lo12_nc = 286;
inline constexpr u32 r_aarch64_ldst128_abs_lo12_nc = 299;
inline constexpr u32 r_aarch64_adr_got_page = 311;
inline constexpr u32 r_aarch64_ld64_got_lo12_nc = 312;
} // namespace elf

/// Little-endian byte writing helpers used by the object writers and the linker.
struct byte_writer {
    std::vector<u8> bytes;

    void u8_(u8 v) { bytes.push_back(v); }
    void u16_(u16 v) { put(v, 2); }
    void u32_(u32 v) { put(v, 4); }
    void u64_(u64 v) { put(v, 8); }
    void put(u64 v, usize size) {
        for (usize n = 0; n < size; ++n) {
            bytes.push_back(static_cast<u8>(v >> (8 * n)));
        }
    }
    void pad_to(usize size) { bytes.resize(std::max(bytes.size(), size), 0); }
    void align(usize alignment) {
        while (bytes.size() % alignment != 0) {
            bytes.push_back(0);
        }
    }
    void patch(usize offset, u64 v, usize size) {
        for (usize n = 0; n < size; ++n) {
            bytes[offset + n] = static_cast<u8>(v >> (8 * n));
        }
    }
};

} // namespace alpine::obj
