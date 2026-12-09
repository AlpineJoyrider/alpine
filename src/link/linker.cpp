#include "alpine/link/linker.hpp"

#include "alpine/obj/elf.hpp"

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace alpine::link {

namespace {

std::unexpected<std::string> fail(std::string message) {
    return std::unexpected(std::move(message));
}

u64 align_to(u64 value, u64 align) {
    return (value + align - 1) / align * align;
}

constexpr u64 page_size = 0x1000;

/// Where a symbol of an input object ends up.
struct symbol_ref {
    u32 object;
    u32 symbol;
};

enum segment_index : u8 { text_segment, rodata_segment, data_segment };

struct placed_section {
    u32 object;
    u32 section;
    segment_index segment;
    u64 offset; ///< Within the segment's contents.
};

struct segment {
    std::vector<u8> bytes;
    u64 bss_size = 0;
    u64 align = 16;
    u64 address = 0;
    u64 file_offset = 0;
};

} // namespace

std::expected<std::vector<obj::object_file>, std::string>
select_archive_members(std::span<const obj::object_file> objects,
                       std::span<const obj::archive> archives) {
    std::unordered_set<std::string> defined;
    std::vector<std::string> wanted;
    auto add = [&](const obj::object_file& object) {
        for (const obj::symbol& sym : object.symbols) {
            if (sym.binding != obj::symbol_binding::local && sym.defined()) {
                defined.insert(sym.name);
            }
        }
        for (const obj::symbol& sym : object.symbols) {
            if (sym.binding == obj::symbol_binding::global && !sym.defined() && !sym.name.empty() &&
                !defined.contains(sym.name)) {
                wanted.push_back(sym.name);
            }
        }
    };
    for (const obj::object_file& object : objects) {
        add(object);
    }
    // The first archive, and the first member in it, that defines each symbol.
    std::unordered_map<std::string_view, std::pair<u32, u32>> providers;
    for (u32 a = 0; a < archives.size(); ++a) {
        for (const auto& [name, member] : archives[a].symbols) {
            providers.try_emplace(name, a, member);
        }
    }
    std::set<std::pair<u32, u32>> loaded;
    std::vector<obj::object_file> out;
    while (!wanted.empty()) {
        std::string name = std::move(wanted.back());
        wanted.pop_back();
        if (defined.contains(name)) {
            continue;
        }
        auto it = providers.find(name);
        if (it == providers.end() || !loaded.insert(it->second).second) {
            continue; // reported as undefined by the link, if something uses it
        }
        const obj::archive& a = archives[it->second.first];
        const obj::archive_member& m = a.members[it->second.second];
        auto object = obj::read_elf_relocatable(m.bytes, a.name + "(" + m.name + ")");
        if (!object) {
            return std::unexpected(object.error());
        }
        add(*object);
        out.push_back(std::move(*object));
    }
    return out;
}

std::expected<std::vector<u8>, std::string>
link_executable(std::span<const obj::object_file> inputs, const options& opts,
                std::span<const obj::archive> archives) {
    auto members = select_archive_members(inputs, archives);
    if (!members) {
        return std::unexpected(members.error());
    }
    std::vector<obj::object_file> all_objects;
    std::span<const obj::object_file> objects = inputs;
    if (!members->empty()) {
        all_objects.assign(inputs.begin(), inputs.end());
        std::move(members->begin(), members->end(), std::back_inserter(all_objects));
        objects = all_objects;
    }
    // 1. Resolve global symbols.
    std::unordered_map<std::string, symbol_ref> globals;
    for (u32 o = 0; o < objects.size(); ++o) {
        const obj::object_file& object = objects[o];
        for (u32 s = 0; s < object.symbols.size(); ++s) {
            const obj::symbol& sym = object.symbols[s];
            if (sym.binding == obj::symbol_binding::local || !sym.defined()) {
                continue;
            }
            auto [it, inserted] = globals.try_emplace(sym.name, symbol_ref{o, s});
            if (inserted) {
                continue;
            }
            const obj::symbol& existing = objects[it->second.object].symbols[it->second.symbol];
            bool existing_weak = existing.binding == obj::symbol_binding::weak || existing.common;
            bool this_weak = sym.binding == obj::symbol_binding::weak || sym.common;
            if (!existing_weak && !this_weak) {
                return fail("duplicate symbol '" + sym.name + "' in " +
                            objects[it->second.object].name + " and " + object.name);
            }
            if (existing_weak && !this_weak) {
                it->second = {o, s};
            }
        }
    }
    for (const obj::object_file& object : objects) {
        for (const obj::symbol& sym : object.symbols) {
            if (!sym.defined() && sym.binding != obj::symbol_binding::local && !sym.name.empty() &&
                !globals.contains(sym.name) && sym.binding != obj::symbol_binding::weak) {
                bool referenced = false;
                for (const obj::section& sec : object.sections) {
                    for (const obj::relocation& rel : sec.relocs) {
                        referenced = referenced || object.symbols[rel.symbol].name == sym.name;
                    }
                }
                if (referenced) {
                    return fail("undefined symbol '" + sym.name + "', referenced from " +
                                object.name);
                }
            }
        }
    }
    if (!globals.contains(opts.entry)) {
        return fail("the entry symbol '" + opts.entry + "' is not defined");
    }

    // 2. Lay out sections in three segments: text, read-only data, and writable data then bss.
    segment segments[3];
    std::vector<placed_section> placed;
    std::map<std::pair<u32, u32>, usize> placement;
    for (int pass = 0; pass < 2; ++pass) { // bss goes after all initialized data
        for (u32 o = 0; o < objects.size(); ++o) {
            for (u32 s = 0; s < objects[o].sections.size(); ++s) {
                const obj::section& sec = objects[o].sections[s];
                bool is_bss = sec.kind == obj::section_kind::bss;
                if (is_bss != (pass == 1) || sec.kind == obj::section_kind::other) {
                    continue;
                }
                segment_index index = sec.kind == obj::section_kind::text     ? text_segment
                                      : sec.kind == obj::section_kind::rodata ? rodata_segment
                                                                              : data_segment;
                segment& seg = segments[index];
                seg.align = std::max(seg.align, sec.align);
                u64 offset = 0;
                if (is_bss) {
                    u64 end = align_to(seg.bytes.size() + seg.bss_size, sec.align);
                    offset = end;
                    seg.bss_size = end + sec.bss_size - seg.bytes.size();
                } else {
                    seg.bytes.resize(align_to(seg.bytes.size(), sec.align),
                                     index == text_segment ? 0xcc : 0);
                    offset = seg.bytes.size();
                    seg.bytes.insert(seg.bytes.end(), sec.bytes.begin(), sec.bytes.end());
                }
                placement[{o, s}] = placed.size();
                placed.push_back({o, s, index, offset});
            }
        }
    }

    // Common symbols become bss space at the end of the data segment.
    std::map<std::string, u64> common_offsets;
    for (const auto& [name, ref] : globals) {
        const obj::symbol& sym = objects[ref.object].symbols[ref.symbol];
        if (sym.common) {
            segment& seg = segments[data_segment];
            u64 end = align_to(seg.bytes.size() + seg.bss_size, std::max<u64>(sym.value, 1));
            common_offsets[name] = end;
            seg.bss_size = end + sym.size - seg.bytes.size();
        }
    }

    // A GOT for gotpc32 references, holding absolute addresses, in the data segment.
    std::map<std::string, u64> got_offsets;
    for (const obj::object_file& object : objects) {
        for (const obj::section& sec : object.sections) {
            for (const obj::relocation& rel : sec.relocs) {
                if (rel.kind == obj::reloc_kind::gotpc32) {
                    got_offsets.emplace(object.symbols[rel.symbol].name, 0);
                }
            }
        }
    }
    if (!got_offsets.empty()) {
        // The GOT goes after the initialized data; bss placed so far moves up by the same amount.
        segment& seg = segments[data_segment];
        u64 old_size = seg.bytes.size();
        u64 got_start = align_to(old_size, 8);
        u64 delta = align_to(got_start - old_size + got_offsets.size() * 8, seg.align);
        seg.bytes.resize(old_size + delta, 0);
        u64 next = got_start;
        for (auto& [name, offset] : got_offsets) {
            offset = next;
            next += 8;
        }
        for (placed_section& p : placed) {
            if (p.segment == data_segment &&
                objects[p.object].sections[p.section].kind == obj::section_kind::bss) {
                p.offset += delta;
            }
        }
        for (auto& [name, offset] : common_offsets) {
            offset += delta;
        }
    }

    // 3. Assign addresses. The text segment starts with the ELF and program headers.
    bool has_rodata = !segments[rodata_segment].bytes.empty();
    bool has_data = !segments[data_segment].bytes.empty() || segments[data_segment].bss_size != 0;
    u64 program_headers = 1 + (has_rodata ? 1 : 0) + (has_data ? 1 : 0) + 1;
    u64 headers_size = 64 + 56 * program_headers;
    u64 text_offset = align_to(headers_size, 16);
    segments[text_segment].file_offset = text_offset;
    segments[text_segment].address = opts.base_address + text_offset;
    u64 file_end = text_offset + segments[text_segment].bytes.size();
    u64 address_end = segments[text_segment].address + segments[text_segment].bytes.size();
    for (segment_index index : {rodata_segment, data_segment}) {
        segment& seg = segments[index];
        u64 offset = align_to(file_end, page_size);
        u64 address = align_to(address_end, page_size) + (offset % page_size);
        seg.file_offset = offset;
        seg.address = address;
        file_end = offset + seg.bytes.size();
        address_end = address + seg.bytes.size() + seg.bss_size;
    }

    auto section_address = [&](u32 object, u32 section) -> u64 {
        const placed_section& p = placed[placement.at({object, section})];
        return segments[p.segment].address + p.offset;
    };
    auto symbol_address = [&](u32 object, u32 symbol) -> std::expected<u64, std::string> {
        const obj::symbol* sym = &objects[object].symbols[symbol];
        if (sym->binding != obj::symbol_binding::local) {
            auto it = globals.find(sym->name);
            if (it == globals.end()) {
                return u64{0}; // an undefined weak symbol resolves to zero
            }
            object = it->second.object;
            symbol = it->second.symbol;
            sym = &objects[object].symbols[symbol];
        }
        if (sym->common) {
            return segments[data_segment].address + common_offsets.at(sym->name);
        }
        if (sym->section < 0) {
            return fail("symbol '" + sym->name + "' has no definition");
        }
        return section_address(object, static_cast<u32>(sym->section)) + sym->value;
    };

    // 4. Fill the GOT and apply relocations.
    segment& data = segments[data_segment];
    for (auto& [name, offset] : got_offsets) {
        auto it = globals.find(name);
        u64 address = 0;
        if (it != globals.end()) {
            auto a = symbol_address(it->second.object, it->second.symbol);
            if (!a) {
                return std::unexpected(a.error());
            }
            address = *a;
        } else {
            // A GOT entry for a local symbol: find it by name in any object.
            for (u32 o = 0; o < objects.size() && address == 0; ++o) {
                for (u32 s = 0; s < objects[o].symbols.size(); ++s) {
                    if (objects[o].symbols[s].name == name && objects[o].symbols[s].defined()) {
                        auto a = symbol_address(o, s);
                        if (a) {
                            address = *a;
                        }
                        break;
                    }
                }
            }
        }
        for (int n = 0; n < 8; ++n) {
            data.bytes[offset + static_cast<usize>(n)] = static_cast<u8>(address >> (8 * n));
        }
    }

    for (u32 o = 0; o < objects.size(); ++o) {
        for (u32 s = 0; s < objects[o].sections.size(); ++s) {
            const obj::section& sec = objects[o].sections[s];
            if (sec.relocs.empty() || !placement.contains({o, s})) {
                continue;
            }
            const placed_section& p = placed[placement.at({o, s})];
            segment& seg = segments[p.segment];
            for (const obj::relocation& rel : sec.relocs) {
                auto target = symbol_address(o, rel.symbol);
                if (!target) {
                    return std::unexpected(target.error());
                }
                u64 place = seg.address + p.offset + rel.offset;
                usize at = static_cast<usize>(p.offset + rel.offset);
                i64 value = 0;
                usize size = 4;
                switch (rel.kind) {
                case obj::reloc_kind::abs64:
                    value = static_cast<i64>(*target) + rel.addend;
                    size = 8;
                    break;
                case obj::reloc_kind::abs32:
                case obj::reloc_kind::abs32s:
                    value = static_cast<i64>(*target) + rel.addend;
                    break;
                case obj::reloc_kind::pc32:
                case obj::reloc_kind::plt32:
                    value = static_cast<i64>(*target) + rel.addend - static_cast<i64>(place);
                    break;
                case obj::reloc_kind::gotpc32: {
                    u64 got = data.address + got_offsets.at(objects[o].symbols[rel.symbol].name);
                    value = static_cast<i64>(got) + rel.addend - static_cast<i64>(place);
                    break;
                }
                }
                bool fits = size == 8 || (rel.kind == obj::reloc_kind::abs32
                                              ? value >= 0 && value <= UINT32_MAX
                                              : value >= INT32_MIN && value <= INT32_MAX);
                if (!fits) {
                    return fail("relocation against '" + objects[o].symbols[rel.symbol].name +
                                "' in " + objects[o].name + " is out of range");
                }
                if (at + size > seg.bytes.size()) {
                    return fail("relocation outside of section " + sec.name + " in " +
                                objects[o].name);
                }
                for (usize n = 0; n < size; ++n) {
                    seg.bytes[at + n] = static_cast<u8>(static_cast<u64>(value) >> (8 * n));
                }
            }
        }
    }

    // 5. Write the file.
    auto entry = symbol_address(globals.at(opts.entry).object, globals.at(opts.entry).symbol);
    if (!entry) {
        return std::unexpected(entry.error());
    }
    obj::byte_writer out;
    out.pad_to(64);
    auto program_header = [&](u32 type, u32 flags, u64 offset, u64 address, u64 file_size,
                              u64 memory_size, u64 align) {
        out.u32_(type);
        out.u32_(flags);
        out.u64_(offset);
        out.u64_(address);
        out.u64_(address);
        out.u64_(file_size);
        out.u64_(memory_size);
        out.u64_(align);
    };
    const segment& text = segments[text_segment];
    // The first segment maps the headers too, from file offset 0.
    program_header(obj::elf::pt_load, obj::elf::pf_r | obj::elf::pf_x, 0, opts.base_address,
                   text.file_offset + text.bytes.size(), text.file_offset + text.bytes.size(),
                   page_size);
    if (has_rodata) {
        const segment& seg = segments[rodata_segment];
        program_header(obj::elf::pt_load, obj::elf::pf_r, seg.file_offset, seg.address,
                       seg.bytes.size(), seg.bytes.size(), page_size);
    }
    if (has_data) {
        program_header(obj::elf::pt_load, obj::elf::pf_r | obj::elf::pf_w, data.file_offset,
                       data.address, data.bytes.size(), data.bytes.size() + data.bss_size,
                       page_size);
    }
    program_header(obj::elf::pt_gnu_stack, obj::elf::pf_r | obj::elf::pf_w, 0, 0, 0, 0, 16);

    for (segment_index index : {text_segment, rodata_segment, data_segment}) {
        const segment& seg = segments[index];
        if (seg.bytes.empty()) {
            continue;
        }
        out.pad_to(seg.file_offset);
        out.bytes.insert(out.bytes.end(), seg.bytes.begin(), seg.bytes.end());
    }

    u64 section_headers_offset = 0;
    u16 section_count = 0;
    u16 shstrndx = 0;
    if (!opts.strip) {
        // Section headers for the three segments, plus a symbol table of every defined symbol.
        std::vector<u8> strtab{0};
        std::vector<u8> shstrtab{0};
        auto add_string = [](std::vector<u8>& table, const std::string& s) {
            auto offset = static_cast<u32>(table.size());
            table.insert(table.end(), s.begin(), s.end());
            table.push_back(0);
            return offset;
        };
        obj::byte_writer symtab;
        symtab.pad_to(24);
        u32 local_count = 1;
        for (int pass = 0; pass < 2; ++pass) {
            for (u32 o = 0; o < objects.size(); ++o) {
                for (u32 s = 0; s < objects[o].symbols.size(); ++s) {
                    const obj::symbol& sym = objects[o].symbols[s];
                    bool local = sym.binding == obj::symbol_binding::local;
                    if (local != (pass == 0) || !sym.defined() || sym.name.empty() ||
                        sym.type == obj::symbol_type::section) {
                        continue;
                    }
                    if (!local) {
                        const symbol_ref& winner = globals.at(sym.name);
                        if (winner.object != o || winner.symbol != s) {
                            continue;
                        }
                    }
                    auto address = symbol_address(o, s);
                    if (!address) {
                        continue;
                    }
                    u16 shndx = 1;
                    if (!sym.common && sym.section >= 0) {
                        shndx = static_cast<u16>(
                            1 + placed[placement.at({o, static_cast<u32>(sym.section)})].segment);
                    } else {
                        shndx = 3;
                    }
                    u8 type = sym.type == obj::symbol_type::function ? 2
                              : sym.type == obj::symbol_type::object ? 1
                                                                     : 0;
                    symtab.u32_(add_string(strtab, sym.name));
                    symtab.u8_(static_cast<u8>(((local ? 0 : 1) << 4) | type));
                    symtab.u8_(0);
                    symtab.u16_(shndx);
                    symtab.u64_(*address);
                    symtab.u64_(sym.size);
                    if (local) {
                        ++local_count;
                    }
                }
            }
        }
        out.align(8);
        u64 symtab_offset = out.bytes.size();
        out.bytes.insert(out.bytes.end(), symtab.bytes.begin(), symtab.bytes.end());
        u64 strtab_offset = out.bytes.size();
        out.bytes.insert(out.bytes.end(), strtab.begin(), strtab.end());
        u32 names[7] = {0,
                        add_string(shstrtab, ".text"),
                        add_string(shstrtab, ".rodata"),
                        add_string(shstrtab, ".data"),
                        add_string(shstrtab, ".symtab"),
                        add_string(shstrtab, ".strtab"),
                        add_string(shstrtab, ".shstrtab")};
        u64 shstrtab_offset = out.bytes.size();
        out.bytes.insert(out.bytes.end(), shstrtab.begin(), shstrtab.end());
        out.align(8);
        section_headers_offset = out.bytes.size();
        auto header = [&](u32 name, u32 type, u64 flags, u64 address, u64 offset, u64 size,
                          u32 link, u32 info, u64 align, u64 entsize) {
            out.u32_(name);
            out.u32_(type);
            out.u64_(flags);
            out.u64_(address);
            out.u64_(offset);
            out.u64_(size);
            out.u32_(link);
            out.u32_(info);
            out.u64_(align);
            out.u64_(entsize);
        };
        out.pad_to(out.bytes.size() + 64); // null section
        header(names[1], obj::elf::sht_progbits, obj::elf::shf_alloc | obj::elf::shf_execinstr,
               text.address, text.file_offset, text.bytes.size(), 0, 0, 16, 0);
        const segment& rodata = segments[rodata_segment];
        header(names[2], obj::elf::sht_progbits, obj::elf::shf_alloc, rodata.address,
               rodata.file_offset, rodata.bytes.size(), 0, 0, 16, 0);
        header(names[3], obj::elf::sht_progbits, obj::elf::shf_alloc | obj::elf::shf_write,
               data.address, data.file_offset, data.bytes.size() + data.bss_size, 0, 0, 16, 0);
        header(names[4], obj::elf::sht_symtab, 0, 0, symtab_offset, symtab.bytes.size(), 5,
               local_count, 8, 24);
        header(names[5], obj::elf::sht_strtab, 0, 0, strtab_offset, strtab.size(), 0, 0, 1, 0);
        header(names[6], obj::elf::sht_strtab, 0, 0, shstrtab_offset, shstrtab.size(), 0, 0, 1, 0);
        section_count = 7;
        shstrndx = 6;
    }

    const u8 ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    std::copy(std::begin(ident), std::end(ident), out.bytes.begin());
    out.patch(16, obj::elf::et_exec, 2);
    out.patch(18, obj::elf::em_x86_64, 2);
    out.patch(20, 1, 4);
    out.patch(24, *entry, 8);
    out.patch(32, 64, 8); // e_phoff
    out.patch(40, section_headers_offset, 8);
    out.patch(52, 64, 2);
    out.patch(54, 56, 2);
    out.patch(56, program_headers, 2);
    out.patch(58, 64, 2);
    out.patch(60, section_count, 2);
    out.patch(62, shstrndx, 2);
    return std::move(out.bytes);
}

} // namespace alpine::link
