// Compiles the memory runtime of safety=full (memory_runtime.lil) to an object.

#include "alpine/codegen/codegen.hpp"
#include "alpine/context.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/verifier.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace alpine::codegen {

extern const std::string_view memory_runtime_text;

std::expected<obj::object_file, std::string>
memory_runtime(std::span<const obj::object_file> objects) {
    // The tables of globals of the objects, as instrument_memory names them.
    std::string text(memory_runtime_text);
    std::vector<std::string> tables;
    for (const obj::object_file& o : objects) {
        for (const obj::symbol& s : o.symbols) {
            if (s.defined() && s.name.starts_with("alpine.memory.globals.")) {
                tables.push_back(s.name);
            }
        }
    }
    text += "\n";
    std::string fixups;
    for (usize n = 0; n < tables.size(); ++n) {
        text += "extern global @" + tables[n] + " : i64\n";
        fixups += (n == 0 ? "" : ", ") + std::to_string(8 * n) + ": @" + tables[n];
    }
    usize count = std::max<usize>(tables.size(), 1);
    text += "const @alpine_rt_global_tables : [" + std::to_string(count) + " x ptr] = c\"";
    for (usize n = 0; n < count * 8; ++n) {
        text += "\\00";
    }
    text += "\"";
    if (!tables.empty()) {
        text += " with [" + fixups + "]";
    }
    text += "\nconst @alpine_rt_global_table_count : i64 = " + std::to_string(tables.size()) + "\n";
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer("alpine-rt-memory.lil", std::move(text));
    std::unique_ptr<lil::module> m = lil::parse(ctx, sources, file, diags);
    if (m == nullptr || !lil::verify(*m, diags)) {
        return std::unexpected("the memory runtime does not compile:\n" + diags.render());
    }
    m->set_name("alpine-rt-memory");
    if (!objects.empty()) {
        triple target = m->target();
        target.arch = objects.front().arch;
        m->set_target(target);
    }
    options opts;
    opts.opt = opt_level::o1;
    return compile(*m, opts);
}

bool needs_memory_runtime(std::span<const obj::object_file> objects) {
    for (const obj::object_file& o : objects) {
        for (const obj::symbol& s : o.symbols) {
            if (!s.defined() && (s.name == "alpine_rt_report" || s.name == "alpine_rt_check" ||
                                 s.name == "alpine_rt_malloc" || s.name == "alpine_rt_calloc" ||
                                 s.name == "alpine_rt_realloc" || s.name == "alpine_rt_free" ||
                                 s.name == "alpine_rt_stack_enter")) {
                return true;
            }
        }
    }
    return false;
}

} // namespace alpine::codegen
