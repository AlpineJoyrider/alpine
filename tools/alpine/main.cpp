// The alpine command-line tool.
//
//   alpine version
//   alpine lil fmt <file>                  parse, verify and print a LIL file
//   alpine lil verify <file>               parse and verify a LIL file
//   alpine lil run <file> [@func] [ints]   interpret a function (default @main)

#include "alpine/context.hpp"
#include "alpine/lil/interpreter.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/printer.hpp"
#include "alpine/lil/verifier.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace alpine;

int usage() {
    std::fprintf(stderr, "usage:\n"
                         "  alpine version\n"
                         "  alpine lil fmt <file>\n"
                         "  alpine lil verify <file>\n"
                         "  alpine lil run <file> [@function] [integer arguments...]\n");
    return 2;
}

std::optional<std::string> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

int lil_command(const std::vector<std::string>& args) {
    if (args.size() < 2) {
        return usage();
    }
    const std::string& command = args[0];
    const std::string& path = args[1];
    std::optional<std::string> text = read_file(path);
    if (!text) {
        std::fprintf(stderr, "alpine: cannot read '%s'\n", path.c_str());
        return 1;
    }
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer(path, std::move(*text));
    std::unique_ptr<lil::module> m = lil::parse(ctx, sources, file, diags);
    if (m == nullptr || !lil::verify(*m, diags)) {
        std::fputs(diags.render().c_str(), stderr);
        return 1;
    }

    if (command == "verify") {
        return 0;
    }
    if (command == "fmt") {
        std::fputs(lil::print(*m).c_str(), stdout);
        return 0;
    }
    if (command == "run") {
        usize next = 2;
        std::string name = "main";
        if (next < args.size() && args[next].starts_with("@")) {
            name = args[next++].substr(1);
        }
        lil::function* f = m->find_function(name);
        if (f == nullptr) {
            std::fprintf(stderr, "alpine: no function '@%s'\n", name.c_str());
            return 1;
        }
        std::vector<lil::rt_value> call_args;
        for (; next < args.size(); ++next) {
            usize index = call_args.size();
            if (index >= f->args().size() || !f->arg(index)->ty()->is_integer()) {
                std::fprintf(stderr, "alpine: argument '%s' does not match an integer parameter\n",
                             args[next].c_str());
                return 1;
            }
            auto v = apint::parse(args[next], f->arg(index)->ty()->integer_width());
            if (!v) {
                std::fprintf(stderr, "alpine: bad integer '%s'\n", args[next].c_str());
                return 1;
            }
            call_args.push_back(lil::rt_value::of(*v));
        }
        lil::interpreter interp(*m);
        interp.register_external(
            "putchar",
            [](lil::interpreter&,
               std::span<const lil::rt_value> a) -> std::expected<lil::rt_value, std::string> {
                std::fputc(static_cast<int>(a[0].bits.low_u64() & 0xff), stdout);
                return a[0];
            });
        auto result = interp.call(*f, call_args);
        if (!result) {
            std::fprintf(stderr, "alpine: runtime error: %s\n", result.error().c_str());
            return 1;
        }
        if (!f->return_type()->is_void()) {
            if (result->poison) {
                std::printf("poison\n");
            } else if (f->return_type()->is_float()) {
                std::printf("%g\n", decode_float(f->return_type()->float_kind(), result->bits));
            } else {
                std::printf("%s\n", result->bits.to_string(10, true).c_str());
            }
        }
        return 0;
    }
    return usage();
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty()) {
        return usage();
    }
    if (args[0] == "version") {
        std::printf("alpine 0.1.0\n");
        return 0;
    }
    if (args[0] == "lil") {
        return lil_command({args.begin() + 1, args.end()});
    }
    return usage();
}
