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

/// Segments are aligned to the largest page size the target's kernels use: 4 KiB on x86-64,
/// 64 KiB on AArch64 (where Linux may run with 4, 16 or 64 KiB pages).
u64 page_size_for(arch a) {
    return a == arch::aarch64 ? 0x10000 : 0x1000;
}

u32 read32(const std::vector<u8>& bytes, usize at) {
    u32 v = 0;
    for (usize n = 0; n < 4; ++n) {
        v |= static_cast<u32>(bytes[at + n]) << (8 * n);
    }
    return v;
}

/// Applies an AArch64 relocation to the instruction at bytes[at], which is at address place.
/// value is S + A, or the address of the GOT entry for the GOT kinds.
std::expected<void, std::string> patch_aarch64(std::vector<u8>& bytes, usize at,
                                               obj::reloc_kind kind, u64 value, u64 place) {
    if (at + 4 > bytes.size()) {
        return fail("relocation outside of its section");
    }
    u32 insn = read32(bytes, at);
    auto low_field = [&](u32 shift) -> std::expected<void, std::string> {
        u64 low = value & 0xfff;
        if ((low & ((u64{1} << shift) - 1)) != 0) {
            return fail("misaligned target of a load or store relocation");
        }
        insn = (insn & ~(u32{0xfff} << 10)) | static_cast<u32>((low >> shift) << 10);
        return {};
    };
    std::expected<void, std::string> ok;
    switch (kind) {
    case obj::reloc_kind::page21:
    case obj::reloc_kind::got_page21: {
        i64 pages =
            (static_cast<i64>(value & ~u64{0xfff}) - static_cast<i64>(place & ~u64{0xfff})) / 4096;
        if (pages < -(i64{1} << 20) || pages >= (i64{1} << 20)) {
            return fail("adrp target out of range");
        }
        auto p = static_cast<u32>(pages);
        insn = (insn & 0x9f00001f) | ((p & 3) << 29) | (((p >> 2) & 0x7ffff) << 5);
        break;
    }
    case obj::reloc_kind::lo12:
    case obj::reloc_kind::lo12_ldst8:
        ok = low_field(0);
        break;
    case obj::reloc_kind::lo12_ldst16:
        ok = low_field(1);
        break;
    case obj::reloc_kind::lo12_ldst32:
        ok = low_field(2);
        break;
    case obj::reloc_kind::lo12_ldst64:
    case obj::reloc_kind::got_lo12:
        ok = low_field(3);
        break;
    case obj::reloc_kind::lo12_ldst128:
        ok = low_field(4);
        break;
    case obj::reloc_kind::branch26:
    case obj::reloc_kind::call26: {
        i64 delta = static_cast<i64>(value - place);
        if (delta % 4 != 0 || delta < -(i64{1} << 27) || delta >= (i64{1} << 27)) {
            return fail("branch target out of range");
        }
        insn = (insn & 0xfc000000) | (static_cast<u32>(delta >> 2) & 0x3ffffff);
        break;
    }
    default:
        return fail("not an AArch64 instruction relocation");
    }
    if (!ok) {
        return ok;
    }
    for (usize n = 0; n < 4; ++n) {
        bytes[at + n] = static_cast<u8>(insn >> (8 * n));
    }
    return {};
}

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

namespace {

/// A symbol that a shared library provides.
struct import {
    u32 library = 0; ///< Index into the libraries, or no_library for an unresolved symbol.
    const obj::dynamic_symbol* symbol = nullptr;
    u32 dynsym = 0; ///< Index in the output's dynamic symbol table.
};
constexpr u32 no_library = ~u32{0};

/// A dynamic relocation to emit.
struct dynamic_reloc {
    u64 place;
    u32 type;
    u32 symbol; ///< Dynamic symbol index, or 0.
    i64 addend;
};

struct string_table {
    std::vector<u8> bytes{0};
    std::unordered_map<std::string, u32> offsets;
    u32 add(const std::string& s) {
        auto [it, inserted] = offsets.try_emplace(s, static_cast<u32>(bytes.size()));
        if (inserted) {
            bytes.insert(bytes.end(), s.begin(), s.end());
            bytes.push_back(0);
        }
        return it->second;
    }
};

void put(std::vector<u8>& bytes, u64 offset, u64 value, usize size) {
    for (usize n = 0; n < size; ++n) {
        bytes[offset + n] = static_cast<u8>(value >> (8 * n));
    }
}

u8 elf_symbol_type(obj::symbol_type t) {
    return t == obj::symbol_type::function ? 2 : t == obj::symbol_type::object ? 1 : 0;
}

/// Links an executable (static, or dynamic when shared libraries provide symbols) or a shared
/// library.
std::expected<std::vector<u8>, std::string>
link_image(std::span<const obj::object_file> inputs, const options& opts,
           std::span<const obj::archive> archives, std::span<const obj::shared_library> libraries,
           bool shared_output) {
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

    arch machine = objects.empty() ? arch::x86_64 : objects.front().arch;
    for (const obj::object_file& object : objects) {
        if (object.arch != machine) {
            return fail(object.name + " is for a different machine than " + objects.front().name);
        }
    }
    u64 page_size = page_size_for(machine);
    for (const obj::shared_library& library : libraries) {
        if (library.machine != machine) {
            return fail(library.name + " is for a different machine than " +
                        (objects.empty() ? std::string("the objects") : objects.front().name));
        }
    }
    bool a64 = machine == arch::aarch64;
    // The dynamic relocation types of the machine.
    const u32 r_glob_dat = a64 ? obj::elf::r_aarch64_glob_dat : obj::elf::r_x86_64_glob_dat;
    const u32 r_relative = a64 ? obj::elf::r_aarch64_relative : obj::elf::r_x86_64_relative;
    const u32 r_copy = a64 ? obj::elf::r_aarch64_copy : obj::elf::r_x86_64_copy;
    const u32 r_abs64 = a64 ? obj::elf::r_aarch64_abs64 : obj::elf::r_x86_64_64;

    // 1. Resolve global symbols: definitions in the objects first, then shared libraries.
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
    std::unordered_map<std::string_view, import> provided; // the first library defining each
    for (u32 l = 0; l < libraries.size(); ++l) {
        for (const obj::dynamic_symbol& sym : libraries[l].symbols) {
            if (sym.defined) {
                provided.try_emplace(sym.name, import{l, &sym, 0});
            }
        }
    }
    std::map<std::string, import> imports; // ordered, so output is deterministic
    for (const obj::object_file& object : objects) {
        for (const obj::symbol& sym : object.symbols) {
            if (sym.defined() || sym.binding == obj::symbol_binding::local || sym.name.empty() ||
                globals.contains(sym.name) || imports.contains(sym.name)) {
                continue;
            }
            auto it = provided.find(sym.name);
            if (it != provided.end()) {
                imports.emplace(sym.name, it->second);
                continue;
            }
            bool referenced = false;
            for (const obj::section& sec : object.sections) {
                for (const obj::relocation& rel : sec.relocs) {
                    referenced = referenced || object.symbols[rel.symbol].name == sym.name;
                }
            }
            if (!referenced) {
                continue;
            }
            if (shared_output) {
                // Shared libraries may leave symbols for the program or other libraries.
                imports.emplace(sym.name, import{no_library, nullptr, 0});
            } else if (sym.binding != obj::symbol_binding::weak) {
                return fail("undefined symbol '" + sym.name + "', referenced from " + object.name);
            }
        }
    }
    bool dynamic = shared_output || !imports.empty();
    if (!shared_output && !globals.contains(opts.entry)) {
        return fail("the entry symbol '" + opts.entry + "' is not defined");
    }
    std::vector<bool> needed(libraries.size(), false);
    for (const auto& [name, imp] : imports) {
        if (imp.library != no_library) {
            needed[imp.library] = true;
        }
    }

    // What each reference needs: GOT slots, PLT entries for imported functions, and copies of
    // imported data that executables reference directly.
    auto target_name = [&](u32 o, u32 s) -> const std::string& {
        return objects[o].symbols[s].name;
    };
    auto imported = [&](u32 o, u32 s) -> const import* {
        const obj::symbol& sym = objects[o].symbols[s];
        if (sym.binding == obj::symbol_binding::local || sym.defined()) {
            return nullptr;
        }
        auto it = imports.find(sym.name);
        return it == imports.end() ? nullptr : &it->second;
    };
    std::map<std::string, u64> got_offsets;
    std::map<std::string, u64> plt_offsets;
    std::map<std::string, u64> copy_offsets;
    for (u32 o = 0; o < objects.size(); ++o) {
        for (const obj::section& sec : objects[o].sections) {
            for (const obj::relocation& rel : sec.relocs) {
                const std::string& name = target_name(o, rel.symbol);
                const import* imp = imported(o, rel.symbol);
                bool function = imp == nullptr || imp->symbol == nullptr ||
                                imp->symbol->type != obj::symbol_type::object;
                switch (rel.kind) {
                case obj::reloc_kind::gotpc32:
                    got_offsets.emplace(name, 0);
                    break;
                case obj::reloc_kind::plt32:
                case obj::reloc_kind::pc32:
                    if (imp != nullptr && function) {
                        plt_offsets.emplace(name, 0);
                        got_offsets.emplace(name, 0);
                    } else if (imp != nullptr && shared_output) {
                        return fail("'" + name + "' in " + objects[o].name +
                                    " refers to data in another library directly; compile with "
                                    "-fPIC");
                    } else if (imp != nullptr) {
                        copy_offsets.emplace(name, 0);
                    }
                    break;
                case obj::reloc_kind::abs32:
                case obj::reloc_kind::abs32s:
                    if (shared_output) {
                        return fail("a 32-bit absolute relocation against '" + name + "' in " +
                                    objects[o].name +
                                    " cannot be used in a shared library; compile with -fPIC");
                    }
                    if (imp != nullptr) {
                        copy_offsets.emplace(name, 0);
                    }
                    break;
                case obj::reloc_kind::abs64:
                    break;
                case obj::reloc_kind::got_page21:
                case obj::reloc_kind::got_lo12:
                    got_offsets.emplace(name, 0);
                    break;
                case obj::reloc_kind::branch26:
                case obj::reloc_kind::call26:
                    if (imp != nullptr) { // a call or tail call to another module: its PLT entry
                        plt_offsets.emplace(name, 0);
                        got_offsets.emplace(name, 0);
                    }
                    break;
                default:
                    // adrp and the low 12 bits of an address: PC-relative, so an import is
                    // its PLT entry (a function) or a copy (data), as for x86-64's pc32.
                    if (imp == nullptr || !obj::is_aarch64_reloc(rel.kind)) {
                        break;
                    }
                    if (shared_output) {
                        return fail("'" + name + "' in " + objects[o].name +
                                    " is addressed directly, which a shared library cannot "
                                    "do; compile with -fPIC");
                    }
                    if (function) {
                        plt_offsets.emplace(name, 0);
                        got_offsets.emplace(name, 0);
                    } else {
                        copy_offsets.emplace(name, 0);
                    }
                    break;
                }
            }
        }
    }

    // Dynamic symbols: imports (undefined) first, then exports.
    std::vector<std::string> exports;
    if (dynamic) {
        std::set<std::string> exported;
        if (shared_output) {
            for (const auto& [name, ref] : globals) {
                exported.insert(name);
            }
        } else {
            // Copies, and definitions that the libraries look for in the program.
            for (const auto& [name, offset] : copy_offsets) {
                exported.insert(name);
            }
            for (u32 l = 0; l < libraries.size(); ++l) {
                if (!needed[l]) {
                    continue;
                }
                for (const obj::dynamic_symbol& sym : libraries[l].symbols) {
                    if (!sym.defined && globals.contains(sym.name)) {
                        exported.insert(sym.name);
                    }
                }
            }
        }
        exports.assign(exported.begin(), exported.end());
    }
    u32 next_dynsym = 1;
    for (auto& [name, imp] : imports) {
        if (!copy_offsets.contains(name)) {
            imp.dynsym = next_dynsym++;
        }
    }
    std::unordered_map<std::string, u32> export_index;
    for (const std::string& name : exports) {
        export_index[name] = next_dynsym++;
    }
    u32 dynsym_count = next_dynsym;

    // 2. Lay out sections in three segments: text, read-only data, and writable data then bss.
    //    Read-only data that needs dynamic relocations goes with the writable data.
    segment segments[3];
    std::vector<placed_section> placed;
    std::map<std::pair<u32, u32>, usize> placement;
    auto place_section = [&](u32 o, u32 s) {
        const obj::section& sec = objects[o].sections[s];
        bool is_bss = sec.kind == obj::section_kind::bss;
        bool relocated = dynamic && std::ranges::any_of(sec.relocs, [](const auto& r) {
                             return r.kind == obj::reloc_kind::abs64;
                         });
        segment_index index = sec.kind == obj::section_kind::text                   ? text_segment
                              : sec.kind == obj::section_kind::rodata && !relocated ? rodata_segment
                                                                                    : data_segment;
        segment& seg = segments[index];
        seg.align = std::max(seg.align, sec.align);
        u64 offset = 0;
        if (is_bss) {
            u64 end = align_to(seg.bytes.size() + seg.bss_size, sec.align);
            offset = end;
            seg.bss_size = end + sec.bss_size - seg.bytes.size();
        } else {
            // Padding in code traps: int3 on x86-64, and an undefined instruction (0) on
            // AArch64.
            seg.bytes.resize(align_to(seg.bytes.size(), sec.align),
                             index == text_segment && machine == arch::x86_64 ? 0xcc : 0);
            offset = seg.bytes.size();
            seg.bytes.insert(seg.bytes.end(), sec.bytes.begin(), sec.bytes.end());
        }
        placement[{o, s}] = placed.size();
        placed.push_back({o, s, index, offset});
    };
    // Constructor and destructor arrays first, each kind contiguous, ordered by priority
    // (.init_array.00100 before .init_array.00200 before plain .init_array), so the dynamic
    // linker and the C library can run them.
    struct array_range {
        u64 start = 0;
        u64 end = 0;
    };
    array_range array_ranges[2];
    if (dynamic) {
        for (int kind = 0; kind < 2; ++kind) {
            std::string prefix = kind == 0 ? ".init_array" : ".fini_array";
            std::vector<std::pair<std::string, std::pair<u32, u32>>> found;
            for (u32 o = 0; o < objects.size(); ++o) {
                for (u32 s = 0; s < objects[o].sections.size(); ++s) {
                    const std::string& name = objects[o].sections[s].name;
                    if (name == prefix || name.starts_with(prefix + ".")) {
                        // Plain sections sort last; numbered ones by their number.
                        found.push_back(
                            {name == prefix ? std::string("~") : name.substr(prefix.size() + 1),
                             {o, s}});
                    }
                }
            }
            std::ranges::stable_sort(found, {}, &decltype(found)::value_type::first);
            segment& seg = segments[data_segment];
            seg.bytes.resize(align_to(seg.bytes.size(), 8), 0);
            array_ranges[kind].start = seg.bytes.size();
            for (const auto& [key, ref] : found) {
                place_section(ref.first, ref.second);
            }
            array_ranges[kind].end = seg.bytes.size();
        }
    }
    for (int pass = 0; pass < 2; ++pass) { // bss goes after all initialized data
        for (u32 o = 0; o < objects.size(); ++o) {
            for (u32 s = 0; s < objects[o].sections.size(); ++s) {
                const obj::section& sec = objects[o].sections[s];
                bool is_bss = sec.kind == obj::section_kind::bss;
                if (is_bss != (pass == 1) || sec.kind == obj::section_kind::other ||
                    placement.contains({o, s})) {
                    continue;
                }
                place_section(o, s);
            }
        }
    }

    // PLT entries at the end of the text, 16 bytes each: jmp [rip + GOT slot] on x86-64, and
    // adrp x16, slot; ldr x17, [x16, :lo12:slot]; br x17; nop on AArch64.
    if (!plt_offsets.empty()) {
        segment& text = segments[text_segment];
        text.bytes.resize(align_to(text.bytes.size(), 16), a64 ? 0 : 0xcc);
        for (auto& [name, offset] : plt_offsets) {
            offset = text.bytes.size();
            const u8 x86_stub[16] = {0xff, 0x25, 0,    0,    0,    0,    0xcc, 0xcc,
                                     0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc};
            const u8 a64_stub[16] = {0x10, 0x00, 0x00, 0x90, 0x11, 0x02, 0x40, 0xf9,
                                     0x20, 0x02, 0x1f, 0xd6, 0x1f, 0x20, 0x03, 0xd5};
            const u8* stub = a64 ? a64_stub : x86_stub;
            text.bytes.insert(text.bytes.end(), stub, stub + 16);
        }
    }

    // Common symbols and copies of imported data become bss space at the end of the data.
    std::map<std::string, u64> common_offsets;
    auto add_bss = [&](u64 size, u64 align) {
        segment& seg = segments[data_segment];
        u64 end = align_to(seg.bytes.size() + seg.bss_size, std::max<u64>(align, 1));
        seg.bss_size = end + size - seg.bytes.size();
        seg.align = std::max(seg.align, align);
        return end;
    };
    for (const auto& [name, ref] : globals) {
        const obj::symbol& sym = objects[ref.object].symbols[ref.symbol];
        if (sym.common) {
            common_offsets[name] = add_bss(sym.size, sym.value);
        }
    }
    for (auto& [name, offset] : copy_offsets) {
        const obj::dynamic_symbol* sym = imports.at(name).symbol;
        offset = add_bss(std::max<u64>(sym->size, 1), 16);
    }

    // The dynamic linking tables, in the read-only segment. Their contents need addresses, so
    // space is reserved now and filled in later.
    string_table dynstr;
    struct table {
        u64 offset = 0;
        u64 size = 0;
    };
    table interp, hash, dynsym, versym, verneed, rela;
    u32 verneed_count = 0;
    std::vector<dynamic_reloc> relocs;
    std::vector<std::pair<i64, u64>> dynamic_entries; // tag, value (fixed up later)
    if (dynamic) {
        // Names first, so that every string table offset is known.
        for (const auto& [name, imp] : imports) {
            dynstr.add(name);
        }
        for (const std::string& name : exports) {
            dynstr.add(name);
        }
        for (u32 l = 0; l < libraries.size(); ++l) {
            if (needed[l]) {
                dynstr.add(libraries[l].soname);
            }
        }
        if (!opts.soname.empty()) {
            dynstr.add(opts.soname);
        }
        std::map<u32, std::set<std::string>> library_versions;
        for (const auto& [name, imp] : imports) {
            if (imp.symbol != nullptr && !imp.symbol->version.empty()) {
                library_versions[imp.library].insert(imp.symbol->version);
                dynstr.add(imp.symbol->version);
            }
        }
        verneed_count = static_cast<u32>(library_versions.size());
        usize aux_count = 0;
        for (const auto& [l, versions] : library_versions) {
            aux_count += versions.size();
        }

        segment& ro = segments[rodata_segment];
        auto reserve = [&](table& t, u64 size, u64 align) {
            ro.bytes.resize(align_to(ro.bytes.size(), align), 0);
            t.offset = ro.bytes.size();
            t.size = size;
            ro.bytes.resize(ro.bytes.size() + size, 0);
        };
        if (!shared_output) {
            std::string interpreter = !opts.interpreter.empty() ? opts.interpreter
                                      : a64 ? std::string("/lib/ld-linux-aarch64.so.1")
                                            : std::string("/lib64/ld-linux-x86-64.so.2");
            reserve(interp, interpreter.size() + 1, 1);
            std::copy(interpreter.begin(), interpreter.end(),
                      ro.bytes.begin() + static_cast<std::ptrdiff_t>(interp.offset));
        }
        u32 buckets = std::max<u32>(1, dynsym_count / 2);
        reserve(hash, 4 * (2 + buckets + dynsym_count), 8);
        reserve(dynsym, 24 * dynsym_count, 8);
        reserve(versym, 2 * dynsym_count, 2);
        reserve(verneed, 16 * (verneed_count + aux_count), 8);

        // The versions: an index for each (library, version) pair, from 2.
        std::map<std::pair<u32, std::string>, u16> version_index;
        u64 at = verneed.offset;
        u16 next_version = 2;
        usize remaining = library_versions.size();
        for (const auto& [l, versions] : library_versions) {
            put(ro.bytes, at, 1, 2);
            put(ro.bytes, at + 2, versions.size(), 2);
            put(ro.bytes, at + 4, dynstr.add(libraries[l].soname), 4);
            put(ro.bytes, at + 8, 16, 4);
            put(ro.bytes, at + 12, --remaining == 0 ? 0 : 16 + 16 * versions.size(), 4);
            at += 16;
            usize left = versions.size();
            for (const std::string& v : versions) {
                put(ro.bytes, at, obj::elf_hash(v), 4);
                put(ro.bytes, at + 6, next_version, 2);
                put(ro.bytes, at + 8, dynstr.add(v), 4);
                put(ro.bytes, at + 12, --left == 0 ? 0 : 16, 4);
                version_index[{l, v}] = next_version++;
                at += 16;
            }
        }
        // Symbol versions and the hash table depend only on names.
        std::vector<std::string> dynsym_names(dynsym_count);
        put(ro.bytes, versym.offset, 0, 2);
        for (const auto& [name, imp] : imports) {
            if (imp.dynsym == 0) {
                continue;
            }
            dynsym_names[imp.dynsym] = name;
            u16 v = 1;
            if (imp.symbol != nullptr && !imp.symbol->version.empty()) {
                v = version_index.at({imp.library, imp.symbol->version});
            }
            put(ro.bytes, versym.offset + 2 * imp.dynsym, v, 2);
        }
        for (const auto& [name, index] : export_index) {
            dynsym_names[index] = name;
            u16 v = 1;
            if (auto imp = imports.find(name);
                imp != imports.end() && !imp->second.symbol->version.empty()) {
                v = version_index.at({imp->second.library, imp->second.symbol->version}); // a copy
            }
            put(ro.bytes, versym.offset + 2 * index, v, 2);
        }
        put(ro.bytes, hash.offset, buckets, 4);
        put(ro.bytes, hash.offset + 4, dynsym_count, 4);
        u64 bucket_at = hash.offset + 8;
        u64 chain_at = bucket_at + 4 * u64{buckets};
        for (u32 i = 1; i < dynsym_count; ++i) {
            u32 b = obj::elf_hash(dynsym_names[i]) % buckets;
            // Prepend i to bucket b's chain.
            put(ro.bytes, chain_at + 4 * u64{i},
                ro.bytes[bucket_at + 4 * b] | ro.bytes[bucket_at + 4 * b + 1] << 8 |
                    ro.bytes[bucket_at + 4 * b + 2] << 16 |
                    u32{ro.bytes[bucket_at + 4 * b + 3]} << 24,
                4);
            put(ro.bytes, bucket_at + 4 * b, i, 4);
        }

        // Count the dynamic relocations, to reserve their table.
        usize count = 0;
        for (const auto& [name, offset] : got_offsets) {
            auto it = imports.find(name);
            bool needs = it != imports.end() ? !copy_offsets.contains(name) : shared_output;
            count += needs ? 1 : 0;
        }
        count += copy_offsets.size();
        for (u32 o = 0; o < objects.size(); ++o) {
            for (const obj::section& sec : objects[o].sections) {
                for (const obj::relocation& rel : sec.relocs) {
                    if (rel.kind != obj::reloc_kind::abs64) {
                        continue;
                    }
                    const import* imp = imported(o, rel.symbol);
                    bool to_copy =
                        imp != nullptr && copy_offsets.contains(target_name(o, rel.symbol));
                    count += (imp != nullptr && !to_copy) || shared_output ? 1 : 0;
                }
            }
        }
        reserve(rela, 24 * count, 8);
        // The dynamic table needs only the string table placed, which comes last.
        for (u32 l = 0; l < libraries.size(); ++l) {
            if (needed[l]) {
                dynamic_entries.emplace_back(1, dynstr.add(libraries[l].soname)); // DT_NEEDED
            }
        }
        if (!opts.soname.empty()) {
            dynamic_entries.emplace_back(14, dynstr.add(opts.soname)); // DT_SONAME
        }
        table strtab_table;
        reserve(strtab_table, dynstr.bytes.size(), 1);
        std::copy(dynstr.bytes.begin(), dynstr.bytes.end(),
                  ro.bytes.begin() + static_cast<std::ptrdiff_t>(strtab_table.offset));
        dynamic_entries.emplace_back(4, hash.offset);          // DT_HASH (offset for now)
        dynamic_entries.emplace_back(5, strtab_table.offset);  // DT_STRTAB
        dynamic_entries.emplace_back(6, dynsym.offset);        // DT_SYMTAB
        dynamic_entries.emplace_back(10, dynstr.bytes.size()); // DT_STRSZ
        dynamic_entries.emplace_back(11, 24);                  // DT_SYMENT
        if (rela.size != 0) {
            dynamic_entries.emplace_back(7, rela.offset); // DT_RELA
            dynamic_entries.emplace_back(8, rela.size);   // DT_RELASZ
            dynamic_entries.emplace_back(9, 24);          // DT_RELAENT
        }
        dynamic_entries.emplace_back(0x6ffffff0, versym.offset); // DT_VERSYM
        if (verneed_count != 0) {
            dynamic_entries.emplace_back(0x6ffffffe, verneed.offset); // DT_VERNEED
            dynamic_entries.emplace_back(0x6fffffff, verneed_count);  // DT_VERNEEDNUM
        }
        if (array_ranges[0].end != array_ranges[0].start) {
            dynamic_entries.emplace_back(25, array_ranges[0].start); // DT_INIT_ARRAY (offset)
            dynamic_entries.emplace_back(27, array_ranges[0].end - array_ranges[0].start);
        }
        if (array_ranges[1].end != array_ranges[1].start) {
            dynamic_entries.emplace_back(26, array_ranges[1].start); // DT_FINI_ARRAY (offset)
            dynamic_entries.emplace_back(28, array_ranges[1].end - array_ranges[1].start);
        }
        dynamic_entries.emplace_back(30, 8);         // DT_FLAGS: DF_BIND_NOW
        dynamic_entries.emplace_back(0x6ffffffb, 1); // DT_FLAGS_1: DF_1_NOW
        if (!shared_output) {
            dynamic_entries.emplace_back(21, 0); // DT_DEBUG, for debuggers
        }
        dynamic_entries.emplace_back(0, 0); // DT_NULL
    }

    // The dynamic table and the GOT go after the initialized data; bss placed so far moves up.
    u64 dynamic_offset = 0;
    u64 dynamic_size = 16 * dynamic_entries.size();
    if (!got_offsets.empty() || dynamic) {
        segment& seg = segments[data_segment];
        u64 old_size = seg.bytes.size();
        u64 start = align_to(old_size, 8);
        u64 delta = align_to(start - old_size + dynamic_size + got_offsets.size() * 8,
                             std::max<u64>(seg.align, 16));
        seg.bytes.resize(old_size + delta, 0);
        dynamic_offset = start;
        u64 next = start + dynamic_size;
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
        for (auto& [name, offset] : copy_offsets) {
            offset += delta;
        }
    }

    // 3. Assign addresses. The text segment starts with the ELF and program headers.
    u64 base = shared_output ? 0 : opts.base_address;
    bool has_rodata = !segments[rodata_segment].bytes.empty();
    bool has_data = !segments[data_segment].bytes.empty() || segments[data_segment].bss_size != 0;
    u64 program_headers = 1 + (has_rodata ? 1 : 0) + (has_data ? 1 : 0) + 1;
    if (dynamic) {
        program_headers += shared_output ? 1 : 3; // PT_DYNAMIC, and PT_PHDR and PT_INTERP
    }
    u64 headers_size = 64 + 56 * program_headers;
    u64 text_offset = align_to(headers_size, 16);
    segments[text_segment].file_offset = text_offset;
    segments[text_segment].address = base + text_offset;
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
    segment& text = segments[text_segment];
    segment& ro = segments[rodata_segment];
    segment& data = segments[data_segment];

    auto section_address = [&](u32 object, u32 section) -> u64 {
        const placed_section& p = placed[placement.at({object, section})];
        return segments[p.segment].address + p.offset;
    };
    auto defined_address = [&](u32 object, u32 symbol) -> std::expected<u64, std::string> {
        const obj::symbol& sym = objects[object].symbols[symbol];
        if (sym.common) {
            return data.address + common_offsets.at(sym.name);
        }
        if (sym.section < 0) {
            return fail("symbol '" + sym.name + "' has no definition");
        }
        return section_address(object, static_cast<u32>(sym.section)) + sym.value;
    };
    // The address a reference resolves to: a definition, a PLT entry or a copy; 0 for an
    // undefined weak symbol or an import that only dynamic relocations reach.
    auto symbol_address = [&](u32 object, u32 symbol) -> std::expected<u64, std::string> {
        const obj::symbol& sym = objects[object].symbols[symbol];
        if (sym.binding == obj::symbol_binding::local) {
            return defined_address(object, symbol);
        }
        if (auto it = globals.find(sym.name); it != globals.end()) {
            return defined_address(it->second.object, it->second.symbol);
        }
        if (auto it = plt_offsets.find(sym.name); it != plt_offsets.end()) {
            return text.address + it->second;
        }
        if (auto it = copy_offsets.find(sym.name); it != copy_offsets.end()) {
            return data.address + it->second;
        }
        return u64{0};
    };
    auto global_address = [&](const std::string& name) -> std::expected<u64, std::string> {
        auto it = globals.find(name);
        if (it != globals.end()) {
            return defined_address(it->second.object, it->second.symbol);
        }
        // A GOT entry for a local symbol: find it by name in any object.
        for (u32 o = 0; o < objects.size(); ++o) {
            for (u32 s = 0; s < objects[o].symbols.size(); ++s) {
                if (objects[o].symbols[s].name == name && objects[o].symbols[s].defined()) {
                    return defined_address(o, s);
                }
            }
        }
        return u64{0};
    };

    // 4. Fill the GOT and the PLT, and apply relocations.
    for (auto& [name, offset] : got_offsets) {
        u64 place = data.address + offset;
        auto imp = imports.find(name);
        if (imp != imports.end() && !copy_offsets.contains(name)) {
            relocs.push_back({place, r_glob_dat, imp->second.dynsym, 0});
            continue;
        }
        if (shared_output && export_index.contains(name)) {
            // An exported symbol: a program may have its own copy, which then wins.
            relocs.push_back({place, r_glob_dat, export_index.at(name), 0});
            continue;
        }
        u64 address = 0;
        if (imp != imports.end()) {
            address = data.address + copy_offsets.at(name);
        } else {
            auto a = global_address(name);
            if (!a) {
                return std::unexpected(a.error());
            }
            address = *a;
        }
        put(data.bytes, offset, address, 8);
        if (shared_output) {
            relocs.push_back({place, r_relative, 0, static_cast<i64>(address)});
        }
    }
    for (const auto& [name, offset] : plt_offsets) {
        u64 got = data.address + got_offsets.at(name);
        if (a64) {
            u64 place = text.address + offset;
            auto r = patch_aarch64(text.bytes, offset, obj::reloc_kind::got_page21, got, place);
            if (r) {
                r = patch_aarch64(text.bytes, offset + 4, obj::reloc_kind::got_lo12, got,
                                  place + 4);
            }
            if (!r) {
                return fail(r.error() + ": the PLT entry of '" + name + "'");
            }
            continue;
        }
        u64 next = text.address + offset + 6;
        put(text.bytes, offset + 2, static_cast<u64>(static_cast<i64>(got - next)), 4);
    }
    for (const auto& [name, offset] : copy_offsets) {
        relocs.push_back({data.address + offset, r_copy, export_index.at(name), 0});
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
                const std::string& name = target_name(o, rel.symbol);
                const import* imp = imported(o, rel.symbol);
                bool through_dynamic = imp != nullptr && !copy_offsets.contains(name);
                u64 place = seg.address + p.offset + rel.offset;
                usize at = static_cast<usize>(p.offset + rel.offset);
                i64 value = 0;
                usize size = 4;
                if (obj::is_aarch64_reloc(rel.kind)) {
                    bool got = rel.kind == obj::reloc_kind::got_page21 ||
                               rel.kind == obj::reloc_kind::got_lo12;
                    u64 v = got ? data.address + got_offsets.at(name)
                                : *target + static_cast<u64>(rel.addend);
                    if (auto r = patch_aarch64(seg.bytes, at, rel.kind, v, place); !r) {
                        return fail(r.error() + ": '" + name + "' in " + objects[o].name);
                    }
                    continue;
                }
                switch (rel.kind) {
                case obj::reloc_kind::abs64:
                    size = 8;
                    if (through_dynamic) {
                        relocs.push_back({place, r_abs64, imp->dynsym, rel.addend});
                        value = 0;
                        break;
                    }
                    value = static_cast<i64>(*target) + rel.addend;
                    if (shared_output) {
                        relocs.push_back({place, r_relative, 0, value});
                    }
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
                    u64 got = data.address + got_offsets.at(name);
                    value = static_cast<i64>(got) + rel.addend - static_cast<i64>(place);
                    break;
                }
                default:
                    break;
                }
                bool fits = size == 8 || (rel.kind == obj::reloc_kind::abs32
                                              ? value >= 0 && value <= UINT32_MAX
                                              : value >= INT32_MIN && value <= INT32_MAX);
                if (!fits) {
                    return fail("relocation against '" + name + "' in " + objects[o].name +
                                " is out of range");
                }
                if (at + size > seg.bytes.size()) {
                    return fail("relocation outside of section " + sec.name + " in " +
                                objects[o].name);
                }
                put(seg.bytes, at, static_cast<u64>(value), size);
            }
        }
    }

    // The dynamic tables, now that addresses are known.
    if (dynamic) {
        for (const auto& [name, imp] : imports) {
            if (imp.dynsym == 0) {
                continue;
            }
            u64 at = dynsym.offset + 24 * u64{imp.dynsym};
            put(ro.bytes, at, dynstr.add(name), 4);
            obj::symbol_type type =
                imp.symbol != nullptr ? imp.symbol->type : obj::symbol_type::none;
            ro.bytes[at + 4] = static_cast<u8>((1 << 4) | elf_symbol_type(type));
        }
        for (const auto& [name, index] : export_index) {
            u64 at = dynsym.offset + 24 * u64{index};
            put(ro.bytes, at, dynstr.add(name), 4);
            u64 address = 0;
            u64 size = 0;
            u8 type = 0;
            u8 bind = 1;
            u16 shndx = 3;
            if (auto copy = copy_offsets.find(name); copy != copy_offsets.end()) {
                address = data.address + copy->second;
                size = imports.at(name).symbol->size;
                type = 1;
            } else {
                const symbol_ref& ref = globals.at(name);
                const obj::symbol& sym = objects[ref.object].symbols[ref.symbol];
                auto a = defined_address(ref.object, ref.symbol);
                if (!a) {
                    return std::unexpected(a.error());
                }
                address = *a;
                size = sym.size;
                type = elf_symbol_type(sym.type);
                bind = sym.binding == obj::symbol_binding::weak ? 2 : 1;
                if (!sym.common && sym.section >= 0) {
                    shndx = static_cast<u16>(
                        1 +
                        placed[placement.at({ref.object, static_cast<u32>(sym.section)})].segment);
                }
            }
            ro.bytes[at + 4] = static_cast<u8>((bind << 4) | type);
            put(ro.bytes, at + 6, shndx, 2);
            put(ro.bytes, at + 8, address, 8);
            put(ro.bytes, at + 16, size, 8);
        }
        // Relative relocations first, as the dynamic linker prefers.
        std::ranges::stable_sort(relocs,
                                 [r_relative](const dynamic_reloc& a, const dynamic_reloc& b) {
                                     return (a.type == r_relative) > (b.type == r_relative);
                                 });
        if (relocs.size() * 24 != rela.size) {
            return fail("internal error: counted " + std::to_string(rela.size / 24) +
                        " dynamic relocations but made " + std::to_string(relocs.size()));
        }
        for (usize r = 0; r < relocs.size(); ++r) {
            u64 at = rela.offset + 24 * r;
            put(ro.bytes, at, relocs[r].place, 8);
            put(ro.bytes, at + 8, u64{relocs[r].symbol} << 32 | relocs[r].type, 8);
            put(ro.bytes, at + 16, static_cast<u64>(relocs[r].addend), 8);
        }
        for (usize e = 0; e < dynamic_entries.size(); ++e) {
            auto [tag, value] = dynamic_entries[e];
            bool in_rodata = tag == 4 || tag == 5 || tag == 6 || tag == 7 || tag == 0x6ffffff0 ||
                             tag == 0x6ffffffe;
            bool in_data = tag == 25 || tag == 26;
            u64 v = in_rodata ? ro.address + value : in_data ? data.address + value : value;
            put(data.bytes, dynamic_offset + 16 * e, static_cast<u64>(tag), 8);
            put(data.bytes, dynamic_offset + 16 * e + 8, v, 8);
        }
    }

    // 5. Write the file.
    u64 entry = 0;
    if (auto it = globals.find(opts.entry); it != globals.end()) {
        auto e = defined_address(it->second.object, it->second.symbol);
        if (!e) {
            return std::unexpected(e.error());
        }
        entry = *e;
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
    if (dynamic && !shared_output) {
        program_header(obj::elf::pt_phdr, obj::elf::pf_r, 64, base + 64, 56 * program_headers,
                       56 * program_headers, 8);
        program_header(obj::elf::pt_interp, obj::elf::pf_r, ro.file_offset + interp.offset,
                       ro.address + interp.offset, interp.size, interp.size, 1);
    }
    // The first segment maps the headers too, from file offset 0.
    program_header(obj::elf::pt_load, obj::elf::pf_r | obj::elf::pf_x, 0, base,
                   text.file_offset + text.bytes.size(), text.file_offset + text.bytes.size(),
                   page_size);
    if (has_rodata) {
        program_header(obj::elf::pt_load, obj::elf::pf_r, ro.file_offset, ro.address,
                       ro.bytes.size(), ro.bytes.size(), page_size);
    }
    if (has_data) {
        program_header(obj::elf::pt_load, obj::elf::pf_r | obj::elf::pf_w, data.file_offset,
                       data.address, data.bytes.size(), data.bytes.size() + data.bss_size,
                       page_size);
    }
    if (dynamic) {
        program_header(obj::elf::pt_dynamic, obj::elf::pf_r | obj::elf::pf_w,
                       data.file_offset + dynamic_offset, data.address + dynamic_offset,
                       dynamic_size, dynamic_size, 8);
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

    // Section headers: one per segment, the dynamic tables (which other linkers read through
    // them), and unless stripping, a symbol table of every defined symbol.
    std::vector<u8> shstrtab{0};
    auto add_string = [](std::vector<u8>& table, const std::string& s) {
        auto offset = static_cast<u32>(table.size());
        table.insert(table.end(), s.begin(), s.end());
        table.push_back(0);
        return offset;
    };
    struct section_header {
        u32 name;
        u32 type;
        u64 flags;
        u64 address;
        u64 offset;
        u64 size;
        u32 link;
        u32 info;
        u64 align;
        u64 entsize;
    };
    std::vector<section_header> headers;
    headers.push_back({});
    headers.push_back({add_string(shstrtab, ".text"), obj::elf::sht_progbits,
                       obj::elf::shf_alloc | obj::elf::shf_execinstr, text.address,
                       text.file_offset, text.bytes.size(), 0, 0, 16, 0});
    headers.push_back({add_string(shstrtab, ".rodata"), obj::elf::sht_progbits, obj::elf::shf_alloc,
                       ro.address, ro.file_offset, ro.bytes.size(), 0, 0, 16, 0});
    headers.push_back({add_string(shstrtab, ".data"), obj::elf::sht_progbits,
                       obj::elf::shf_alloc | obj::elf::shf_write, data.address, data.file_offset,
                       data.bytes.size() + data.bss_size, 0, 0, 16, 0});
    if (dynamic) {
        u32 dynstr_index = static_cast<u32>(headers.size() + 1);
        u32 dynsym_index = static_cast<u32>(headers.size());
        u64 strtab_offset = 0;
        for (const auto& [tag, value] : dynamic_entries) {
            if (tag == 5) {
                strtab_offset = value;
            }
        }
        headers.push_back({add_string(shstrtab, ".dynsym"), obj::elf::sht_dynsym,
                           obj::elf::shf_alloc, ro.address + dynsym.offset,
                           ro.file_offset + dynsym.offset, dynsym.size, dynstr_index, 1, 8, 24});
        headers.push_back({add_string(shstrtab, ".dynstr"), obj::elf::sht_strtab,
                           obj::elf::shf_alloc, ro.address + strtab_offset,
                           ro.file_offset + strtab_offset, dynstr.bytes.size(), 0, 0, 1, 0});
        headers.push_back({add_string(shstrtab, ".hash"), obj::elf::sht_hash, obj::elf::shf_alloc,
                           ro.address + hash.offset, ro.file_offset + hash.offset, hash.size,
                           dynsym_index, 0, 8, 4});
        headers.push_back({add_string(shstrtab, ".gnu.version"), obj::elf::sht_gnu_versym,
                           obj::elf::shf_alloc, ro.address + versym.offset,
                           ro.file_offset + versym.offset, versym.size, dynsym_index, 0, 2, 2});
        if (verneed_count != 0) {
            headers.push_back({add_string(shstrtab, ".gnu.version_r"), obj::elf::sht_gnu_verneed,
                               obj::elf::shf_alloc, ro.address + verneed.offset,
                               ro.file_offset + verneed.offset, verneed.size, dynstr_index,
                               verneed_count, 8, 0});
        }
        if (rela.size != 0) {
            headers.push_back({add_string(shstrtab, ".rela.dyn"), obj::elf::sht_rela,
                               obj::elf::shf_alloc, ro.address + rela.offset,
                               ro.file_offset + rela.offset, rela.size, dynsym_index, 0, 8, 24});
        }
        headers.push_back({add_string(shstrtab, ".dynamic"), obj::elf::sht_dynamic,
                           obj::elf::shf_alloc | obj::elf::shf_write, data.address + dynamic_offset,
                           data.file_offset + dynamic_offset, dynamic_size, dynstr_index, 0, 8,
                           16});
    }
    if (!opts.strip) {
        std::vector<u8> strtab{0};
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
                    auto address = defined_address(o, s);
                    if (!address) {
                        continue;
                    }
                    u16 shndx = 3;
                    if (!sym.common && sym.section >= 0) {
                        shndx = static_cast<u16>(
                            1 + placed[placement.at({o, static_cast<u32>(sym.section)})].segment);
                    }
                    symtab.u32_(add_string(strtab, sym.name));
                    symtab.u8_(static_cast<u8>(((local ? 0 : 1) << 4) | elf_symbol_type(sym.type)));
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
        u32 symtab_index = static_cast<u32>(headers.size());
        headers.push_back({add_string(shstrtab, ".symtab"), obj::elf::sht_symtab, 0, 0,
                           out.bytes.size(), symtab.bytes.size(), symtab_index + 1, local_count, 8,
                           24});
        out.bytes.insert(out.bytes.end(), symtab.bytes.begin(), symtab.bytes.end());
        headers.push_back({add_string(shstrtab, ".strtab"), obj::elf::sht_strtab, 0, 0,
                           out.bytes.size(), strtab.size(), 0, 0, 1, 0});
        out.bytes.insert(out.bytes.end(), strtab.begin(), strtab.end());
    }
    u64 section_headers_offset = 0;
    u16 section_count = 0;
    u16 shstrndx = 0;
    if (dynamic || !opts.strip) {
        u32 name = add_string(shstrtab, ".shstrtab");
        headers.push_back(
            {name, obj::elf::sht_strtab, 0, 0, out.bytes.size(), shstrtab.size(), 0, 0, 1, 0});
        out.bytes.insert(out.bytes.end(), shstrtab.begin(), shstrtab.end());
        out.align(8);
        section_headers_offset = out.bytes.size();
        for (const section_header& h : headers) {
            out.u32_(h.name);
            out.u32_(h.type);
            out.u64_(h.flags);
            out.u64_(h.address);
            out.u64_(h.offset);
            out.u64_(h.size);
            out.u32_(h.link);
            out.u32_(h.info);
            out.u64_(h.align);
            out.u64_(h.entsize);
        }
        section_count = static_cast<u16>(headers.size());
        shstrndx = static_cast<u16>(headers.size() - 1);
    }

    const u8 ident[16] = {0x7f, 'E', 'L', 'F', 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    std::copy(std::begin(ident), std::end(ident), out.bytes.begin());
    out.patch(16, shared_output ? obj::elf::et_dyn : obj::elf::et_exec, 2);
    out.patch(18, machine == arch::aarch64 ? obj::elf::em_aarch64 : obj::elf::em_x86_64, 2);
    out.patch(20, 1, 4);
    out.patch(24, entry, 8);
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

} // namespace

std::expected<std::vector<u8>, std::string>
link_executable(std::span<const obj::object_file> objects, const options& opts,
                std::span<const obj::archive> archives,
                std::span<const obj::shared_library> libraries) {
    return link_image(objects, opts, archives, libraries, false);
}

std::expected<std::vector<u8>, std::string>
link_shared_library(std::span<const obj::object_file> objects, const options& opts,
                    std::span<const obj::archive> archives,
                    std::span<const obj::shared_library> libraries) {
    return link_image(objects, opts, archives, libraries, true);
}

} // namespace alpine::link
