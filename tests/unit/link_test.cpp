#include "../framework/test.hpp"

#include "alpine/link/linker.hpp"
#include "alpine/obj/archive.hpp"
#include "alpine/obj/elf.hpp"
#include "alpine/obj/object.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#if defined(__linux__) && defined(__x86_64__)
#define ALPINE_CAN_RUN_ELF 1
#include <sys/wait.h>
#endif

using namespace alpine;

namespace {

u64 read_u64(const std::vector<u8>& b, usize offset) {
    u64 v = 0;
    for (usize n = 0; n < 8; ++n) {
        v |= u64{b[offset + n]} << (8 * n);
    }
    return v;
}

u32 read_u32(const std::vector<u8>& b, usize offset) {
    return static_cast<u32>(read_u64(b, offset));
}

/// _start: mov edi, [rip + value]; mov eax, 60; syscall. The exit status is the 32-bit value at
/// the symbol `value`, so running the program checks that the relocation resolved.
obj::object_file exit_with_value_object() {
    obj::object_file o;
    o.name = "start.o";
    obj::section text{".text", obj::section_kind::text, 16, {}, 0, {}};
    text.bytes = {0x8b, 0x3d, 0, 0, 0, 0, 0xb8, 60, 0, 0, 0, 0x0f, 0x05};
    u32 text_index = o.add_section(std::move(text));
    u32 start = o.add_symbol({"_start", obj::symbol_binding::global, obj::symbol_type::function,
                              static_cast<i32>(text_index), 0, 13, false});
    (void)start;
    u32 value = o.add_symbol(
        {"value", obj::symbol_binding::global, obj::symbol_type::none, -1, 0, 0, false});
    o.sections[text_index].relocs.push_back({2, value, obj::reloc_kind::pc32, -4});
    return o;
}

obj::object_file value_object(std::string name, u32 v, obj::symbol_binding binding) {
    obj::object_file o;
    o.name = name;
    obj::section data{".data", obj::section_kind::data, 4, {}, 0, {}};
    data.bytes = {static_cast<u8>(v), 0, 0, 0};
    u32 index = o.add_section(std::move(data));
    o.add_symbol(
        {"value", binding, obj::symbol_type::object, static_cast<i32>(index), 0, 4, false});
    return o;
}

#ifdef ALPINE_CAN_RUN_ELF
int run(const std::vector<u8>& image, const std::string& name) {
    auto path = std::filesystem::temp_directory_path() / name;
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(image.data()),
                  static_cast<std::streamsize>(image.size()));
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    int status = std::system(path.c_str());
    std::filesystem::remove(path);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
#endif

} // namespace

ALPINE_TEST(elf, relocatable_round_trip) {
    obj::object_file o = exit_with_value_object();
    obj::section bss{".bss", obj::section_kind::bss, 8, {}, 32, {}};
    u32 bss_index = o.add_section(std::move(bss));
    o.add_symbol({"zeros", obj::symbol_binding::local, obj::symbol_type::object,
                  static_cast<i32>(bss_index), 8, 16, false});
    o.add_symbol(
        {"tentative", obj::symbol_binding::global, obj::symbol_type::object, -1, 16, 4, true});
    o.add_symbol({"maybe", obj::symbol_binding::weak, obj::symbol_type::function, -1, 0, 0, false});

    std::vector<u8> bytes = obj::write_elf_relocatable(o);
    auto back = obj::read_elf_relocatable(bytes, "round.o");
    REQUIRE(back.has_value());

    auto find_section = [&](const std::string& name) -> const obj::section* {
        for (const obj::section& s : back->sections) {
            if (s.name == name) {
                return &s;
            }
        }
        return nullptr;
    };
    auto find_symbol = [&](const std::string& name) -> const obj::symbol* {
        for (const obj::symbol& s : back->symbols) {
            if (s.name == name) {
                return &s;
            }
        }
        return nullptr;
    };
    const obj::section* text = find_section(".text");
    REQUIRE(text != nullptr);
    CHECK(text->kind == obj::section_kind::text);
    CHECK_EQ(text->bytes, o.sections[0].bytes);
    CHECK_EQ(text->align, u64{16});
    REQUIRE(text->relocs.size() == 1);
    CHECK_EQ(text->relocs[0].offset, u64{2});
    CHECK(text->relocs[0].kind == obj::reloc_kind::pc32);
    CHECK_EQ(text->relocs[0].addend, i64{-4});
    CHECK_EQ(back->symbols[text->relocs[0].symbol].name, std::string("value"));

    const obj::section* zeros = find_section(".bss");
    REQUIRE(zeros != nullptr);
    CHECK(zeros->kind == obj::section_kind::bss);
    CHECK_EQ(zeros->size(), u64{32});

    const obj::symbol* start = find_symbol("_start");
    REQUIRE(start != nullptr);
    CHECK(start->binding == obj::symbol_binding::global);
    CHECK(start->type == obj::symbol_type::function);
    CHECK_EQ(start->size, u64{13});
    const obj::symbol* local = find_symbol("zeros");
    REQUIRE(local != nullptr);
    CHECK(local->binding == obj::symbol_binding::local);
    CHECK_EQ(local->value, u64{8});
    const obj::symbol* common = find_symbol("tentative");
    REQUIRE(common != nullptr);
    CHECK(common->common);
    CHECK_EQ(common->value, u64{16});
    const obj::symbol* weak = find_symbol("maybe");
    REQUIRE(weak != nullptr);
    CHECK(weak->binding == obj::symbol_binding::weak);
    CHECK(!weak->defined());
}

ALPINE_TEST(elf, rejects_garbage) {
    std::vector<u8> bytes(64, 0);
    CHECK(!obj::read_elf_relocatable(bytes, "zero.o").has_value());
    CHECK(!obj::read_elf_relocatable({}, "empty.o").has_value());
}

ALPINE_TEST(link, executable_headers) {
    std::vector<obj::object_file> objects{exit_with_value_object(),
                                          value_object("value.o", 42, obj::symbol_binding::global)};
    auto image = link::link_executable(objects);
    REQUIRE(image.has_value());
    const std::vector<u8>& b = *image;
    REQUIRE(b.size() > 64);
    CHECK_EQ(read_u32(b, 0), u32{0x464c457f}); // \x7fELF
    CHECK_EQ(b[4], u8{2});                     // 64-bit
    CHECK_EQ(b[16], u8{obj::elf::et_exec});
    CHECK_EQ(b[18], u8{obj::elf::em_x86_64});
    u64 entry = read_u64(b, 24);
    CHECK(entry >= 0x400000 && entry < 0x400000 + b.size());

    auto stripped = link::link_executable(objects, {.strip = true});
    REQUIRE(stripped.has_value());
    CHECK(stripped->size() < b.size());
    CHECK_EQ(read_u64(*stripped, 40), u64{0}); // no section headers

#ifdef ALPINE_CAN_RUN_ELF
    CHECK_EQ(run(b, "alpine_link_test_value"), 42);
    CHECK_EQ(run(*stripped, "alpine_link_test_stripped"), 42);
#endif
}

ALPINE_TEST(link, symbol_resolution) {
    // A strong definition wins over a weak one, whichever comes first.
    std::vector<obj::object_file> weak_first{
        exit_with_value_object(), value_object("weak.o", 7, obj::symbol_binding::weak),
        value_object("strong.o", 9, obj::symbol_binding::global)};
    auto image = link::link_executable(weak_first);
    REQUIRE(image.has_value());
#ifdef ALPINE_CAN_RUN_ELF
    CHECK_EQ(run(*image, "alpine_link_test_weak"), 9);
#endif

    std::vector<obj::object_file> duplicate{exit_with_value_object(),
                                            value_object("a.o", 1, obj::symbol_binding::global),
                                            value_object("b.o", 2, obj::symbol_binding::global)};
    auto dup = link::link_executable(duplicate);
    REQUIRE(!dup.has_value());
    CHECK(dup.error().find("duplicate symbol 'value'") != std::string::npos);

    std::vector<obj::object_file> missing{exit_with_value_object()};
    auto undefined = link::link_executable(missing);
    REQUIRE(!undefined.has_value());
    CHECK(undefined.error().find("undefined symbol 'value'") != std::string::npos);

    auto no_entry = link::link_executable(weak_first, {.entry = "nowhere"});
    CHECK(!no_entry.has_value());
}

ALPINE_TEST(link, common_symbols_are_zero) {
    obj::object_file common;
    common.name = "common.o";
    common.add_symbol(
        {"value", obj::symbol_binding::global, obj::symbol_type::object, -1, 4, 4, true});
    std::vector<obj::object_file> objects{exit_with_value_object(), common};
    auto image = link::link_executable(objects);
    REQUIRE(image.has_value());
#ifdef ALPINE_CAN_RUN_ELF
    CHECK_EQ(run(*image, "alpine_link_test_common"), 0);
#endif
    // A real definition replaces a common one.
    objects.push_back(value_object("value.o", 5, obj::symbol_binding::global));
    auto defined = link::link_executable(objects);
    REQUIRE(defined.has_value());
#ifdef ALPINE_CAN_RUN_ELF
    CHECK_EQ(run(*defined, "alpine_link_test_common_defined"), 5);
#endif
}

namespace {

obj::archive_member member(const obj::object_file& o) {
    return {o.name, obj::write_elf_relocatable(o)};
}

/// An object whose `value` is defined by reference to another symbol, so taking it from an
/// archive pulls in whatever defines `other`.
obj::object_file forwarding_object() {
    obj::object_file o;
    o.name = "a_member_with_a_long_name.o";
    obj::section data{".data", obj::section_kind::data, 8, {}, 0, {}};
    data.bytes.assign(8, 0);
    u32 index = o.add_section(std::move(data));
    o.add_symbol({"value", obj::symbol_binding::global, obj::symbol_type::object,
                  static_cast<i32>(index), 0, 8, false});
    u32 other = o.add_symbol(
        {"other", obj::symbol_binding::global, obj::symbol_type::none, -1, 0, 0, false});
    o.sections[index].relocs.push_back({0, other, obj::reloc_kind::abs64, 0});
    return o;
}

obj::object_file defines(std::string name, std::string symbol) {
    obj::object_file o;
    o.name = std::move(name);
    obj::section data{".data", obj::section_kind::data, 4, {}, 0, {}};
    data.bytes = {1, 0, 0, 0};
    u32 index = o.add_section(std::move(data));
    o.add_symbol({std::move(symbol), obj::symbol_binding::global, obj::symbol_type::object,
                  static_cast<i32>(index), 0, 4, false});
    return o;
}

} // namespace

ALPINE_TEST(archive, round_trip) {
    std::vector<obj::archive_member> members{
        member(value_object("short.o", 3, obj::symbol_binding::global)),
        member(forwarding_object()),
        {"notes.txt", {'h', 'i', '!'}}, // not an object: kept, but adds no symbols
    };
    std::vector<u8> bytes = obj::write_archive(members);
    CHECK(obj::is_archive(bytes));
    CHECK_EQ(obj::write_archive(members), bytes); // deterministic
    auto a = obj::read_archive(bytes, "lib.a");
    REQUIRE(a.has_value());
    REQUIRE(a->members.size() == usize{3});
    CHECK_EQ(a->members[0].name, std::string("short.o"));
    CHECK_EQ(a->members[1].name, std::string("a_member_with_a_long_name.o"));
    CHECK_EQ(a->members[2].name, std::string("notes.txt"));
    CHECK_EQ(a->members[2].bytes, (std::vector<u8>{'h', 'i', '!'}));
    CHECK_EQ(a->members[1].bytes, members[1].bytes);
    REQUIRE(a->symbols.size() == usize{2});
    CHECK_EQ(a->symbols[0].first, std::string("value"));
    CHECK_EQ(a->symbols[0].second, u32{0});
    CHECK_EQ(a->symbols[1].second, u32{1});

    CHECK(!obj::read_archive(std::vector<u8>{'!', '<', 'a'}, "short.a").has_value());
    bytes.resize(bytes.size() - 10);
    CHECK(!obj::read_archive(bytes, "truncated.a").has_value());
}

ALPINE_TEST(archive, member_selection) {
    std::vector<obj::archive> archives(2);
    archives[0].name = "first.a";
    archives[0].members = {member(defines("unused.o", "unused")), member(forwarding_object())};
    archives[0].symbols = {{"unused", 0}, {"value", 1}};
    archives[1].name = "second.a";
    archives[1].members = {member(defines("other.o", "other"))};
    archives[1].symbols = {{"other", 0}};

    // _start needs value, whose member needs other from the second archive; unused stays out.
    std::vector<obj::object_file> objects{exit_with_value_object()};
    auto selected = link::select_archive_members(objects, archives);
    REQUIRE(selected.has_value());
    REQUIRE(selected->size() == usize{2});
    CHECK_EQ((*selected)[0].name, std::string("first.a(a_member_with_a_long_name.o)"));
    CHECK_EQ((*selected)[1].name, std::string("second.a(other.o)"));
    CHECK(link::link_executable(objects, {}, archives).has_value());

    // A symbol an object already defines does not pull a member.
    objects.push_back(value_object("value.o", 6, obj::symbol_binding::global));
    selected = link::select_archive_members(objects, archives);
    REQUIRE(selected.has_value());
    CHECK(selected->empty());
    auto image = link::link_executable(objects, {}, archives);
    REQUIRE(image.has_value());
#ifdef ALPINE_CAN_RUN_ELF
    CHECK_EQ(run(*image, "alpine_link_test_archive"), 6);
#endif

    // Without the second archive, other stays undefined.
    std::vector<obj::object_file> start{exit_with_value_object()};
    auto missing = link::link_executable(start, {}, std::span(archives).first(1));
    REQUIRE(!missing.has_value());
    CHECK(missing.error().find("undefined symbol 'other'") != std::string::npos);
}

namespace {

/// The program header types of an ELF image, in order.
std::vector<u32> program_header_types(const std::vector<u8>& image) {
    std::vector<u32> types;
    u64 offset = read_u64(image, 32);
    u64 count = read_u64(image, 56) & 0xffff;
    for (u64 i = 0; i < count; ++i) {
        types.push_back(read_u32(image, static_cast<usize>(offset + 56 * i)));
    }
    return types;
}

} // namespace

ALPINE_TEST(link, shared_library_round_trip) {
    std::vector<obj::object_file> objects{exit_with_value_object(),
                                          value_object("value.o", 4, obj::symbol_binding::global)};
    auto image = link::link_shared_library(objects, {.soname = "libvalue.so.1"});
    REQUIRE(image.has_value());
    CHECK_EQ(read_u32(*image, 16) & 0xffff, u32{obj::elf::et_dyn});
    std::vector<u32> types = program_header_types(*image);
    CHECK(std::ranges::find(types, obj::elf::pt_dynamic) != types.end());
    CHECK(std::ranges::find(types, obj::elf::pt_interp) == types.end());

    auto library = obj::read_elf_shared(*image, "libvalue.so");
    REQUIRE(library.has_value());
    CHECK_EQ(library->soname, std::string("libvalue.so.1"));
    std::vector<std::string> names;
    for (const obj::dynamic_symbol& s : library->symbols) {
        CHECK(s.defined);
        names.push_back(s.name);
    }
    CHECK(names == (std::vector<std::string>{"_start", "value"}));

    // Undefined symbols are left for the dynamic linker.
    std::vector<obj::object_file> start{exit_with_value_object()};
    auto open = link::link_shared_library(start);
    REQUIRE(open.has_value());
    auto needs = obj::read_elf_shared(*open, "libopen.so");
    REQUIRE(needs.has_value());
    bool undefined_value = false;
    for (const obj::dynamic_symbol& s : needs->symbols) {
        undefined_value = undefined_value || (s.name == "value" && !s.defined);
    }
    CHECK(undefined_value);
    CHECK(!obj::read_elf_shared(std::vector<u8>{1, 2, 3}, "junk.so").has_value());
}

ALPINE_TEST(link, dynamic_executable) {
    // `value` comes from a shared library, so the program gets a copy of it.
    obj::shared_library library;
    library.name = "/lib/libvalue.so";
    library.soname = "libvalue.so.1";
    library.symbols.push_back(
        {"value", obj::symbol_binding::global, obj::symbol_type::object, true, 4, "VALUE_1.0"});
    std::vector<obj::object_file> objects{exit_with_value_object()};
    auto image = link::link_executable(objects, {}, {}, std::span(&library, 1));
    REQUIRE(image.has_value());
    CHECK_EQ(read_u32(*image, 16) & 0xffff, u32{obj::elf::et_exec});
    std::vector<u32> types = program_header_types(*image);
    REQUIRE(types.size() >= 3);
    CHECK_EQ(types[0], obj::elf::pt_phdr);
    CHECK_EQ(types[1], obj::elf::pt_interp);
    CHECK(std::ranges::find(types, obj::elf::pt_dynamic) != types.end());
    std::string text(image->begin(), image->end());
    CHECK(text.find("libvalue.so.1") != std::string::npos);
    CHECK(text.find("VALUE_1.0") != std::string::npos);
    CHECK(text.find("/lib64/ld-linux-x86-64.so.2") != std::string::npos);

    // Without the library, the link is static, as before.
    auto plain = link::link_executable(objects);
    CHECK(!plain.has_value());
}
