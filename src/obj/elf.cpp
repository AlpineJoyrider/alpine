#include "alpine/obj/elf.hpp"

#include <algorithm>
#include <optional>
#include <unordered_map>

namespace alpine::obj {

namespace {

std::unexpected<std::string> fail(std::string message) {
    return std::unexpected(std::move(message));
}

struct string_table {
    std::vector<u8> bytes{0};
    std::unordered_map<std::string, u32> offsets;

    u32 add(const std::string& s) {
        if (s.empty()) {
            return 0;
        }
        auto it = offsets.find(s);
        if (it != offsets.end()) {
            return it->second;
        }
        auto offset = static_cast<u32>(bytes.size());
        bytes.insert(bytes.end(), s.begin(), s.end());
        bytes.push_back(0);
        offsets.emplace(s, offset);
        return offset;
    }
};

u32 elf_reloc_type(arch a, reloc_kind kind) {
    if (a == arch::aarch64) {
        switch (kind) {
        case reloc_kind::abs64:
            return elf::r_aarch64_abs64;
        case reloc_kind::abs32:
            return elf::r_aarch64_abs32;
        case reloc_kind::pc32:
            return elf::r_aarch64_prel32;
        case reloc_kind::page21:
            return elf::r_aarch64_adr_prel_pg_hi21;
        case reloc_kind::lo12:
            return elf::r_aarch64_add_abs_lo12_nc;
        case reloc_kind::lo12_ldst8:
            return elf::r_aarch64_ldst8_abs_lo12_nc;
        case reloc_kind::lo12_ldst16:
            return elf::r_aarch64_ldst16_abs_lo12_nc;
        case reloc_kind::lo12_ldst32:
            return elf::r_aarch64_ldst32_abs_lo12_nc;
        case reloc_kind::lo12_ldst64:
            return elf::r_aarch64_ldst64_abs_lo12_nc;
        case reloc_kind::lo12_ldst128:
            return elf::r_aarch64_ldst128_abs_lo12_nc;
        case reloc_kind::got_page21:
            return elf::r_aarch64_adr_got_page;
        case reloc_kind::got_lo12:
            return elf::r_aarch64_ld64_got_lo12_nc;
        case reloc_kind::branch26:
            return elf::r_aarch64_jump26;
        case reloc_kind::call26:
            return elf::r_aarch64_call26;
        default:
            return 0;
        }
    }
    switch (kind) {
    case reloc_kind::abs64:
        return elf::r_x86_64_64;
    case reloc_kind::abs32:
        return elf::r_x86_64_32;
    case reloc_kind::abs32s:
        return elf::r_x86_64_32s;
    case reloc_kind::pc32:
        return elf::r_x86_64_pc32;
    case reloc_kind::plt32:
        return elf::r_x86_64_plt32;
    case reloc_kind::gotpc32:
        return elf::r_x86_64_rex_gotpcrelx;
    default:
        return 0;
    }
}

/// The relocation kind of an AArch64 ELF relocation type, if Alpine models it.
std::optional<reloc_kind> aarch64_reloc_kind(u32 type) {
    switch (type) {
    case elf::r_aarch64_abs64:
        return reloc_kind::abs64;
    case elf::r_aarch64_abs32:
        return reloc_kind::abs32;
    case elf::r_aarch64_prel32:
        return reloc_kind::pc32;
    case elf::r_aarch64_adr_prel_pg_hi21:
    case elf::r_aarch64_adr_prel_pg_hi21_nc:
        return reloc_kind::page21;
    case elf::r_aarch64_add_abs_lo12_nc:
        return reloc_kind::lo12;
    case elf::r_aarch64_ldst8_abs_lo12_nc:
        return reloc_kind::lo12_ldst8;
    case elf::r_aarch64_ldst16_abs_lo12_nc:
        return reloc_kind::lo12_ldst16;
    case elf::r_aarch64_ldst32_abs_lo12_nc:
        return reloc_kind::lo12_ldst32;
    case elf::r_aarch64_ldst64_abs_lo12_nc:
        return reloc_kind::lo12_ldst64;
    case elf::r_aarch64_ldst128_abs_lo12_nc:
        return reloc_kind::lo12_ldst128;
    case elf::r_aarch64_adr_got_page:
        return reloc_kind::got_page21;
    case elf::r_aarch64_ld64_got_lo12_nc:
        return reloc_kind::got_lo12;
    case elf::r_aarch64_jump26:
        return reloc_kind::branch26;
    case elf::r_aarch64_call26:
        return reloc_kind::call26;
    default:
        return std::nullopt;
    }
}

struct section_header {
    u32 name = 0;
    u32 type = 0;
    u64 flags = 0;
    u64 addr = 0;
    u64 offset = 0;
    u64 size = 0;
    u32 link = 0;
    u32 info = 0;
    u64 addralign = 1;
    u64 entsize = 0;
};

void write_section_header(byte_writer& w, const section_header& h) {
    w.u32_(h.name);
    w.u32_(h.type);
    w.u64_(h.flags);
    w.u64_(h.addr);
    w.u64_(h.offset);
    w.u64_(h.size);
    w.u32_(h.link);
    w.u32_(h.info);
    w.u64_(h.addralign);
    w.u64_(h.entsize);
}

u64 section_flags(section_kind kind) {
    switch (kind) {
    case section_kind::text:
        return elf::shf_alloc | elf::shf_execinstr;
    case section_kind::rodata:
        return elf::shf_alloc;
    case section_kind::data:
    case section_kind::bss:
        return elf::shf_alloc | elf::shf_write;
    case section_kind::other:
        return 0;
    }
    return 0;
}

class reader {
public:
    reader(std::span<const u8> bytes) : bytes_(bytes) {}

    bool in_range(u64 offset, u64 size) const {
        return offset <= bytes_.size() && size <= bytes_.size() - offset;
    }
    u64 read(u64 offset, usize size) const {
        u64 v = 0;
        for (usize n = 0; n < size; ++n) {
            v |= static_cast<u64>(bytes_[offset + n]) << (8 * n);
        }
        return v;
    }
    std::string string_at(u64 table_offset, u64 table_size, u64 index) const {
        std::string s;
        for (u64 i = index; i < table_size && bytes_[table_offset + i] != 0; ++i) {
            s.push_back(static_cast<char>(bytes_[table_offset + i]));
        }
        return s;
    }

private:
    std::span<const u8> bytes_;
};

} // namespace

std::vector<u8> write_elf_relocatable(const object_file& object) {
    // ELF requires local symbols first, so order them and remember the mapping.
    std::vector<u32> order;
    for (u32 i = 0; i < object.symbols.size(); ++i) {
        if (object.symbols[i].binding == symbol_binding::local) {
            order.push_back(i);
        }
    }
    auto first_global = static_cast<u32>(order.size() + 1);
    for (u32 i = 0; i < object.symbols.size(); ++i) {
        if (object.symbols[i].binding != symbol_binding::local) {
            order.push_back(i);
        }
    }
    std::vector<u32> elf_index(object.symbols.size());
    for (u32 n = 0; n < order.size(); ++n) {
        elf_index[order[n]] = n + 1;
    }

    // Section header indices: 0 null, then content sections, their relocations, then tables.
    string_table shstr;
    string_table strtab;
    std::vector<section_header> headers(1);
    std::vector<std::vector<u8>> contents(1);
    std::vector<u32> content_index(object.sections.size());
    for (usize s = 0; s < object.sections.size(); ++s) {
        const section& sec = object.sections[s];
        section_header h;
        h.name = shstr.add(sec.name);
        h.type = sec.kind == section_kind::bss ? elf::sht_nobits : elf::sht_progbits;
        h.flags = section_flags(sec.kind);
        h.size = sec.size();
        h.addralign = sec.align;
        content_index[s] = static_cast<u32>(headers.size());
        headers.push_back(h);
        contents.push_back(sec.kind == section_kind::bss ? std::vector<u8>{} : sec.bytes);
    }
    auto symtab_index = static_cast<u32>(
        headers.size() +
        std::ranges::count_if(object.sections, [](const section& s) { return !s.relocs.empty(); }));
    for (usize s = 0; s < object.sections.size(); ++s) {
        const section& sec = object.sections[s];
        if (sec.relocs.empty()) {
            continue;
        }
        byte_writer w;
        for (const relocation& r : sec.relocs) {
            w.u64_(r.offset);
            w.u64_((static_cast<u64>(elf_index[r.symbol]) << 32) |
                   elf_reloc_type(object.arch, r.kind));
            w.u64_(static_cast<u64>(r.addend));
        }
        section_header h;
        h.name = shstr.add(".rela" + sec.name);
        h.type = elf::sht_rela;
        h.flags = 0x40; // SHF_INFO_LINK
        h.size = w.bytes.size();
        h.link = symtab_index;
        h.info = content_index[s];
        h.addralign = 8;
        h.entsize = 24;
        headers.push_back(h);
        contents.push_back(std::move(w.bytes));
    }

    byte_writer symbols;
    symbols.pad_to(24); // null symbol
    for (u32 i : order) {
        const symbol& sym = object.symbols[i];
        u8 binding = sym.binding == symbol_binding::local    ? 0
                     : sym.binding == symbol_binding::global ? 1
                                                             : 2;
        u8 type = sym.type == symbol_type::function  ? 2
                  : sym.type == symbol_type::object  ? 1
                  : sym.type == symbol_type::section ? 3
                  : sym.type == symbol_type::file    ? 4
                                                     : 0;
        symbols.u32_(strtab.add(sym.name));
        symbols.u8_(static_cast<u8>((binding << 4) | type));
        symbols.u8_(0);
        u16 shndx = sym.common ? 0xfff2
                    : sym.section >= 0
                        ? static_cast<u16>(content_index[static_cast<usize>(sym.section)])
                        : 0;
        symbols.u16_(shndx);
        symbols.u64_(sym.value);
        symbols.u64_(sym.size);
    }
    section_header symtab_header;
    symtab_header.name = shstr.add(".symtab");
    symtab_header.type = elf::sht_symtab;
    symtab_header.size = symbols.bytes.size();
    symtab_header.link = symtab_index + 1;
    symtab_header.info = first_global;
    symtab_header.addralign = 8;
    symtab_header.entsize = 24;
    headers.push_back(symtab_header);
    contents.push_back(std::move(symbols.bytes));

    section_header strtab_header;
    strtab_header.name = shstr.add(".strtab");
    strtab_header.type = elf::sht_strtab;
    strtab_header.size = strtab.bytes.size();
    headers.push_back(strtab_header);
    contents.push_back(strtab.bytes);

    // An empty .note.GNU-stack marks the object as not needing an executable stack.
    section_header stack_note;
    stack_note.name = shstr.add(".note.GNU-stack");
    stack_note.type = elf::sht_progbits;
    headers.push_back(stack_note);
    contents.emplace_back();

    section_header shstrtab_header;
    shstrtab_header.name = shstr.add(".shstrtab");
    shstrtab_header.type = elf::sht_strtab;
    headers.push_back(shstrtab_header);
    shstrtab_header.size = shstr.bytes.size();
    headers.back().size = shstr.bytes.size();
    contents.push_back(shstr.bytes);

    byte_writer out;
    out.pad_to(64);
    for (usize s = 1; s < headers.size(); ++s) {
        out.align(std::max<u64>(headers[s].addralign, 1));
        headers[s].offset = out.bytes.size();
        out.bytes.insert(out.bytes.end(), contents[s].begin(), contents[s].end());
    }
    out.align(8);
    u64 section_headers_offset = out.bytes.size();
    for (const section_header& h : headers) {
        write_section_header(out, h);
    }

    // ELF header.
    const u8 ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    std::copy(std::begin(ident), std::end(ident), out.bytes.begin());
    out.patch(16, elf::et_rel, 2);
    out.patch(18, object.arch == arch::aarch64 ? elf::em_aarch64 : elf::em_x86_64, 2);
    out.patch(20, 1, 4);                      // version
    out.patch(40, section_headers_offset, 8); // e_shoff
    out.patch(52, 64, 2);                     // e_ehsize
    out.patch(58, 64, 2);                     // e_shentsize
    out.patch(60, headers.size(), 2);         // e_shnum
    out.patch(62, headers.size() - 1, 2);     // e_shstrndx
    return std::move(out.bytes);
}

std::expected<object_file, std::string> read_elf_relocatable(std::span<const u8> bytes,
                                                             std::string name) {
    reader r(bytes);
    if (bytes.size() < 64 || bytes[0] != 0x7f || bytes[1] != 'E' || bytes[2] != 'L' ||
        bytes[3] != 'F') {
        return fail(name + ": not an ELF file");
    }
    if (bytes[4] != 2 || bytes[5] != 1) {
        return fail(name + ": only 64-bit little-endian ELF is supported");
    }
    if (r.read(16, 2) != elf::et_rel) {
        return fail(name + ": not a relocatable object");
    }
    u64 machine = r.read(18, 2);
    if (machine != elf::em_x86_64 && machine != elf::em_aarch64) {
        return fail(name + ": not an x86-64 or AArch64 object");
    }
    bool aarch64 = machine == elf::em_aarch64;
    u64 shoff = r.read(40, 8);
    u64 shentsize = r.read(58, 2);
    u64 shnum = r.read(60, 2);
    if (shentsize != 64 || !r.in_range(shoff, shnum * 64)) {
        return fail(name + ": malformed section headers");
    }
    std::vector<section_header> headers(shnum);
    for (u64 s = 0; s < shnum; ++s) {
        u64 base = shoff + s * 64;
        section_header& h = headers[s];
        h.name = static_cast<u32>(r.read(base, 4));
        h.type = static_cast<u32>(r.read(base + 4, 4));
        h.flags = r.read(base + 8, 8);
        h.offset = r.read(base + 24, 8);
        h.size = r.read(base + 32, 8);
        h.link = static_cast<u32>(r.read(base + 40, 4));
        h.info = static_cast<u32>(r.read(base + 44, 4));
        h.addralign = r.read(base + 48, 8);
        h.entsize = r.read(base + 56, 8);
        if (h.type != elf::sht_nobits && !r.in_range(h.offset, h.size)) {
            return fail(name + ": section " + std::to_string(s) + " is out of range");
        }
    }
    u64 shstrndx = r.read(62, 2);
    if (shstrndx >= shnum) {
        return fail(name + ": malformed section name table");
    }
    const section_header& names = headers[shstrndx];

    object_file out;
    out.name = name;
    out.arch = aarch64 ? arch::aarch64 : arch::x86_64;
    std::vector<i32> section_map(shnum, -1);
    for (u64 s = 1; s < shnum; ++s) {
        const section_header& h = headers[s];
        if ((h.flags & elf::shf_alloc) == 0 ||
            (h.type != elf::sht_progbits && h.type != elf::sht_nobits && h.type != 14 &&
             h.type != 15 && h.type != 0x70000001)) {
            continue; // keep PROGBITS, NOBITS, INIT_ARRAY, FINI_ARRAY and X86_64_UNWIND
        }
        section sec;
        sec.name = r.string_at(names.offset, names.size, h.name);
        sec.align = std::max<u64>(h.addralign, 1);
        if (h.type == elf::sht_nobits) {
            sec.kind = section_kind::bss;
            sec.bss_size = h.size;
        } else {
            sec.kind = (h.flags & elf::shf_execinstr) != 0 ? section_kind::text
                       : (h.flags & elf::shf_write) != 0   ? section_kind::data
                                                           : section_kind::rodata;
            sec.bytes.assign(bytes.begin() + static_cast<std::ptrdiff_t>(h.offset),
                             bytes.begin() + static_cast<std::ptrdiff_t>(h.offset + h.size));
        }
        section_map[s] = static_cast<i32>(out.add_section(std::move(sec)));
    }

    std::vector<i64> symbol_map;
    for (u64 s = 1; s < shnum; ++s) {
        const section_header& h = headers[s];
        if (h.type != elf::sht_symtab) {
            continue;
        }
        if (h.entsize != 24 || h.link >= shnum) {
            return fail(name + ": malformed symbol table");
        }
        const section_header& strings = headers[h.link];
        u64 count = h.size / 24;
        symbol_map.assign(count, -1);
        for (u64 n = 1; n < count; ++n) {
            u64 base = h.offset + n * 24;
            symbol sym;
            sym.name = r.string_at(strings.offset, strings.size, r.read(base, 4));
            u8 info = static_cast<u8>(r.read(base + 4, 1));
            u16 shndx = static_cast<u16>(r.read(base + 6, 2));
            sym.value = r.read(base + 8, 8);
            sym.size = r.read(base + 16, 8);
            u8 binding = info >> 4;
            u8 type = info & 15;
            sym.binding = binding == 0   ? symbol_binding::local
                          : binding == 2 ? symbol_binding::weak
                                         : symbol_binding::global;
            sym.type = type == 2   ? symbol_type::function
                       : type == 1 ? symbol_type::object
                       : type == 3 ? symbol_type::section
                       : type == 4 ? symbol_type::file
                                   : symbol_type::none;
            if (type == 4) {
                continue; // file symbols carry no address
            }
            if (shndx == 0xfff2) {
                sym.common = true;
            } else if (shndx == 0xfff1) {
                return fail(name + ": absolute symbol '" + sym.name + "' is not supported");
            } else if (shndx != 0) {
                if (shndx >= shnum) {
                    return fail(name + ": symbol '" + sym.name + "' has a bad section index");
                }
                if (section_map[shndx] < 0) {
                    continue; // a symbol in a dropped section, such as debug info
                }
                sym.section = section_map[shndx];
                if (sym.type == symbol_type::section) {
                    sym.name = out.sections[static_cast<usize>(sym.section)].name;
                }
            }
            symbol_map[n] = out.add_symbol(std::move(sym));
        }
    }

    for (u64 s = 1; s < shnum; ++s) {
        const section_header& h = headers[s];
        if (h.type == 9) {
            return fail(name + ": REL relocations are not supported");
        }
        if (h.type != elf::sht_rela || h.info >= shnum || section_map[h.info] < 0) {
            continue;
        }
        section& target = out.sections[static_cast<usize>(section_map[h.info])];
        for (u64 n = 0; n < h.size / 24; ++n) {
            u64 base = h.offset + n * 24;
            relocation rel;
            rel.offset = r.read(base, 8);
            u64 info = r.read(base + 8, 8);
            rel.addend = static_cast<i64>(r.read(base + 16, 8));
            u64 sym = info >> 32;
            auto type = static_cast<u32>(info & 0xffffffff);
            if (type == 0) {
                continue;
            }
            if (aarch64) {
                std::optional<reloc_kind> kind = aarch64_reloc_kind(type);
                if (!kind) {
                    return fail(name + ": relocation type " + std::to_string(type) + " in " +
                                target.name + " is not supported");
                }
                rel.kind = *kind;
            } else {
                switch (type) {
                case elf::r_x86_64_64:
                    rel.kind = reloc_kind::abs64;
                    break;
                case elf::r_x86_64_pc32:
                    rel.kind = reloc_kind::pc32;
                    break;
                case elf::r_x86_64_plt32:
                    rel.kind = reloc_kind::plt32;
                    break;
                case elf::r_x86_64_32:
                    rel.kind = reloc_kind::abs32;
                    break;
                case elf::r_x86_64_32s:
                    rel.kind = reloc_kind::abs32s;
                    break;
                case elf::r_x86_64_gotpcrel:
                case elf::r_x86_64_gotpcrelx:
                case elf::r_x86_64_rex_gotpcrelx:
                    rel.kind = reloc_kind::gotpc32;
                    break;
                default:
                    return fail(name + ": relocation type " + std::to_string(type) + " in " +
                                target.name + " is not supported");
                }
            }
            if (sym >= symbol_map.size() || symbol_map[sym] < 0) {
                return fail(name + ": relocation in " + target.name +
                            " refers to a dropped symbol");
            }
            rel.symbol = static_cast<u32>(symbol_map[sym]);
            target.relocs.push_back(rel);
        }
    }
    return out;
}

u32 elf_hash(std::string_view name) {
    u32 h = 0;
    for (char c : name) {
        h = (h << 4) + static_cast<u8>(c);
        u32 g = h & 0xf0000000;
        if (g != 0) {
            h ^= g >> 24;
        }
        h &= ~g;
    }
    return h;
}

std::expected<shared_library, std::string> read_elf_shared(std::span<const u8> bytes,
                                                           std::string name) {
    reader r(bytes);
    if (bytes.size() < 64 || bytes[0] != 0x7f || bytes[1] != 'E' || bytes[2] != 'L' ||
        bytes[3] != 'F') {
        return fail(name + ": not an ELF file");
    }
    u64 machine = r.read(18, 2);
    if (bytes[4] != 2 || bytes[5] != 1 ||
        (machine != elf::em_x86_64 && machine != elf::em_aarch64)) {
        return fail(name + ": not a 64-bit x86-64 or AArch64 ELF file");
    }
    if (r.read(16, 2) != elf::et_dyn) {
        return fail(name + ": not a shared library");
    }
    u64 shoff = r.read(40, 8);
    u64 shnum = r.read(60, 2);
    if (r.read(58, 2) != 64 || !r.in_range(shoff, shnum * 64)) {
        return fail(name + ": malformed section headers");
    }
    struct header {
        u32 type;
        u64 offset;
        u64 size;
        u32 link;
        u32 info;
    };
    std::vector<header> headers(shnum);
    for (u64 s = 0; s < shnum; ++s) {
        u64 base = shoff + s * 64;
        headers[s] = {static_cast<u32>(r.read(base + 4, 4)), r.read(base + 24, 8),
                      r.read(base + 32, 8), static_cast<u32>(r.read(base + 40, 4)),
                      static_cast<u32>(r.read(base + 44, 4))};
        if (headers[s].type != elf::sht_nobits && !r.in_range(headers[s].offset, headers[s].size)) {
            return fail(name + ": section " + std::to_string(s) + " is outside the file");
        }
    }
    auto find = [&](u32 type) -> const header* {
        for (const header& h : headers) {
            if (h.type == type) {
                return &h;
            }
        }
        return nullptr;
    };
    const header* dynsym = find(elf::sht_dynsym);
    if (dynsym == nullptr || dynsym->link >= shnum) {
        return fail(name + ": no dynamic symbol table");
    }
    const header& dynstr = headers[dynsym->link];
    shared_library out;
    out.name = name;
    out.soname = name.substr(name.find_last_of('/') + 1);
    out.machine = machine == elf::em_aarch64 ? arch::aarch64 : arch::x86_64;
    if (const header* dynamic = find(elf::sht_dynamic)) {
        for (u64 at = 0; at + 16 <= dynamic->size; at += 16) {
            u64 tag = r.read(dynamic->offset + at, 8);
            if (tag == 0) {
                break;
            }
            if (tag == 14) { // DT_SONAME
                out.soname =
                    r.string_at(dynstr.offset, dynstr.size, r.read(dynamic->offset + at + 8, 8));
            }
        }
    }

    // Version definitions: index -> name.
    std::unordered_map<u32, std::string> versions;
    if (const header* verdef = find(elf::sht_gnu_verdef)) {
        u64 at = verdef->offset;
        for (u32 n = 0; n < verdef->info && r.in_range(at, 20); ++n) {
            u32 index = static_cast<u32>(r.read(at + 4, 2));
            u32 flags = static_cast<u32>(r.read(at + 2, 2));
            u64 aux = r.read(at + 12, 4);
            if ((flags & 1) == 0 && r.in_range(at + aux, 8)) { // not the file's base version
                versions[index] = r.string_at(dynstr.offset, dynstr.size, r.read(at + aux, 4));
            }
            u64 next = r.read(at + 16, 4);
            if (next == 0) {
                break;
            }
            at += next;
        }
    }
    const header* versym = find(elf::sht_gnu_versym);

    u64 count = dynsym->size / 24;
    for (u64 i = 1; i < count; ++i) {
        u64 base = dynsym->offset + i * 24;
        u8 info = static_cast<u8>(r.read(base + 4, 1));
        u8 bind = info >> 4;
        u8 type = info & 15;
        if (bind != 1 && bind != 2) {
            continue; // locals and GNU unique symbols
        }
        dynamic_symbol sym;
        sym.name = r.string_at(dynstr.offset, dynstr.size, r.read(base, 4));
        sym.binding = bind == 2 ? symbol_binding::weak : symbol_binding::global;
        sym.type = type == 2 || type == 10 ? symbol_type::function
                   : type == 1             ? symbol_type::object
                                           : symbol_type::none;
        sym.defined = r.read(base + 6, 2) != 0;
        sym.size = r.read(base + 16, 8);
        if (versym != nullptr && 2 * i + 2 <= versym->size) {
            u32 v = static_cast<u32>(r.read(versym->offset + 2 * i, 2));
            if ((v & 0x8000) != 0 && sym.defined) {
                continue; // a hidden, non-default version
            }
            auto it = versions.find(v & 0x7fff);
            if (it != versions.end() && sym.defined) {
                sym.version = it->second;
            }
        }
        if (type == 6) {
            continue; // thread-local symbols are not supported yet
        }
        out.symbols.push_back(std::move(sym));
    }
    return out;
}

} // namespace alpine::obj
