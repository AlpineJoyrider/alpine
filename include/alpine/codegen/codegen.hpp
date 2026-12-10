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
    /// O0 uses the fast register allocator; every other level uses linear scan.
    opt_level opt = opt_level::o0;
};

/// Compiles a verified LIL module to a relocatable object for the module's target. The backend
/// may first rewrite vector operations its target has no instructions for (see
/// x86::legalize_vectors).
[[nodiscard]] std::expected<obj::object_file, std::string> compile(lil::module& m,
                                                                   const options& opts = {});

/// Links objects into an executable for x86-64 Linux, adding Alpine's startup runtime, which
/// calls main_symbol and exits with its result. The executable is static unless the shared
/// libraries provide symbols it uses; when they provide glibc's __libc_start_main, the runtime
/// starts the C library through it.
[[nodiscard]] std::expected<std::vector<u8>, std::string>
link_executable(std::span<const obj::object_file> objects, const link::options& opts = {},
                std::string_view main_symbol = "main", std::span<const obj::archive> archives = {},
                std::span<const obj::shared_library> libraries = {});

/// Links position-independent objects into a shared library for x86-64 Linux.
[[nodiscard]] std::expected<std::vector<u8>, std::string>
link_shared_library(std::span<const obj::object_file> objects, const link::options& opts = {},
                    std::span<const obj::archive> archives = {},
                    std::span<const obj::shared_library> libraries = {});

} // namespace alpine::codegen
