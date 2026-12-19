// Compiles a HIL program held in a string to an optimized Linux executable, the way a frontend
// that emits HIL text uses Alpine. See docs/api.md.
//
//     compile_hil <output> [x86_64-linux|aarch64-linux]

#include "alpine/codegen/codegen.hpp"
#include "alpine/context.hpp"
#include "alpine/hil/lower.hpp"
#include "alpine/opt/pass.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

constexpr const char* program = R"(
extern i64 alpine_rt_write(i32 fd, ^const u8 data, i64 length);

i64 length(^const u8 text) {
    i64 n = 0;
    while (text[n] != 0) {
        n += 1;
    }
    return n;
}

u64 sum_of_squares(u64 n) {
    u64 total = 0;
    for (u64 i = 1; i <= n; i += 1) {
        total += i * i;
    }
    return total;
}

export i32 main() {
    ^const u8 message = "Hello from the Alpine API!\n";
    alpine_rt_write(1, message, length(message));
    return (sum_of_squares(10) % 256) as i32;   // 385 % 256 = 129
}
)";

bool write_executable(const std::string& path, const std::vector<alpine::u8>& bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out) {
        return false;
    }
    std::error_code ignored; // only POSIX systems have the execute bits
    std::filesystem::permissions(path,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::group_exec |
                                     std::filesystem::perms::others_exec,
                                 std::filesystem::perm_options::add, ignored);
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: compile_hil <output> [x86_64-linux|aarch64-linux]\n");
        return 2;
    }

    // 1. A context owns the uniqued types; it must outlive every module made with it.
    alpine::context ctx;

    // 2. Source text lives in a source_manager, so diagnostics can show file:line:column.
    alpine::source_manager sources;
    alpine::diagnostic_engine diags(&sources);
    alpine::u32 file = sources.add_buffer("program.hil", program);

    // 3. Parse, type-check, lower to LIL and verify it in one call.
    alpine::hil::lower_options lower;
    lower.safety = alpine::hil::safety::checks; // trap on overflow, bounds and null
    if (argc > 2) {
        lower.target = alpine::triple::parse(argv[2]);
        if (!lower.target) {
            std::fprintf(stderr, "unknown target '%s'\n", argv[2]);
            return 2;
        }
    }
    std::unique_ptr<alpine::lil::module> m = alpine::hil::compile(ctx, sources, file, diags, lower);
    if (m == nullptr) {
        std::fputs(diags.render().c_str(), stderr);
        return 1;
    }

    // 4. Optimize the LIL. The pass pipeline and the backend level are chosen separately.
    alpine::opt::pass_manager passes = alpine::opt::default_pipeline(alpine::opt::level::o2);
    if (auto r = passes.run(*m); !r) {
        std::fprintf(stderr, "%s\n", r.error().c_str());
        return 1;
    }

    // 5. Generate machine code for the module's target: one relocatable object.
    alpine::codegen::options codegen;
    codegen.opt = alpine::codegen::opt_level::o2;
    auto object = alpine::codegen::compile(*m, codegen);
    if (!object) {
        std::fprintf(stderr, "%s\n", object.error().c_str());
        return 1;
    }

    // 6. Link it with Alpine's startup code (and any runtime it needs) into an executable.
    auto executable = alpine::codegen::link_executable(std::span(&*object, 1));
    if (!executable) {
        std::fprintf(stderr, "link error: %s\n", executable.error().c_str());
        return 1;
    }
    if (!write_executable(argv[1], *executable)) {
        std::fprintf(stderr, "cannot write '%s'\n", argv[1]);
        return 1;
    }
    return 0;
}
