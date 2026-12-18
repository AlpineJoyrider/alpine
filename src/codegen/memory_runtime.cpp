// Compiles the memory runtime of safety=full (memory_runtime.lil) to an object.

#include "alpine/codegen/codegen.hpp"
#include "alpine/context.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/verifier.hpp"

#include <string_view>

namespace alpine::codegen {

extern const std::string_view memory_runtime_text;

std::expected<obj::object_file, std::string> memory_runtime() {
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer("alpine-rt-memory.lil", std::string(memory_runtime_text));
    std::unique_ptr<lil::module> m = lil::parse(ctx, sources, file, diags);
    if (m == nullptr || !lil::verify(*m, diags)) {
        return std::unexpected("the memory runtime does not compile:\n" + diags.render());
    }
    m->set_name("alpine-rt-memory");
    options opts;
    opts.opt = opt_level::o1;
    return compile(*m, opts);
}

bool needs_memory_runtime(std::span<const obj::object_file> objects) {
    for (const obj::object_file& o : objects) {
        for (const obj::symbol& s : o.symbols) {
            if (!s.defined() && (s.name == "alpine_rt_report" || s.name == "alpine_rt_check" ||
                                 s.name == "alpine_rt_malloc" || s.name == "alpine_rt_calloc" ||
                                 s.name == "alpine_rt_realloc" || s.name == "alpine_rt_free")) {
                return true;
            }
        }
    }
    return false;
}

} // namespace alpine::codegen
