#include "../framework/test.hpp"

#include "alpine/target/triple.hpp"

using namespace alpine;

ALPINE_TEST(triple, parse_and_print) {
    auto t = triple::parse("x86_64-linux-gnu");
    REQUIRE(t.has_value());
    CHECK(t->arch == arch::x86_64);
    CHECK(t->os == operating_system::linux);
    CHECK(t->env == environment::gnu);
    CHECK_EQ(t->to_string(), std::string("x86_64-linux-gnu"));
    CHECK(t->default_object_format() == object_format::elf);

    auto mac = triple::parse("arm64-macos");
    REQUIRE(mac.has_value());
    CHECK_EQ(mac->to_string(), std::string("aarch64-macos"));
    CHECK(mac->default_object_format() == object_format::macho);

    CHECK(triple::parse("x86_64-windows-msvc")->default_object_format() == object_format::coff);
    CHECK(!triple::parse("sparc-linux").has_value());
    CHECK(!triple::parse("x86_64").has_value());
    CHECK(!triple::parse("x86_64-linux-gnu-extra").has_value());
}

ALPINE_TEST(triple, host_round_trips) {
    triple host = triple::host();
    CHECK(triple::parse(host.to_string()) == host);
}

ALPINE_TEST(triple, cpu_levels) {
    CHECK_EQ(cpu::parse("x86-64")->level, 1);
    CHECK_EQ(cpu::parse("x86-64-v1")->level, 1);
    CHECK_EQ(cpu::parse("x86-64-v2")->level, 2);
    CHECK_EQ(cpu::parse("x86-64-v3")->level, 3);
    CHECK_EQ(cpu::parse("x86-64-v4")->level, 4);
    CHECK(!cpu::parse("x86-64-v5").has_value());
    CHECK(!cpu::parse("haswell").has_value());
    CHECK(cpu::parse("native") == cpu::host());
    CHECK_EQ(cpu{}.to_string(), std::string("x86-64"));
    CHECK_EQ(cpu{3}.to_string(), std::string("x86-64-v3"));
    CHECK(!cpu{2}.avx2());
    CHECK(cpu{3}.avx2());
    CHECK(cpu{4}.avx2());
    CHECK_EQ(cpu{2}.vector_bits(), 128U);
    CHECK_EQ(cpu{3}.vector_bits(), 256U);
    for (u8 level = 1; level <= 4; ++level) {
        CHECK(cpu::parse(cpu{level}.to_string()) == cpu{level});
    }
}
