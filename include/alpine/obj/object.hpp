#pragma once

#include "alpine/support/common.hpp"

#include <string>
#include <vector>

namespace alpine::obj {

/// Relocation kinds, named by what they compute. Each object format maps these to its own codes.
enum class reloc_kind : u8 {
    abs64,   ///< S + A, 64 bits.
    abs32,   ///< S + A, zero-extended 32 bits.
    abs32s,  ///< S + A, sign-extended 32 bits.
    pc32,    ///< S + A - P, 32 bits.
    plt32,   ///< L + A - P: a call; resolved like pc32 when linking statically.
    gotpc32, ///< G + GOT + A - P: pc-relative address of the symbol's GOT entry.
};

struct relocation {
    u64 offset = 0; ///< Position in the section.
    u32 symbol = 0; ///< Index into object_file::symbols.
    reloc_kind kind = reloc_kind::abs64;
    i64 addend = 0;
};

enum class section_kind : u8 { text, rodata, data, bss, other };

struct section {
    std::string name;
    section_kind kind = section_kind::text;
    u64 align = 1;
    std::vector<u8> bytes; ///< Contents; empty for bss.
    u64 bss_size = 0;      ///< Size of a bss section.
    std::vector<relocation> relocs;

    [[nodiscard]] u64 size() const { return kind == section_kind::bss ? bss_size : bytes.size(); }
};

enum class symbol_binding : u8 { local, global, weak };
enum class symbol_type : u8 { none, function, object, section, file };

struct symbol {
    std::string name;
    symbol_binding binding = symbol_binding::local;
    symbol_type type = symbol_type::none;
    i32 section = -1; ///< Index into object_file::sections, or -1 when undefined.
    u64 value = 0;    ///< Offset within the section.
    u64 size = 0;
    bool common = false; ///< A tentative definition (C "common" symbol); value holds the alignment.

    [[nodiscard]] bool defined() const { return section >= 0 || common; }
};

/// A relocatable object in a format-neutral form: what codegen produces, what the ELF,
/// COFF and Mach-O readers and writers translate, and what the linker consumes.
struct object_file {
    std::string name;
    std::vector<section> sections;
    std::vector<symbol> symbols;

    u32 add_section(section s) {
        sections.push_back(std::move(s));
        return static_cast<u32>(sections.size() - 1);
    }
    u32 add_symbol(symbol s) {
        symbols.push_back(std::move(s));
        return static_cast<u32>(symbols.size() - 1);
    }
};

} // namespace alpine::obj
