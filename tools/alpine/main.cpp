// The alpine command-line tool.
//
//   alpine version
//   alpine lil fmt <file>                  parse, verify and print a LIL file
//   alpine lil verify <file>               parse and verify a LIL file
//   alpine lil run <file> [@func] [ints]   interpret a function (default @main)
//   alpine lil opt <file> [-O<n>|--passes=<pipeline>] [-march=<cpu>]
//                                          optimize a LIL file and print it (default -O1)
//   alpine hil fmt <file>                  parse a HIL file and print it in canonical form
//   alpine hil check <file>                parse and type-check a HIL file
//   alpine hil lower <file> [--safety=...] print the LIL a HIL file lowers to
//   alpine hil run <file> [func] [ints]    interpret a HIL function (default main); also
//                                          takes --safety=none|checks|full
//   alpine build <file.hil|file.lil> [objects.o|libraries.a|libraries.so...] [-l<name>]
//                [-L<dir>] -o <out> [--emit=exe|obj|asm|lib|shared] [--soname=<name>] [--strip]
//                [-O0|-O1|-O2|-O3|-Os|-Oz] [--passes=<pipeline>] [-march=<cpu>]
//                [--safety=none|checks|full] [--target=<triple>]
//                                          compile, and link a Linux executable (static, or
//                                          dynamic when shared libraries are used), a static
//                                          library or a shared library; for x86-64 (the
//                                          default) or aarch64-linux
//   alpine archive <out.a> <objects.o...>  bundle objects into a static library

#include "alpine/aarch64/aarch64.hpp"
#include "alpine/aarch64/codegen.hpp"
#include "alpine/codegen/codegen.hpp"
#include "alpine/context.hpp"
#include "alpine/hil/checker.hpp"
#include "alpine/hil/lower.hpp"
#include "alpine/hil/parser.hpp"
#include "alpine/hil/printer.hpp"
#include "alpine/lil/interpreter.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/printer.hpp"
#include "alpine/lil/verifier.hpp"
#include "alpine/obj/archive.hpp"
#include "alpine/obj/elf.hpp"
#include "alpine/opt/pass.hpp"
#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <array>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace alpine;

int usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  alpine version\n"
                 "  alpine lil fmt <file>\n"
                 "  alpine lil verify <file>\n"
                 "  alpine lil run <file> [@function] [integer arguments...]\n"
                 "  alpine lil opt <file> [-O<level>|--passes=<pipeline>] [-march=<cpu>]\n"
                 "  alpine hil fmt <file>\n"
                 "  alpine hil check <file>\n"
                 "  alpine hil lower <file> [--safety=none|checks|full]\n"
                 "  alpine hil run <file> [function] [integer arguments...] [--safety=...]\n"
                 "  alpine build <file.hil|file.lil> [objects.o|libraries.a|libraries.so...] "
                 "[-l<name>] [-L<dir>]\n"
                 "               -o <output> [--emit=exe|obj|asm|lib|shared] "
                 "[--soname=<name>] [--strip]\n"
                 "               [-O0|-O1|-O2|-O3|-Os|-Oz] [--passes=<pipeline>] "
                 "[-march=<cpu>]\n"
                 "               [--safety=none|checks|full] [--target=<triple>]\n"
                 "  (cpu: x86-64, x86-64-v2, x86-64-v3, x86-64-v4 or native;\n"
                 "   triple: x86_64-linux or aarch64-linux)\n"
                 "  alpine archive <output.a> <objects.o...>\n");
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

bool write_file(const std::string& path, std::span<const u8> bytes, bool executable) {
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        return false;
    }
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (executable) {
        std::filesystem::permissions(path,
                                     std::filesystem::perms::owner_exec |
                                         std::filesystem::perms::group_exec |
                                         std::filesystem::perms::others_exec,
                                     std::filesystem::perm_options::add);
    }
    return static_cast<bool>(out);
}

/// Parses a LIL file, or compiles a HIL file (by its .hil extension), to verified LIL.
std::unique_ptr<lil::module> load(context& ctx, source_manager& sources, u32 file,
                                  diagnostic_engine& diags,
                                  const hil::lower_options& options = {}) {
    if (sources.name(file).ends_with(".hil")) {
        return hil::compile(ctx, sources, file, diags, options);
    }
    std::unique_ptr<lil::module> m = lil::parse(ctx, sources, file, diags);
    if (m == nullptr || !lil::verify(*m, diags)) {
        return nullptr;
    }
    return m;
}

/// Interprets a function with integer arguments and prints its result.
int run_function(lil::module& m, const std::vector<std::string>& args, usize next) {
    std::string name = "main";
    // The first argument names the function unless it is a number.
    auto names_function = [](const std::string& a) {
        return !a.empty() && a[0] != '-' && std::isdigit(static_cast<unsigned char>(a[0])) == 0;
    };
    if (next < args.size() && names_function(args[next])) {
        name = args[next][0] == '@' ? args[next].substr(1) : args[next];
        ++next;
    }
    lil::function* f = m.find_function(name);
    if (f == nullptr) {
        std::fprintf(stderr, "alpine: no function '%s'\n", name.c_str());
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
    lil::interpreter interp(m);
    interp.register_external("putchar",
                             [](lil::interpreter&, std::span<const lil::rt_value> a)
                                 -> std::expected<lil::rt_value, std::string> {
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

/// A file's bytes, or nothing after reporting that it cannot be read.
std::optional<std::vector<u8>> read_bytes(const std::string& path) {
    std::optional<std::string> text = read_file(path);
    if (!text) {
        std::fprintf(stderr, "alpine: cannot read '%s'\n", path.c_str());
        return std::nullopt;
    }
    return std::vector<u8>(text->begin(), text->end());
}

/// Turns -O<level> or --passes=<pipeline> into a pipeline description, or returns false.
bool pipeline_option(const std::string& a, std::string& pipeline) {
    if (a.starts_with("-O") && a.size() == 3) {
        pipeline = a.substr(1);
        return true;
    }
    if (a.starts_with("--passes=")) {
        pipeline = a.substr(9);
        return true;
    }
    return false;
}

/// Reads --safety=none|checks|full into options; prints the error and sets ok to false otherwise.
bool safety_option(const std::string& a, hil::lower_options& options, bool& ok) {
    if (!a.starts_with("--safety=")) {
        return false;
    }
    std::string level = a.substr(9);
    if (level == "none") {
        options.safety = hil::safety::none;
    } else if (level == "checks") {
        options.safety = hil::safety::checks;
    } else if (level == "full") {
        options.safety = hil::safety::full;
    } else {
        std::fprintf(stderr, "alpine: unknown safety level '%s' (use none, checks or full)\n",
                     level.c_str());
        ok = false;
    }
    return true;
}

/// Reads -march=<cpu> into c; prints the error and sets ok to false for an unknown CPU.
bool march_option(const std::string& a, std::optional<cpu>& c, bool& ok) {
    if (!a.starts_with("-march=")) {
        return false;
    }
    c = cpu::parse(a.substr(7));
    if (!c) {
        std::fprintf(stderr, "alpine: unknown CPU '%s'\n", a.substr(7).c_str());
        ok = false;
    }
    return true;
}

/// Reads --target=<triple> into t; prints the error and sets ok to false for an unknown triple
/// or one without a backend.
bool target_option(const std::string& a, std::optional<triple>& t, bool& ok) {
    if (!a.starts_with("--target=")) {
        return false;
    }
    t = triple::parse(a.substr(9));
    if (!t || t->os != operating_system::linux ||
        (t->arch != arch::x86_64 && t->arch != arch::aarch64)) {
        std::fprintf(stderr,
                     "alpine: unsupported target '%s' (use x86_64-linux or aarch64-linux)\n",
                     a.substr(9).c_str());
        ok = false;
    }
    return true;
}

/// Runs a pipeline over m, verifying after each pass; prints the error and returns false on
/// failure.
bool optimize(lil::module& m, const std::string& pipeline) {
    auto passes = opt::parse_pipeline(pipeline);
    if (!passes) {
        std::fprintf(stderr, "alpine: %s\n", passes.error().c_str());
        return false;
    }
    passes->set_verify_each(true);
    if (auto r = passes->run(m); !r) {
        std::fprintf(stderr, "alpine: %s\n", r.error().c_str());
        return false;
    }
    return true;
}

int archive_command(const std::vector<std::string>& args) {
    if (args.empty()) {
        return usage();
    }
    std::vector<obj::archive_member> members;
    for (usize i = 1; i < args.size(); ++i) {
        auto bytes = read_bytes(args[i]);
        if (!bytes) {
            return 1;
        }
        members.push_back({std::filesystem::path(args[i]).filename().string(), std::move(*bytes)});
    }
    if (!write_file(args[0], obj::write_archive(members), false)) {
        std::fprintf(stderr, "alpine: cannot write '%s'\n", args[0].c_str());
        return 1;
    }
    return 0;
}

/// Libraries to link: static archives and shared libraries, found by path or by -l name.
class library_loader {
public:
    std::vector<obj::archive> archives;
    std::vector<obj::shared_library> shared;
    std::vector<std::string> directories;
    /// The machine being linked for: libraries for another one are skipped when searching.
    arch machine = arch::x86_64;

    /// Finds lib<name>.so, then lib<name>.a, in the -L directories and then the system ones
    /// (for AArch64 also the cross-compilation sysroot /usr/aarch64-linux-gnu).
    bool load_name(const std::string& name) {
        std::vector<std::string> search = directories;
        std::initializer_list<const char*> system =
            machine == arch::aarch64
                ? std::initializer_list<const char*>{"/usr/local/lib",
                                                     "/usr/lib/aarch64-linux-gnu",
                                                     "/lib/aarch64-linux-gnu",
                                                     "/usr/aarch64-linux-gnu/lib",
                                                     "/usr/lib",
                                                     "/lib"}
                : std::initializer_list<const char*>{"/usr/local/lib",
                                                     "/usr/lib/x86_64-linux-gnu",
                                                     "/lib/x86_64-linux-gnu",
                                                     "/usr/lib64",
                                                     "/lib64",
                                                     "/usr/lib",
                                                     "/lib"};
        for (const char* d : system) {
            search.emplace_back(d);
        }
        for (const std::string& dir : search) {
            for (const char* suffix : {".so", ".a"}) {
                std::filesystem::path candidate =
                    std::filesystem::path(dir) / ("lib" + name + suffix);
                std::error_code ec;
                if (std::filesystem::is_regular_file(candidate, ec) &&
                    !for_other_machine(candidate.string())) {
                    return load_path(candidate.string());
                }
            }
        }
        std::fprintf(stderr, "alpine: cannot find library '-l%s'\n", name.c_str());
        return false;
    }

    /// Loads an archive, a shared library, or a GNU linker script that names others (as
    /// libc.so is on most Linux systems).
    bool load_path(const std::string& path) {
        if (!seen_.insert(std::filesystem::weakly_canonical(path).string()).second) {
            return true;
        }
        auto bytes = read_bytes(path);
        if (!bytes) {
            return false;
        }
        if (obj::is_archive(*bytes)) {
            auto a = obj::read_archive(*bytes, path);
            if (!a) {
                std::fprintf(stderr, "alpine: %s\n", a.error().c_str());
                return false;
            }
            archives.push_back(std::move(*a));
            return true;
        }
        if (bytes->size() >= 4 && (*bytes)[0] == 0x7f && (*bytes)[1] == 'E') {
            auto l = obj::read_elf_shared(*bytes, path);
            if (!l) {
                std::fprintf(stderr, "alpine: %s\n", l.error().c_str());
                return false;
            }
            shared.push_back(std::move(*l));
            return true;
        }
        return load_script(path, std::string(bytes->begin(), bytes->end()));
    }

private:
    /// Whether path is an ELF file for another machine than the one being linked for.
    [[nodiscard]] bool for_other_machine(const std::string& path) const {
        std::ifstream in(path, std::ios::binary);
        std::array<char, 20> header{};
        if (!in.read(header.data(), header.size()) || header[0] != 0x7f || header[1] != 'E') {
            return false;
        }
        auto e_machine =
            static_cast<u16>(static_cast<u8>(header[18]) | static_cast<u8>(header[19]) << 8);
        return e_machine != (machine == arch::aarch64 ? obj::elf::em_aarch64 : obj::elf::em_x86_64);
    }

    /// The files of GROUP, INPUT and AS_NEEDED commands; everything else is ignored.
    bool load_script(const std::string& path, const std::string& text) {
        std::string cleaned;
        for (usize i = 0; i < text.size(); ++i) {
            if (text.compare(i, 2, "/*") == 0) {
                usize end = text.find("*/", i + 2);
                i = end == std::string::npos ? text.size() : end + 1;
                cleaned += ' ';
            } else {
                cleaned += text[i] == '(' || text[i] == ')' || text[i] == ',' ? ' ' : text[i];
            }
        }
        std::istringstream words(cleaned);
        std::string word;
        bool in_files = false;
        bool any = false;
        while (words >> word) {
            if (word == "GROUP" || word == "INPUT" || word == "AS_NEEDED") {
                in_files = true;
                continue;
            }
            if (!in_files || std::isupper(static_cast<unsigned char>(word[0])) != 0) {
                in_files = false;
                continue;
            }
            bool loaded = word.starts_with("-l") ? load_name(word.substr(2)) : load_path(word);
            if (!loaded) {
                return false;
            }
            any = true;
        }
        if (!any) {
            std::fprintf(stderr,
                         "alpine: '%s' is not an archive, a shared library or a linker "
                         "script\n",
                         path.c_str());
        }
        return any;
    }

    std::set<std::string> seen_;
};

int build_command(const std::vector<std::string>& args) {
    std::string input;
    std::string output;
    std::string emit = "exe";
    std::vector<std::string> objects;
    std::vector<std::string> libraries; // paths, or -l names
    library_loader loader;
    link::options link_options;
    std::string pipeline = "O0";
    std::optional<cpu> march;
    bool march_ok = true;
    hil::lower_options lower_options;
    for (usize i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (pipeline_option(a, pipeline) || march_option(a, march, march_ok) ||
            safety_option(a, lower_options, march_ok) ||
            target_option(a, lower_options.target, march_ok)) {
            continue;
        }
        if (a == "-o" && i + 1 < args.size()) {
            output = args[++i];
        } else if (a.starts_with("--emit=")) {
            emit = a.substr(7);
        } else if (a.starts_with("--soname=")) {
            link_options.soname = a.substr(9);
        } else if (a == "--strip") {
            link_options.strip = true;
        } else if (a == "-L" && i + 1 < args.size()) {
            loader.directories.push_back(args[++i]);
        } else if (a.starts_with("-L")) {
            loader.directories.push_back(a.substr(2));
        } else if (a.starts_with("-l") && a.size() > 2) {
            libraries.push_back(a);
        } else if (a.ends_with(".o")) {
            objects.push_back(a);
        } else if (a.ends_with(".a") || a.ends_with(".so") || a.find(".so.") != std::string::npos) {
            libraries.push_back(a);
        } else if (input.empty()) {
            input = a;
        } else {
            return usage();
        }
    }
    if (input.empty() || output.empty() ||
        (emit != "exe" && emit != "obj" && emit != "asm" && emit != "lib" && emit != "shared")) {
        return usage();
    }
    std::optional<std::string> text = read_file(input);
    if (!text) {
        std::fprintf(stderr, "alpine: cannot read '%s'\n", input.c_str());
        return 1;
    }
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer(input, std::move(*text));
    if (!march_ok) {
        return 1;
    }
    std::unique_ptr<lil::module> m = load(ctx, sources, file, diags, lower_options);
    if (m == nullptr) {
        std::fputs(diags.render().c_str(), stderr);
        return 1;
    }
    if (lower_options.target) {
        m->set_target(*lower_options.target);
    }
    bool aarch64 = m->target().arch == arch::aarch64;
    if (aarch64 && march) {
        std::fprintf(stderr, "alpine: -march selects x86-64 CPUs; it does not apply to AArch64\n");
        return 1;
    }
    if (march) {
        m->set_cpu(*march);
    }
    if (!optimize(*m, pipeline)) {
        return 1;
    }
    // -O1 and up also select the optimizing backend; --passes leaves it at O0.
    bool optimize_backend = pipeline.size() == 2 && pipeline[0] == 'O' && pipeline != "O0";
    codegen::options codegen_options;
    codegen_options.check_memory = lower_options.safety == hil::safety::full;
    codegen_options.opt = !optimize_backend  ? codegen::opt_level::o0
                          : pipeline == "O1" ? codegen::opt_level::o1
                          : pipeline == "O3" ? codegen::opt_level::o3
                          : pipeline == "Os" ? codegen::opt_level::os
                          : pipeline == "Oz" ? codegen::opt_level::oz
                                             : codegen::opt_level::o2;
    x86::compile_options backend;
    backend.optimize = optimize_backend;
    backend.size = pipeline == "Os" || pipeline == "Oz";
    backend.min_size = pipeline == "Oz";
    backend.schedule = pipeline == "O2" || pipeline == "O3";
    if (emit == "asm" && aarch64) {
        if (codegen_options.check_memory) {
            codegen::instrument_memory(*m);
        }
        codegen::lower_float_operations(*m);
        aarch64::compile_options a64;
        a64.optimize = optimize_backend;
        a64.size = backend.size;
        if (auto scalarized = aarch64::scalarize_vectors(*m); !scalarized) {
            std::fprintf(stderr, "alpine: %s\n", scalarized.error().c_str());
            return 1;
        }
        if (auto widened = codegen::lower_wide_integers(*m); !widened) {
            std::fprintf(stderr, "alpine: %s\n", widened.error().c_str());
            return 1;
        }
        aarch64::legalize_vectors(*m);
        auto machine = aarch64::select_instructions(*m, a64);
        if (!machine) {
            std::fprintf(stderr, "alpine: %s\n", machine.error().c_str());
            return 1;
        }
        std::string listing;
        for (auto& f : machine->functions) {
            auto r = optimize_backend ? mir::allocate_registers_linear(*f, aarch64::registers())
                                      : mir::allocate_registers_fast(*f, aarch64::registers());
            if (!r) {
                std::fprintf(stderr, "alpine: %s\n", r.error().c_str());
                return 1;
            }
            if (a64.optimize) {
                aarch64::optimize_machine_code(*f, a64);
            }
            aarch64::lower_frame(*f, a64);
        }
        if (a64.optimize && a64.size) {
            aarch64::outline_machine_code(*machine);
        }
        for (auto& f : machine->functions) {
            listing += aarch64::print(*machine, *f) + "\n";
        }
        std::vector<u8> bytes(listing.begin(), listing.end());
        return write_file(output, bytes, false) ? 0 : 1;
    }
    if (emit == "asm") {
        if (codegen_options.check_memory) {
            codegen::instrument_memory(*m);
        }
        codegen::lower_float_operations(*m);
        if (auto scalarized = x86::scalarize_vectors(*m); !scalarized) {
            std::fprintf(stderr, "alpine: %s\n", scalarized.error().c_str());
            return 1;
        }
        if (auto widened = codegen::lower_wide_integers(*m); !widened) {
            std::fprintf(stderr, "alpine: %s\n", widened.error().c_str());
            return 1;
        }
        x86::legalize_vectors(*m);
        auto machine = x86::select_instructions(*m, backend);
        if (!machine) {
            std::fprintf(stderr, "alpine: %s\n", machine.error().c_str());
            return 1;
        }
        std::string listing;
        for (auto& f : machine->functions) {
            auto r = optimize_backend ? x86::allocate_registers_linear(*f)
                                      : x86::allocate_registers_fast(*f);
            if (!r) {
                std::fprintf(stderr, "alpine: %s\n", r.error().c_str());
                return 1;
            }
            if (optimize_backend) {
                x86::optimize_machine_code(*f, backend);
                if (backend.schedule && !backend.size) {
                    x86::schedule_machine_code(*f);
                }
            }
            x86::lower_frame(*f);
        }
        if (backend.optimize && backend.size) {
            x86::outline_machine_code(*machine);
        }
        for (auto& f : machine->functions) {
            listing += x86::print(*machine, *f) + "\n";
        }
        std::vector<u8> bytes(listing.begin(), listing.end());
        return write_file(output, bytes, false) ? 0 : 1;
    }
    auto object = codegen::compile(*m, codegen_options);
    if (!object) {
        std::fprintf(stderr, "alpine: %s\n", object.error().c_str());
        return 1;
    }
    if (emit == "obj") {
        return write_file(output, obj::write_elf_relocatable(*object), false) ? 0 : 1;
    }
    if (emit == "lib") {
        // The compiled object first, then the extra objects as they are.
        std::vector<obj::archive_member> members;
        members.push_back({std::filesystem::path(input).stem().string() + ".o",
                           obj::write_elf_relocatable(*object)});
        for (const std::string& path : objects) {
            auto bytes = read_bytes(path);
            if (!bytes) {
                return 1;
            }
            members.push_back({std::filesystem::path(path).filename().string(), std::move(*bytes)});
        }
        // The float runtime goes along, so that any linker can resolve its calls.
        std::span<const obj::object_file> compiled(&*object, 1);
        if (codegen::needs_float_runtime(compiled)) {
            auto runtime = codegen::float_runtime(compiled);
            if (!runtime) {
                std::fprintf(stderr, "alpine: %s\n", runtime.error().c_str());
                return 1;
            }
            members.push_back({"alpine-rt-float.o", obj::write_elf_relocatable(*runtime)});
        }
        return write_file(output, obj::write_archive(members), false) ? 0 : 1;
    }
    std::vector<obj::object_file> inputs{std::move(*object)};
    for (const std::string& path : objects) {
        auto bytes = read_bytes(path);
        if (!bytes) {
            return 1;
        }
        auto parsed = obj::read_elf_relocatable(*bytes, path);
        if (!parsed) {
            std::fprintf(stderr, "alpine: %s\n", parsed.error().c_str());
            return 1;
        }
        inputs.push_back(std::move(*parsed));
    }
    loader.machine = m->target().arch;
    for (const std::string& library : libraries) {
        bool loaded = library.starts_with("-l") ? loader.load_name(library.substr(2))
                                                : loader.load_path(library);
        if (!loaded) {
            return 1;
        }
    }
    auto executable =
        emit == "shared"
            ? codegen::link_shared_library(inputs, link_options, loader.archives, loader.shared)
            : codegen::link_executable(inputs, link_options, "main", loader.archives,
                                       loader.shared);
    if (!executable) {
        std::fprintf(stderr, "alpine: link error: %s\n", executable.error().c_str());
        return 1;
    }
    if (!write_file(output, *executable, true)) {
        std::fprintf(stderr, "alpine: cannot write '%s'\n", output.c_str());
        return 1;
    }
    return 0;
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
        return run_function(*m, args, 2);
    }
    if (command == "opt") {
        std::string pipeline = "O1";
        std::optional<cpu> march;
        bool ok = true;
        for (usize i = 2; i < args.size(); ++i) {
            if (!pipeline_option(args[i], pipeline) && !march_option(args[i], march, ok)) {
                return usage();
            }
        }
        if (!ok) {
            return 1;
        }
        if (march) {
            m->set_cpu(*march);
        }
        if (!optimize(*m, pipeline)) {
            return 1;
        }
        std::fputs(lil::print(*m).c_str(), stdout);
        return 0;
    }
    return usage();
}

int hil_command(const std::vector<std::string>& args) {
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
    if (command == "fmt" || command == "check") {
        std::unique_ptr<hil::module> m = hil::parse(sources, file, diags);
        if (m == nullptr || (command == "check" && !hil::check(*m, diags))) {
            std::fputs(diags.render().c_str(), stderr);
            return 1;
        }
        if (command == "fmt") {
            std::fputs(hil::print(*m).c_str(), stdout);
        }
        return 0;
    }
    if (command != "lower" && command != "run") {
        return usage();
    }
    hil::lower_options options;
    std::vector<std::string> rest(args.begin(), args.begin() + 2);
    bool ok = true;
    for (usize i = 2; i < args.size(); ++i) {
        if (!safety_option(args[i], options, ok)) {
            rest.push_back(args[i]);
        }
    }
    if (!ok) {
        return 1;
    }
    std::unique_ptr<lil::module> m = hil::compile(ctx, sources, file, diags, options);
    if (m == nullptr) {
        std::fputs(diags.render().c_str(), stderr);
        return 1;
    }
    if (command == "lower") {
        std::fputs(lil::print(*m).c_str(), stdout);
        return 0;
    }
    return run_function(*m, rest, 2);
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
    if (args[0] == "build") {
        return build_command({args.begin() + 1, args.end()});
    }
    if (args[0] == "archive") {
        return archive_command({args.begin() + 1, args.end()});
    }
    if (args[0] == "lil") {
        return lil_command({args.begin() + 1, args.end()});
    }
    if (args[0] == "hil") {
        return hil_command({args.begin() + 1, args.end()});
    }
    return usage();
}
