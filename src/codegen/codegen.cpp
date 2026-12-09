#include "alpine/codegen/codegen.hpp"

#include "alpine/x86/codegen.hpp"

namespace alpine::codegen {

std::expected<obj::object_file, std::string> compile(const lil::module& m, const options&) {
    const triple& target = m.target();
    if (target.arch == arch::x86_64) {
        return x86::compile(m);
    }
    return std::unexpected("no backend for " + target.to_string() + " yet");
}

std::expected<std::vector<u8>, std::string>
link_executable(std::span<const obj::object_file> objects, const link::options& opts,
                std::string_view main_symbol, std::span<const obj::archive> archives) {
    std::vector<obj::object_file> all(objects.begin(), objects.end());
    all.push_back(x86::linux_runtime(main_symbol));
    return link::link_executable(all, opts, archives);
}

} // namespace alpine::codegen
