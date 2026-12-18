// Runs a LIL or HIL file test. The file's "; RUN:" line ("// RUN:" in HIL) picks the mode:
//   RUN: print                 parse, verify, print; the printed text must also reparse to itself
//                              (HIL: parse and print in canonical form)
//   RUN: lower                 HIL only: compile to LIL and print it
//   RUN: verify-fail           parsing, checking or verification must fail; output is the
//                              diagnostics ("fail" is the same)
//   RUN: run @name [ints...]   compile, verify, interpret @name with integer arguments
//                              (a HIL file with a "// SAFETY: checks" line is lowered with
//                              run-time safety checks)
//   RUN: memory-error @name    on x86-64 Linux, compile with the memory checks of safety=full
//                              (at -O0 and -O2), run natively, and match the error report
//   RUN: opt <pipeline>        run a pass pipeline (like "O1" or "dce,simplify-cfg"),
//                              verifying after each pass, and print the result
// A "TARGET: <triple>" line (like "// TARGET: aarch64-linux") compiles and runs the test for
// that target only, as for @cpu_has, whose features belong to one machine.
// The output is then matched against the file's CHECK lines.
//
// On x86-64 Linux, "run" tests are also compiled to a native executable and run, and the
// native output must equal the interpreter's output exactly (differential testing). Every
// "run" test is then repeated after the -O1, -O2, -O3, -Os and -Oz pipelines, interpreted and
// native, and must print the same output, unless the unoptimized run hit undefined behavior
// or another error.
//
// Where AArch64 code can run (on an AArch64 Linux host, or under qemu-aarch64, which CMake
// finds as ALPINE_TEST_QEMU_AARCH64), every "run" and "memory-error" test is also compiled
// for aarch64-linux at each level and must print the same again.

#include "../framework/filecheck.hpp"

#include "alpine/codegen/codegen.hpp"
#include "alpine/context.hpp"
#include "alpine/hil/lower.hpp"
#include "alpine/hil/parser.hpp"
#include "alpine/hil/printer.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/interpreter.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/printer.hpp"
#include "alpine/lil/verifier.hpp"
#include "alpine/opt/pass.hpp"

#include <cstdio>
#include <filesystem>
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#define ALPINE_NATIVE_TESTS 1
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace alpine;

std::vector<std::string> split_words(std::string_view text) {
    std::vector<std::string> words;
    std::istringstream in{std::string(text)};
    std::string word;
    while (in >> word) {
        words.push_back(word);
    }
    return words;
}

struct run_result {
    bool ok = true;
    std::string output;
    bool program_error = false; ///< run: the program itself failed (a trap, or UB)
};

bool is_hil(std::string_view path) {
    return path.ends_with(".hil");
}

/// The target a test's "TARGET:" line names, if it has one.
std::optional<triple> test_target(std::string_view text) {
    for (std::string_view marker : {"// TARGET:", "; TARGET:"}) {
        usize at = text.find(marker);
        if (at != std::string_view::npos) {
            usize start = at + marker.size();
            usize end = text.find('\n', start);
            std::string name(text.substr(start, end - start));
            name.erase(0, name.find_first_not_of(' '));
            name.erase(name.find_last_not_of(" \r") + 1);
            return triple::parse(name);
        }
    }
    return std::nullopt;
}

/// Parses a LIL file, or compiles a HIL file, to verified LIL, for target when given, and
/// otherwise for the test's "TARGET:" line, if it has one.
std::unique_ptr<lil::module> load(context& ctx, source_manager& sources, u32 file,
                                  diagnostic_engine& diags,
                                  std::optional<triple> target = std::nullopt) {
    if (!target) {
        target = test_target(sources.text(file));
    }
    if (is_hil(sources.name(file))) {
        // "// SAFETY: checks" anywhere in a HIL test lowers it with run-time checks.
        hil::lower_options options;
        options.target = target;
        if (sources.text(file).find("// SAFETY: checks") != std::string_view::npos) {
            options.safety = hil::safety::checks;
        }
        return hil::compile(ctx, sources, file, diags, options);
    }
    auto m = lil::parse(ctx, sources, file, diags);
    if (m == nullptr) {
        return nullptr;
    }
    if (target) {
        m->set_target(*target);
    }
    if (!lil::verify(*m, diags)) {
        return nullptr;
    }
    return m;
}

/// The AArch64 Linux target, for the runs that compile tests for it.
[[maybe_unused]] triple aarch64_linux() {
    triple t;
    t.arch = arch::aarch64;
    t.os = operating_system::linux;
    return t;
}

/// Whether executables for a machine can run here: natively, or for AArch64 under qemu.
[[maybe_unused]] bool can_run(arch a) {
#if defined(__x86_64__)
    if (a == arch::x86_64) {
        return true;
    }
#elif defined(__aarch64__)
    if (a == arch::aarch64) {
        return true;
    }
#endif
#ifdef ALPINE_TEST_QEMU_AARCH64
    return a == arch::aarch64;
#else
    return false;
#endif
}

/// The command prefix that runs an executable for machine a.
[[maybe_unused]] std::string runner_for(arch a) {
#if defined(ALPINE_TEST_QEMU_AARCH64) && !defined(__aarch64__)
    if (a == arch::aarch64) {
        return "'" + std::string(ALPINE_TEST_QEMU_AARCH64) + "' ";
    }
#endif
    (void)a;
    return "";
}

run_result run_print(const std::string& path, const std::string& text) {
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer(path, text);
    auto m = load(ctx, sources, file, diags);
    if (m == nullptr) {
        return {false, diags.render()};
    }
    std::string printed = lil::print(*m);
    u32 again = sources.add_buffer(path + " (printed)", printed);
    auto reparsed = load(ctx, sources, again, diags);
    if (reparsed == nullptr) {
        return {false, "printed output does not parse:\n" + diags.render() + printed};
    }
    std::string reprinted = lil::print(*reparsed);
    if (reprinted != printed) {
        return {false,
                "printing is not stable:\n--- first\n" + printed + "--- second\n" + reprinted};
    }
    return {true, printed};
}

/// HIL: prints the parsed file, and checks that the output parses and prints the same.
run_result run_hil_fmt(const std::string& path, const std::string& text) {
    source_manager sources;
    diagnostic_engine diags(&sources);
    auto m = hil::parse(sources, sources.add_buffer(path, text), diags);
    if (m == nullptr) {
        return {false, diags.render()};
    }
    std::string printed = hil::print(*m);
    auto again = hil::parse(sources, sources.add_buffer(path + " (printed)", printed), diags);
    if (again == nullptr) {
        return {false, "printed output does not parse:\n" + diags.render() + printed};
    }
    std::string reprinted = hil::print(*again);
    if (reprinted != printed) {
        return {false,
                "printing is not stable:\n--- first\n" + printed + "--- second\n" + reprinted};
    }
    return {true, printed};
}

/// HIL: lowers the file and prints the LIL, which must parse back.
run_result run_hil_lower(const std::string& path, const std::string& text) {
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    auto m = load(ctx, sources, sources.add_buffer(path, text), diags);
    if (m == nullptr) {
        return {false, diags.render()};
    }
    std::string printed = lil::print(*m);
    context ctx2;
    if (load(ctx2, sources, sources.add_buffer(path + ".lil", printed), diags) == nullptr) {
        return {false, "the lowered LIL does not parse:\n" + diags.render() + printed};
    }
    return {true, printed};
}

/// Runs a pass pipeline, verifying after each pass, and prints the module.
run_result run_opt(const std::string& path, const std::string& text,
                   const std::vector<std::string>& words) {
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    auto m = load(ctx, sources, sources.add_buffer(path, text), diags);
    if (m == nullptr) {
        return {false, diags.render()};
    }
    std::string pipeline;
    for (usize i = 1; i < words.size(); ++i) {
        pipeline += words[i];
    }
    auto passes = opt::parse_pipeline(pipeline);
    if (!passes) {
        return {false, passes.error()};
    }
    passes->set_verify_each(true);
    if (auto r = passes->run(*m); !r) {
        return {false, r.error()};
    }
    std::string printed = lil::print(*m);
    context ctx2;
    if (load(ctx2, sources, sources.add_buffer(path + " (optimized)", printed), diags) == nullptr) {
        return {false, "the optimized LIL does not parse:\n" + diags.render() + printed};
    }
    return {true, printed};
}

run_result run_verify_fail(const std::string& path, const std::string& text) {
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer(path, text);
    auto m = load(ctx, sources, file, diags);
    if (m != nullptr) {
        return {false, "expected an error, but the module is valid"};
    }
    return {true, diags.render()};
}

#ifdef ALPINE_NATIVE_TESTS
/// Compiles m with a wrapper that calls f with args and prints the result like the
/// interpreter runner does, links it with the support library, runs it and returns its output.
std::optional<std::string> run_native(lil::module& m, lil::function& f,
                                      const std::vector<apint>& args, std::string_view level,
                                      std::string& error, bool check_memory = false) {
    const lil::type* result = f.return_type();
    if (!result->is_void() && !(result->is_integer() && result->integer_width() <= 64)) {
        return std::nullopt; // not comparable yet
    }
    if (!can_run(m.target().arch) ||
        (m.target().arch == arch::x86_64 && m.cpu().level > cpu::host().level)) {
        return std::nullopt; // the host cannot run the code
    }
    lil::type_table& t = m.types();
    lil::function* wrapper =
        m.create_function("alpine_test_main", t.function(t.i32(), {}), lil::linkage::external);
    lil::builder b(m);
    b.set_insert_point(wrapper->create_block("entry"));
    std::vector<lil::value*> values;
    for (usize i = 0; i < args.size(); ++i) {
        values.push_back(b.int_const(f.arg(i)->ty(), args[i]));
    }
    lil::instruction* call = b.call(&f, values);
    if (result->is_void()) {
        b.call(m.create_function("alpine_test_result_void", t.function(t.void_type(), {})), {});
    } else {
        lil::value* wide = call;
        if (result->integer_width() < 64) {
            wide = b.cast(result->integer_width() == 1 ? lil::opcode::zext : lil::opcode::sext,
                          call, t.i64());
        }
        const lil::type* params[] = {t.i64()};
        lil::value* print_args[] = {wide};
        b.call(m.create_function("alpine_test_result", t.function(t.void_type(), params)),
               print_args);
    }
    b.ret(b.int_const(t.i32(), 0));

    codegen::options options;
    options.opt = level == "O0"   ? codegen::opt_level::o0
                  : level == "O1" ? codegen::opt_level::o1
                  : level == "O3" ? codegen::opt_level::o3
                  : level == "Os" ? codegen::opt_level::os
                  : level == "Oz" ? codegen::opt_level::oz
                                  : codegen::opt_level::o2;
    options.check_memory = check_memory;
    auto object = codegen::compile(m, options);
    if (!object) {
        if (object.error().find("does not support") != std::string::npos) {
            return std::nullopt; // a feature the backend does not have yet
        }
        error = "native compile failed: " + object.error();
        return std::nullopt;
    }
    context support_ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    std::ifstream in(std::string(ALPINE_TEST_SUPPORT_DIR) + "/support.lil");
    std::stringstream buffer;
    buffer << in.rdbuf();
    u32 file = sources.add_buffer("support.lil", buffer.str());
    auto support = load(support_ctx, sources, file, diags, m.target());
    if (support == nullptr) {
        error = "support library failed to load:\n" + diags.render();
        return std::nullopt;
    }
    auto support_object = codegen::compile(*support);
    if (!support_object) {
        error = "support library failed to compile: " + support_object.error();
        return std::nullopt;
    }
    std::vector<obj::object_file> objects{std::move(*object), std::move(*support_object)};
    auto exe = codegen::link_executable(objects, {}, "alpine_test_main");
    if (!exe) {
        error = "native link failed: " + exe.error();
        return std::nullopt;
    }
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("alpine-test-" + std::to_string(::getpid()) + "-" + std::string(f.name()) + "-" +
         (m.target().arch == arch::aarch64 ? "aarch64" : "x86_64"));
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(exe->data()),
                  static_cast<std::streamsize>(exe->size()));
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::add);
    std::string output;
    // exec: no shell message on a signal. The CPU limit stops miscompiled infinite loops.
    // Standard error too: the memory checks of safety=full report there.
    // No core dumps: a failed safety=full check traps, and dumping takes long where a core
    // handler is installed.
    std::string command = "ulimit -t 20; ulimit -c 0; exec " + runner_for(m.target().arch) + "'" +
                          path.string() + "' 2>&1";
    FILE* pipe = ::popen(command.c_str(), "r");
    if (pipe == nullptr) {
        error = "cannot run the native executable";
        return std::nullopt;
    }
    char chunk[4096];
    usize n = 0;
    while ((n = std::fread(chunk, 1, sizeof(chunk), pipe)) > 0) {
        output.append(chunk, n);
    }
    int status = ::pclose(pipe);
    std::filesystem::remove(path);
    // qemu reports the signal that ends the program on standard error; the line below says it.
    for (usize at = output.find("qemu: uncaught target signal"); at != std::string::npos;
         at = output.find("qemu: uncaught target signal", at)) {
        usize end = output.find('\n', at);
        output.erase(at, end == std::string::npos ? std::string::npos : end + 1 - at);
    }
    if (WIFSIGNALED(status)) {
        // A trap is ud2 on x86-64, which raises SIGILL, and brk on AArch64, which raises
        // SIGTRAP; both are reported as SIGILL so the tests can expect one signal.
        int signal = WTERMSIG(status);
        if (m.target().arch == arch::aarch64 && signal == SIGTRAP) {
            signal = SIGILL;
        }
        output += "error: killed by signal " + std::to_string(signal) + "\n";
    } else if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        output += "error: exit code " + std::to_string(WEXITSTATUS(status)) + "\n";
    }
    return output;
}
#endif

/// Interprets (and on x86-64 Linux also runs natively) the function a "run" line names, after
/// running pipeline over the module.
run_result run_once(const std::string& path, const std::string& text,
                    const std::vector<std::string>& words, std::string_view pipeline,
                    std::optional<cpu> march = std::nullopt, bool check_memory = false,
                    std::optional<triple> target = std::nullopt) {
    (void)check_memory; // only native runs check memory
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer(path, text);
    auto m = load(ctx, sources, file, diags, target);
    if (m == nullptr) {
        return {false, diags.render()};
    }
    if (words.size() < 2) {
        return {false, "RUN: run needs a function, like '@main'"};
    }
    std::string name = words[1].starts_with("@") ? words[1].substr(1) : words[1];
    lil::function* f = m->find_function(name);
    if (f == nullptr) {
        return {false, "no function " + words[1]};
    }
    // The function the test calls is an entry point: the optimizer must keep it.
    f->set_linkage(lil::linkage::external);
    if (march) {
        m->set_cpu(*march);
    }
    auto passes = opt::parse_pipeline(pipeline);
    if (!passes) {
        return {false, passes.error()};
    }
    passes->set_verify_each(true);
    if (auto r = passes->run(*m); !r) {
        return {false, r.error()};
    }
    std::vector<lil::rt_value> args;
    std::vector<apint> raw_args;
    for (usize i = 2; i < words.size(); ++i) {
        usize index = i - 2;
        if (index >= f->args().size() || !f->arg(index)->ty()->is_integer()) {
            return {false, "argument " + words[i] + " does not match an integer parameter"};
        }
        auto v = apint::parse(words[i], f->arg(index)->ty()->integer_width());
        if (!v) {
            return {false, "bad integer argument " + words[i]};
        }
        args.push_back(lil::rt_value::of(*v));
        raw_args.push_back(*v);
    }

    std::string output;
    lil::interpreter interp(*m);
    interp.register_external(
        "print_i64",
        [&output](lil::interpreter&,
                  std::span<const lil::rt_value> a) -> std::expected<lil::rt_value, std::string> {
            output +=
                "print: " + (a[0].poison ? std::string("poison") : a[0].bits.to_string(10, true)) +
                "\n";
            return lil::rt_value::of(apint::zero(1));
        });
    interp.register_external("putchar",
                             [&output](lil::interpreter&, std::span<const lil::rt_value> a)
                                 -> std::expected<lil::rt_value, std::string> {
                                 output += static_cast<char>(a[0].bits.low_u64());
                                 return a[0];
                             });
    auto result = interp.call(*f, args);
    if (!result) {
        output += "error: " + result.error() + "\n";
    } else if (f->return_type()->is_void()) {
        output += "result: void\n";
    } else if (result->poison) {
        output += "result: poison\n";
    } else if (f->return_type()->is_float()) {
        output += "result: " +
                  std::to_string(decode_float(f->return_type()->float_kind(), result->bits)) + "\n";
    } else {
        output += "result: " + result->bits.to_string(10, true) + "\n";
    }

#ifdef ALPINE_NATIVE_TESTS
    // Undefined behavior such as branching on poison has no defined native behavior.
    bool comparable = result.has_value() || result.error().find("poison") == std::string::npos;
    if (comparable) {
        std::string error;
        std::optional<std::string> native =
            run_native(*m, *f, raw_args, pipeline, error, check_memory);
        if (!error.empty()) {
            return {false, error};
        }
        if (native) {
            bool interpreter_error = !result.has_value();
            bool native_error = native->find("error: ") != std::string::npos;
            std::string expected = output;
            if (interpreter_error) {
                // Errors are worded differently; both sides must fail after the same output.
                expected = output.substr(0, output.rfind("error: "));
                *native = native->substr(0, native->rfind("error: "));
            }
            if (interpreter_error != native_error || expected != *native) {
                return {false, "native output differs from the interpreter:\n--- interpreter\n" +
                                   output + "--- native\n" + *native};
            }
        }
    }
#endif
    return {true, output, !result.has_value()};
}

/// Runs a "run" test compiled for AArch64 at every level and with the memory checks, natively
/// or under qemu (only interpreted, for a test that names the target, when neither can run
/// it); each must print what plain printed.
run_result run_aarch64_variants(const std::string& path, const std::string& text,
                                const std::vector<std::string>& words, const run_result& plain) {
    bool target_only = test_target(text).has_value();
    // The same program for AArch64, at every level and with the memory checks; the
    // interpreter runs each too, as lowering HIL for AArch64 reads va_list differently.
    if (can_run(arch::aarch64) || target_only) {
        struct variant {
            std::string_view level;
            bool check_memory;
        };
        for (variant v : {variant{"O0", false}, variant{"O1", false}, variant{"O2", false},
                          variant{"O3", false}, variant{"Os", false}, variant{"Oz", false},
                          variant{"O0", true}, variant{"O2", true}}) {
            std::string variant_flag = "--target=aarch64-linux -" + std::string(v.level) +
                                       (v.check_memory ? " with memory checks" : "");
            run_result r =
                run_once(path, text, words, v.level, std::nullopt, v.check_memory, aarch64_linux());
            if (!r.ok) {
                return {false, "after " + variant_flag + ": " + r.output};
            }
            if (r.output != plain.output) {
                return {false, "output after " + variant_flag + " differs:\n--- unoptimized\n" +
                                   plain.output + "--- " + variant_flag + "\n" + r.output};
            }
        }
    }
    return plain;
}

/// Runs the program unoptimized, then after -O1, -O2, -O3, -Os and -Oz, and after -O3 for
/// x86-64-v3 (256-bit AVX2 vectors); every run must print the same.
run_result run_interpreter(const std::string& path, const std::string& text,
                           const std::vector<std::string>& words) {
    // A "TARGET:" line limits the test to one target (as for @cpu_has, whose features differ).
    std::optional<triple> fixed = test_target(text);
    bool aarch64_only = fixed && fixed->arch == arch::aarch64;
    run_result plain = run_once(path, text, words, "O0", std::nullopt, false,
                                aarch64_only ? std::optional(aarch64_linux()) : fixed);
    if (!plain.ok || plain.program_error) {
        return plain; // after an error (perhaps undefined behavior) any output is allowed
    }
    if (aarch64_only) {
        return run_aarch64_variants(path, text, words, plain);
    }
    for (std::string_view level : {"O1", "O2", "O3", "Os", "Oz"}) {
        std::string flag = "-" + std::string(level);
        run_result optimized = run_once(path, text, words, level, std::nullopt, false, fixed);
        if (!optimized.ok) {
            return {false, "after " + flag + ": " + optimized.output};
        }
        if (optimized.output != plain.output) {
            return {false, "output after " + flag + " differs:\n--- unoptimized\n" + plain.output +
                               "--- " + flag + "\n" + optimized.output};
        }
    }
    std::string flag = "-O3 -march=x86-64-v3";
    run_result wide = run_once(path, text, words, "O3", cpu{3}, false, fixed);
    if (!wide.ok) {
        return {false, "after " + flag + ": " + wide.output};
    }
    if (wide.output != plain.output) {
        return {false, "output after " + flag + " differs:\n--- unoptimized\n" + plain.output +
                           "--- " + flag + "\n" + wide.output};
    }
#ifdef ALPINE_NATIVE_TESTS
    // The memory checks of safety=full must not report a correct program.
    for (std::string_view level : {"O0", "O2"}) {
        std::string checked = "-" + std::string(level) + " with memory checks";
        run_result r = run_once(path, text, words, level, std::nullopt, true, fixed);
        if (!r.ok) {
            return {false, "after " + checked + ": " + r.output};
        }
        if (r.output != plain.output) {
            return {false, "output after " + checked + " differs:\n--- unoptimized\n" +
                               plain.output + "--- " + checked + "\n" + r.output};
        }
    }
    if (!fixed) {
        run_result a64 = run_aarch64_variants(path, text, words, plain);
        if (!a64.ok) {
            return a64;
        }
    }
#endif
    return plain;
}

/// "RUN: memory-error @name": compiles the program with the memory checks of safety=full at
/// -O0 and -O2, runs it natively, and returns what it printed (the report included), which
/// must end in the trap. Each level's output must match the CHECK lines.
run_result run_memory_error(const std::string& path, const std::string& text,
                            const std::vector<std::string>& words) {
#ifdef ALPINE_NATIVE_TESTS
    std::string first;
    std::vector<std::pair<std::string_view, std::optional<triple>>> runs;
    for (std::string_view level : {"O0", "O2"}) {
        if (can_run(arch::x86_64)) {
            runs.emplace_back(level, std::nullopt);
        }
        if (can_run(arch::aarch64)) {
            runs.emplace_back(level, aarch64_linux());
        }
    }
    for (const auto& [level, target] : runs) {
        context ctx;
        source_manager sources;
        diagnostic_engine diags(&sources);
        u32 file = sources.add_buffer(path, text);
        auto m = load(ctx, sources, file, diags, target);
        if (m == nullptr) {
            return {false, diags.render()};
        }
        if (words.size() < 2) {
            return {false, "RUN: memory-error needs a function, like '@main'"};
        }
        std::string name = words[1].starts_with("@") ? words[1].substr(1) : words[1];
        lil::function* f = m->find_function(name);
        if (f == nullptr || !f->args().empty()) {
            return {false, "no function " + words[1] + " without parameters"};
        }
        f->set_linkage(lil::linkage::external);
        auto passes = opt::parse_pipeline(level);
        if (!passes) {
            return {false, passes.error()};
        }
        passes->set_verify_each(true);
        if (auto r = passes->run(*m); !r) {
            return {false, r.error()};
        }
        std::string error;
        std::optional<std::string> output = run_native(*m, *f, {}, level, error, true);
        if (!error.empty() || !output) {
            return {false, error.empty() ? "the program cannot run natively" : error};
        }
        std::string where = "at -" + std::string(level) + (target ? " for AArch64" : "");
        if (output->find("error: killed by signal") == std::string::npos) {
            return {false, where + ", the program did not trap:\n" + *output};
        }
        std::string report = alpine::test::filecheck(text, *output, is_hil(path) ? "//" : ";");
        if (first.empty()) {
            first = *output;
        } else if (!report.empty()) {
            return {false, where + ": " + report + "\n" + *output};
        }
    }
    return {true, first};
#else
    (void)path;
    (void)words;
    // Without native code there is nothing to check; pass the CHECK lines through.
    return {true, text};
#endif
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: lil-test <file.lil>\n");
        return 2;
    }
    std::string path = argv[1];
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "cannot open %s\n", path.c_str());
        return 2;
    }
    std::stringstream buffer;
    buffer << in.rdbuf();
    std::string text = buffer.str();

    std::string comment = is_hil(path) ? "//" : ";";
    std::string marker = comment + " RUN:";
    usize run = text.find(marker);
    if (run == std::string::npos) {
        std::fprintf(stderr, "%s: no '%s' line\n", path.c_str(), marker.c_str());
        return 2;
    }
    usize end = text.find('\n', run);
    std::vector<std::string> words =
        split_words(std::string_view(text).substr(run + marker.size(), end - run - marker.size()));
    if (words.empty()) {
        std::fprintf(stderr, "%s: empty RUN line\n", path.c_str());
        return 2;
    }

    run_result result;
    if (words[0] == "print" && is_hil(path)) {
        result = run_hil_fmt(path, text);
    } else if (words[0] == "lower") {
        result = run_hil_lower(path, text);
    } else if (words[0] == "print") {
        result = run_print(path, text);
    } else if (words[0] == "verify-fail" || words[0] == "fail") {
        result = run_verify_fail(path, text);
    } else if (words[0] == "run") {
        result = run_interpreter(path, text, words);
    } else if (words[0] == "memory-error") {
        result = run_memory_error(path, text, words);
    } else if (words[0] == "opt") {
        result = run_opt(path, text, words);
    } else {
        std::fprintf(stderr, "%s: unknown RUN mode '%s'\n", path.c_str(), words[0].c_str());
        return 2;
    }
    if (!result.ok) {
        std::fprintf(stderr, "%s: FAILED\n%s\n", path.c_str(), result.output.c_str());
        return 1;
    }
    std::string report = alpine::test::filecheck(text, result.output, comment);
    if (!report.empty()) {
        std::fprintf(stderr, "%s: %s\n--- output ---\n%s\n", path.c_str(), report.c_str(),
                     result.output.c_str());
        return 1;
    }
    return 0;
}
