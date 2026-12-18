#pragma once

#include "alpine/support/common.hpp"
#include "alpine/target/triple.hpp"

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

    // AArch64: fields of 32-bit instructions. Page(x) is x with its low 12 bits cleared.
    page21,       ///< Page(S + A) - Page(P), in an adrp.
    lo12,         ///< (S + A) & 0xfff, in an add immediate.
    lo12_ldst8,   ///< (S + A) & 0xfff, in a 1-byte load or store offset.
    lo12_ldst16,  ///< The same, scaled down by 2, in a 2-byte load or store.
    lo12_ldst32,  ///< ... by 4, in a 4-byte load or store.
    lo12_ldst64,  ///< ... by 8, in an 8-byte load or store.
    lo12_ldst128, ///< ... by 16, in a 16-byte load or store.
    got_page21,   ///< Page(G + GOT) - Page(P): the page of the symbol's GOT entry, in an adrp.
    got_lo12,     ///< (G + GOT) & 0xfff, scaled down by 8, in the ldr that reads the entry.
    branch26,     ///< (S + A - P) / 4, in a b: a jump within 128 MiB.
    call26,       ///< (S + A - P) / 4, in a bl: a call within 128 MiB.
};

/// Whether a relocation kind patches an AArch64 instruction (instead of storing bytes).
[[nodiscard]] constexpr bool is_aarch64_reloc(reloc_kind k) {
    return k >= reloc_kind::page21;
}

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
    alpine::arch arch = arch::x86_64; ///< The machine the code is for.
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
