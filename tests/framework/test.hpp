#pragma once

#include "alpine/support/apint.hpp"

#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace alpine::test {

using test_function = void (*)();

struct registrar {
    registrar(const char* suite, const char* name, test_function fn);
};

/// Records a failed check in the running test.
void report_failure(const char* file, int line, const std::string& message);

inline std::string describe(const apint& v) {
    return v.to_string(10) + " (i" + std::to_string(v.width()) + ")";
}
inline std::string describe(std::string_view v) {
    return "\"" + std::string(v) + "\"";
}
inline std::string describe(const std::string& v) {
    return describe(std::string_view(v));
}
inline std::string describe(const char* v) {
    return describe(std::string_view(v));
}
inline std::string describe(bool v) {
    return v ? "true" : "false";
}
inline std::string describe(const void* v) {
    return v == nullptr ? "null" : "pointer";
}
template <typename T>
    requires std::is_arithmetic_v<T> || std::is_enum_v<T>
std::string describe(T v) {
    if constexpr (std::is_enum_v<T>) {
        return std::to_string(static_cast<long long>(v));
    } else {
        return std::to_string(v);
    }
}
/// Bytes print as hex, which is how machine code is easiest to compare.
inline std::string describe(const std::vector<u8>& v) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string s = "[";
    for (usize n = 0; n < v.size(); ++n) {
        s += n == 0 ? "" : " ";
        s += digits[v[n] >> 4];
        s += digits[v[n] & 15];
    }
    return s + "]";
}

} // namespace alpine::test

#define ALPINE_TEST_CONCAT_(a, b) a##b
#define ALPINE_TEST_CONCAT(a, b) ALPINE_TEST_CONCAT_(a, b)

/// Defines a test. Tests run in registration order; a failed REQUIRE ends the test.
#define ALPINE_TEST(suite, name)                                                                   \
    static void ALPINE_TEST_CONCAT(alpine_test_,                                                   \
                                   ALPINE_TEST_CONCAT(suite, ALPINE_TEST_CONCAT(_, name)))();      \
    static const ::alpine::test::registrar ALPINE_TEST_CONCAT(                                     \
        alpine_registrar_, ALPINE_TEST_CONCAT(suite, ALPINE_TEST_CONCAT(_, name)))(                \
        #suite, #name,                                                                             \
        &ALPINE_TEST_CONCAT(alpine_test_,                                                          \
                            ALPINE_TEST_CONCAT(suite, ALPINE_TEST_CONCAT(_, name))));              \
    static void ALPINE_TEST_CONCAT(alpine_test_,                                                   \
                                   ALPINE_TEST_CONCAT(suite, ALPINE_TEST_CONCAT(_, name)))()

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            ::alpine::test::report_failure(__FILE__, __LINE__, "CHECK(" #condition ") failed");    \
        }                                                                                          \
    } while (false)

#define REQUIRE(condition)                                                                         \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            ::alpine::test::report_failure(__FILE__, __LINE__, "REQUIRE(" #condition ") failed");  \
            return;                                                                                \
        }                                                                                          \
    } while (false)

#define CHECK_EQ(actual, expected)                                                                 \
    do {                                                                                           \
        const auto alpine_actual_ = (actual);                                                      \
        const auto alpine_expected_ = (expected);                                                  \
        if (!(alpine_actual_ == alpine_expected_)) {                                               \
            ::alpine::test::report_failure(                                                        \
                __FILE__, __LINE__,                                                                \
                "CHECK_EQ(" #actual ", " #expected ") failed\n      actual:   " +                  \
                    ::alpine::test::describe(alpine_actual_) +                                     \
                    "\n      expected: " + ::alpine::test::describe(alpine_expected_));            \
        }                                                                                          \
    } while (false)
