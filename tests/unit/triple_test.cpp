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
