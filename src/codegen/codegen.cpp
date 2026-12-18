#include "alpine/codegen/codegen.hpp"

#include "alpine/aarch64/codegen.hpp"
#include "alpine/x86/codegen.hpp"

#include <algorithm>

namespace alpine::codegen {

std::expected<obj::object_file, std::string> compile(lil::module& m, const options& opts) {
    const triple& target = m.target();
    if (opts.check_memory) {
        instrument_memory(m);
    }
    lower_float_operations(m);
    if (target.arch == arch::x86_64) {
        x86::compile_options x;
        x.optimize = opts.opt != opt_level::o0;
        x.size = opts.opt == opt_level::os || opts.opt == opt_level::oz;
        x.min_size = opts.opt == opt_level::oz;
        x.schedule = opts.opt == opt_level::o2 || opts.opt == opt_level::o3;
        return x86::compile(m, x);
    }
    if (target.arch == arch::aarch64 && target.os == operating_system::linux) {
        aarch64::compile_options a;
        a.optimize = opts.opt != opt_level::o0;
        a.size = opts.opt == opt_level::os || opts.opt == opt_level::oz;
        return aarch64::compile(m, a);
    }
    return std::unexpected("no backend for " + target.to_string() + " yet");
}

std::expected<std::vector<u8>, std::string>
link_executable(std::span<const obj::object_file> objects, const link::options& opts,
                std::string_view main_symbol, std::span<const obj::archive> archives,
                std::span<const obj::shared_library> libraries) {
    bool with_libc = std::ranges::any_of(libraries, [](const obj::shared_library& l) {
        return std::ranges::any_of(l.symbols, [](const obj::dynamic_symbol& s) {
            return s.defined && s.name == "__libc_start_main";
        });
    });
    std::vector<obj::object_file> all(objects.begin(), objects.end());
    if (needs_float_runtime(objects)) {
        auto runtime = float_runtime(objects);
        if (!runtime) {
            return std::unexpected(runtime.error());
        }
        all.push_back(std::move(*runtime));
    }
    bool memory = needs_memory_runtime(objects);
    if (memory) {
        auto runtime = memory_runtime(objects);
        if (!runtime) {
            return std::unexpected(runtime.error());
        }
        all.push_back(std::move(*runtime));
    }
    bool aarch64 = !objects.empty() && objects.front().arch == arch::aarch64;
    if (aarch64) {
        all.push_back(aarch64::linux_runtime(main_symbol, with_libc, memory));
    } else {
        all.push_back(x86::linux_runtime(main_symbol, with_libc, memory));
    }
    return link::link_executable(all, opts, archives, libraries);
}

std::expected<std::vector<u8>, std::string>
link_shared_library(std::span<const obj::object_file> objects, const link::options& opts,
                    std::span<const obj::archive> archives,
                    std::span<const obj::shared_library> libraries) {
    return link::link_shared_library(objects, opts, archives, libraries);
}

} // namespace alpine::codegen
