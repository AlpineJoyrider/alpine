#include "alpine/target/triple.hpp"

#include <array>

namespace alpine {

namespace {

constexpr std::array<std::pair<std::string_view, arch>, 5> arch_names{{
    {"x86_64", arch::x86_64},
    {"amd64", arch::x86_64},
    {"aarch64", arch::aarch64},
    {"arm64", arch::aarch64},
    {"riscv64", arch::riscv64},
}};

constexpr std::array<std::pair<std::string_view, operating_system>, 6> os_names{{
    {"none", operating_system::none},
    {"freestanding", operating_system::none},
    {"linux", operating_system::linux},
    {"macos", operating_system::macos},
    {"darwin", operating_system::macos},
    {"windows", operating_system::windows},
}};

constexpr std::array<std::pair<std::string_view, environment>, 3> env_names{{
    {"gnu", environment::gnu},
    {"musl", environment::musl},
    {"msvc", environment::msvc},
}};

template <typename Table>
auto lookup(const Table& table,
            std::string_view name) -> std::optional<typename Table::value_type::second_type> {
    for (const auto& [key, value] : table) {
        if (key == name) {
            return value;
        }
    }
    return std::nullopt;
}

template <typename Table, typename Value>
std::string_view name_of(const Table& table, Value value) {
    for (const auto& [key, v] : table) {
        if (v == value) {
            return key;
        }
    }
    return "unknown";
}

} // namespace

std::optional<triple> triple::parse(std::string_view text) {
    std::array<std::string_view, 3> parts{};
    usize count = 0;
    while (!text.empty()) {
        if (count == parts.size()) {
            return std::nullopt;
        }
        usize dash = text.find('-');
        parts[count++] = text.substr(0, dash);
        text = dash == std::string_view::npos ? std::string_view{} : text.substr(dash + 1);
    }
    if (count < 2) {
        return std::nullopt;
    }
    auto a = lookup(arch_names, parts[0]);
    auto o = lookup(os_names, parts[1]);
    if (!a || !o) {
        return std::nullopt;
    }
    triple result{*a, *o, environment::none};
    if (count == 3) {
        auto e = lookup(env_names, parts[2]);
        if (!e) {
            return std::nullopt;
        }
        result.env = *e;
    }
    return result;
}

triple triple::host() {
    triple result;
#if defined(__x86_64__) || defined(_M_X64)
    result.arch = arch::x86_64;
#elif defined(__aarch64__) || defined(_M_ARM64)
    result.arch = arch::aarch64;
#elif defined(__riscv) && __riscv_xlen == 64
    result.arch = arch::riscv64;
#endif
#if defined(_WIN32)
    result.os = operating_system::windows;
    result.env = environment::msvc;
#elif defined(__APPLE__)
    result.os = operating_system::macos;
#else
    result.os = operating_system::linux;
    result.env = environment::gnu;
#endif
    return result;
}

object_format triple::default_object_format() const {
    switch (os) {
    case operating_system::macos:
        return object_format::macho;
    case operating_system::windows:
        return object_format::coff;
    default:
        return object_format::elf;
    }
}

std::string triple::to_string() const {
    std::string out(name_of(arch_names, arch));
    out += '-';
    out += name_of(os_names, os);
    if (env != environment::none) {
        out += '-';
        out += name_of(env_names, env);
    }
    return out;
}

} // namespace alpine

namespace alpine {

std::optional<cpu> cpu::parse(std::string_view text) {
    if (text == "native") {
        return host();
    }
    if (text == "x86-64" || text == "x86-64-v1") {
        return cpu{1};
    }
    if (text == "x86-64-v2") {
        return cpu{2};
    }
    if (text == "x86-64-v3") {
        return cpu{3};
    }
    if (text == "x86-64-v4") {
        return cpu{4};
    }
    return std::nullopt;
}

cpu cpu::host() {
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
        __builtin_cpu_supports("avx512vl") && __builtin_cpu_supports("avx512dq") &&
        __builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi2") &&
        __builtin_cpu_supports("fma")) {
        return cpu{4};
    }
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi2") &&
        __builtin_cpu_supports("fma")) {
        return cpu{3};
    }
    if (__builtin_cpu_supports("sse4.2") && __builtin_cpu_supports("popcnt")) {
        return cpu{2};
    }
#endif
    return cpu{1};
}

std::string cpu::to_string() const {
    return level <= 1 ? "x86-64" : "x86-64-v" + std::to_string(level);
}

} // namespace alpine
