#include "alpine/support/common.hpp"

#include <cstdio>
#include <cstdlib>

namespace alpine {

void unreachable_impl(const char* message, const char* file, int line) {
    std::fprintf(stderr, "alpine: unreachable reached at %s:%d: %s\n", file, line, message);
    std::abort();
}

void assert_impl(bool condition, const char* expression, const char* file, int line) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "alpine: assertion failed at %s:%d: %s\n", file, line, expression);
    std::abort();
}

} // namespace alpine
