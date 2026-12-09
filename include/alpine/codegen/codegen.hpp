#pragma once

#include "alpine/lil/ir.hpp"
#include "alpine/link/linker.hpp"
#include "alpine/obj/object.hpp"

#include <expected>
#include <span>
#include <string>
#include <vector>

namespace alpine::codegen {

enum class opt_level : u8 { o0, o1, o2, o3, os, oz };

struct options {
    /// Only the O0 pipeline exists so far; every level currently uses it.
    opt_level opt = opt_level::o0;
};

/// Compiles a verified LIL module to a relocatable object for the module's target.
[[nodiscard]] std::expected<obj::object_file, std::string> compile(const lil::module& m,
                                                                   const options& opts = {});

/// Links objects into a freestanding static executable for x86-64 Linux, adding Alpine's
/// startup runtime, which calls main_symbol and exits with its result.
[[nodiscard]] std::expected<std::vector<u8>, std::string>
link_executable(std::span<const obj::object_file> objects, const link::options& opts = {},
                std::string_view main_symbol = "main", std::span<const obj::archive> archives = {});

} // namespace alpine::codegen
