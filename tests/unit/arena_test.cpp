#include "../framework/test.hpp"

#include "alpine/support/arena.hpp"

#include <string>

using namespace alpine;

namespace {

struct counted {
    int* counter;
    explicit counted(int* c) : counter(c) {}
    ~counted() { ++*counter; }
};

} // namespace

ALPINE_TEST(arena, alignment_and_growth) {
    arena a(64);
    for (int i = 0; i < 100; ++i) {
        void* p = a.allocate(24, 16);
        CHECK(reinterpret_cast<std::uintptr_t>(p) % 16 == 0);
    }
    void* huge = a.allocate(10'000, 64);
    CHECK(reinterpret_cast<std::uintptr_t>(huge) % 64 == 0);
    CHECK(a.bytes_allocated() >= 2400 + 10'000);
}

ALPINE_TEST(arena, runs_destructors) {
    int destroyed = 0;
    {
        arena a;
        a.make<counted>(&destroyed);
        a.make<counted>(&destroyed);
        a.make<std::string>(100, 'x');
    }
    CHECK_EQ(destroyed, 2);
}

ALPINE_TEST(arena, copies_strings) {
    arena a;
    std::string original = "hello";
    std::string_view copy = a.copy_string(original);
    original[0] = 'j';
    CHECK_EQ(copy, std::string_view("hello"));
    CHECK(a.copy_string("").empty());
}
