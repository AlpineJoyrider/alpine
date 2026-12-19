// Builds LIL directly with the C++ builder, the way a frontend that skips HIL uses Alpine:
// a loop with block parameters, a global string and a call to an external function. The
// module is verified, printed, run in the interpreter, compiled and linked. See docs/api.md.
//
//     build_lil <output>

#include "alpine/codegen/codegen.hpp"
#include "alpine/context.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/interpreter.hpp"
#include "alpine/lil/printer.hpp"
#include "alpine/lil/verifier.hpp"
#include "alpine/opt/pass.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

using namespace alpine;

/// func @factorial(i64 %n) -> i64, as a loop whose block parameters carry i and the product:
///
///     entry:                    jmp loop(1, 1)
///     loop(i64 %i, i64 %acc):   %done = icmp.sgt i64 %i, %n
///                               %next_acc = mul i64 %acc, %i
///                               %next_i = add.nsw i64 %i, 1
///                               br %done, exit, loop(%next_i, %next_acc)
///     exit:                     ret %acc
lil::function* build_factorial(lil::module& m) {
    lil::type_table& t = m.types();
    const lil::type* params[] = {t.i64()};
    lil::function* f =
        m.create_function("factorial", t.function(t.i64(), params), lil::linkage::internal);
    f->arg(0)->set_name("n");

    lil::basic_block* entry = f->create_block("entry");
    lil::basic_block* loop = f->create_block("loop");
    lil::basic_block* exit = f->create_block("exit");
    lil::block_param* i = loop->add_param(t.i64(), "i");
    lil::block_param* acc = loop->add_param(t.i64(), "acc");

    lil::builder b(m);
    b.set_insert_point(entry);
    lil::value* start[] = {b.int_const(t.i64(), 1), b.int_const(t.i64(), 1)};
    b.jmp({loop, start});

    b.set_insert_point(loop);
    lil::instruction* done = b.icmp(lil::int_predicate::sgt, i, f->arg(0), "done");
    lil::instruction* next_acc = b.binary(lil::opcode::mul, acc, i, 0, "next_acc");
    lil::instruction* next_i =
        b.binary(lil::opcode::add, i, b.int_const(t.i64(), 1), lil::flag::nsw, "next_i");
    lil::value* again[] = {next_i, next_acc};
    b.br(done, {exit}, {loop, again});

    b.set_insert_point(exit);
    b.ret(acc);
    return f;
}

/// export func @main() -> i32: writes a greeting through the runtime's alpine_rt_write and
/// returns factorial(5), 120, as the exit status.
lil::function* build_main(lil::module& m, lil::function* factorial) {
    lil::type_table& t = m.types();

    // const @greeting : [7 x i8] = c"hello!\n". Byte initializers must be owned by the module.
    lil::global_variable* greeting =
        m.create_global("greeting", t.array(t.i8(), 7), lil::linkage::internal, true);
    lil::initializer init;
    init.which = lil::initializer::kind::bytes;
    init.bytes = m.intern("hello!\n");
    greeting->set_initializer(init);

    // extern func @alpine_rt_write(i32, ptr, i64) -> i64, provided by Alpine's startup runtime.
    const lil::type* write_params[] = {t.i32(), t.ptr(), t.i64()};
    lil::function* write = m.create_function("alpine_rt_write", t.function(t.i64(), write_params),
                                             lil::linkage::external);

    lil::function* f = m.create_function("main", t.function(t.i32(), {}), lil::linkage::external);
    lil::builder b(m);
    b.set_insert_point(f->create_block("entry"));
    lil::value* write_args[] = {b.int_const(t.i32(), 1), greeting, b.int_const(t.i64(), 7)};
    b.call(write, write_args);
    lil::value* five[] = {b.int_const(t.i64(), 5)};
    lil::instruction* result = b.call(factorial, five, "result");
    b.ret(b.cast(lil::opcode::trunc, result, t.i32()));
    return f;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: build_lil <output>\n");
        return 2;
    }
    context ctx;
    // The target decides the data layout and the backend; it defaults to the host.
    lil::module m(ctx, "demo", *triple::parse("x86_64-linux"));
    lil::function* factorial = build_factorial(m);
    build_main(m, factorial);

    // The builder does not check types: always verify what you build.
    diagnostic_engine diags;
    if (!lil::verify(m, diags)) {
        std::fputs(diags.render().c_str(), stderr);
        return 1;
    }
    std::fputs(lil::print(m).c_str(), stdout);

    // Run factorial(20) in the interpreter, which checks for undefined behavior as it goes.
    lil::interpreter interp(m);
    lil::rt_value twenty = lil::rt_value::of(apint(64, 20));
    auto value = interp.call(*factorial, std::span(&twenty, 1));
    if (!value) {
        std::fprintf(stderr, "runtime error: %s\n", value.error().c_str());
        return 1;
    }
    std::printf("factorial(20) = %s\n", value->bits.to_string(10, true).c_str());

    // Optimize, compile and link.
    if (auto r = opt::default_pipeline(opt::level::o1).run(m); !r) {
        std::fprintf(stderr, "%s\n", r.error().c_str());
        return 1;
    }
    auto object = codegen::compile(m, {.opt = codegen::opt_level::o1});
    if (!object) {
        std::fprintf(stderr, "%s\n", object.error().c_str());
        return 1;
    }
    auto executable = codegen::link_executable(std::span(&*object, 1));
    if (!executable) {
        std::fprintf(stderr, "link error: %s\n", executable.error().c_str());
        return 1;
    }
    std::ofstream out(argv[1], std::ios::binary);
    out.write(reinterpret_cast<const char*>(executable->data()),
              static_cast<std::streamsize>(executable->size()));
    out.close();
    if (!out) {
        std::fprintf(stderr, "cannot write '%s'\n", argv[1]);
        return 1;
    }
    std::error_code ignored; // only POSIX systems have the execute bits
    std::filesystem::permissions(argv[1], std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::add, ignored);
    return 0;
}
