#pragma once

#include <cstddef>
#include <cstdint>

namespace alpine {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i8 = std::int8_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;
using usize = std::size_t;

/// Marks code that must never be reached. Aborts in every build mode.
[[noreturn]] void unreachable_impl(const char* message, const char* file, int line);

/// Aborts with a message when an internal invariant is broken. Active in every build mode.
void assert_impl(bool condition, const char* expression, const char* file, int line);

} // namespace alpine

#define ALPINE_UNREACHABLE(message) ::alpine::unreachable_impl(message, __FILE__, __LINE__)
#define ALPINE_ASSERT(condition)                                                                   \
    ::alpine::assert_impl(static_cast<bool>(condition), #condition, __FILE__, __LINE__)
