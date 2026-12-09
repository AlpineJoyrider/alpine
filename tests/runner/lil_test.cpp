// Runs a LIL file test. The file's "; RUN:" line picks the mode:
//   ; RUN: print                 parse, verify, print; the printed text must also reparse to itself
//   ; RUN: verify-fail           parsing or verification must fail; output is the diagnostics
//   ; RUN: run @name [ints...]   parse, verify, interpret @name with integer arguments
// The output is then matched against the file's CHECK lines.

#include "../framework/filecheck.hpp"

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
};

std::unique_ptr<lil::module> load(context& ctx, source_manager& sources, u32 file,
                                  diagnostic_engine& diags) {
    auto m = lil::parse(ctx, sources, file, diags);
    if (m == nullptr) {
        return nullptr;
    }
    if (!lil::verify(*m, diags)) {
        return nullptr;
    }
    return m;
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

run_result run_interpreter(const std::string& path, const std::string& text,
                           const std::vector<std::string>& words) {
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer(path, text);
    auto m = load(ctx, sources, file, diags);
    if (m == nullptr) {
        return {false, diags.render()};
    }
    if (words.size() < 2 || !words[1].starts_with("@")) {
        return {false, "RUN: run needs a function, like '@main'"};
    }
    lil::function* f = m->find_function(words[1].substr(1));
    if (f == nullptr) {
        return {false, "no function " + words[1]};
    }
    std::vector<lil::rt_value> args;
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
    return {true, output};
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

    usize run = text.find("; RUN:");
    if (run == std::string::npos) {
        std::fprintf(stderr, "%s: no '; RUN:' line\n", path.c_str());
        return 2;
    }
    usize end = text.find('\n', run);
    std::vector<std::string> words =
        split_words(std::string_view(text).substr(run + 6, end - run - 6));
    if (words.empty()) {
        std::fprintf(stderr, "%s: empty RUN line\n", path.c_str());
        return 2;
    }

    run_result result;
    if (words[0] == "print") {
        result = run_print(path, text);
    } else if (words[0] == "verify-fail") {
        result = run_verify_fail(path, text);
    } else if (words[0] == "run") {
        result = run_interpreter(path, text, words);
    } else {
        std::fprintf(stderr, "%s: unknown RUN mode '%s'\n", path.c_str(), words[0].c_str());
        return 2;
    }
    if (!result.ok) {
        std::fprintf(stderr, "%s: FAILED\n%s\n", path.c_str(), result.output.c_str());
        return 1;
    }
    std::string report = alpine::test::filecheck(text, result.output);
    if (!report.empty()) {
        std::fprintf(stderr, "%s: %s\n--- output ---\n%s\n", path.c_str(), report.c_str(),
                     result.output.c_str());
        return 1;
    }
    return 0;
}
