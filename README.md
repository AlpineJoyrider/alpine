# Alpine

Alpine is a native code generation library written in C++23 with no dependencies. A frontend
hands Alpine a program in one of its intermediate languages, and Alpine optimizes it, generates
machine code for the chosen target, and links executables and libraries itself.

> **Status:** early development. Milestone 1 (the LIL core) is done: LIL types, IR, builder,
> text parser and printer, verifier and a checking interpreter. Milestone 2 adds the first
> native backend: x86-64 machine IR, an encoder, O0 code generation, ELF objects and a static
> linker that builds Linux executables. Milestone 3 adds HIL: a parser, type checker, printer
> and lowering to LIL. Milestone 4 completes x86-64 Linux: floats, 128-bit integers, structs
> by value under the C ABI, static archives, shared libraries and dynamic executables.
> Milestone 5 adds the optimizer: a pass manager with textual pipelines and `-O1`, mem2reg,
> SCCP, instruction combining, CSE, dead-code elimination, CFG simplification, a small inliner,
> and an O1 backend with linear-scan register allocation. Milestone 6, in progress, adds `-O2`,
> `-O3`, `-Os` and `-Oz`; so far SROA, GVN with partial redundancy elimination, dead store elimination, LICM, loop rotation and unswitching, jump threading, scalar evolution, induction variable simplification, loop unrolling, strength reduction, a cost-model inliner, interprocedural constant propagation, global and dead-argument optimization, function specialization, partial inlining, loop distribution and fusion, tail recursion elimination, loop and alias analyses, memory SSA (global dead store elimination and scalar promotion in LICM), an O2 backend (floats in xmm registers, division by constants, peephole rewrites, block placement and a machine scheduler), size optimization (branch relaxation and a machine outliner), SIMD vectors (lane instructions, SSE2 and AVX2 code generation with `-march`, and loop and SLP vectorizers), and a benchmark harness. See [the design](docs/design.md)
> for the full plan, [the HIL reference](docs/hil.md), [code generation](docs/codegen.md) and
> [optimization](docs/optimization.md).

## The layers

| Layer | What it is |
| --- | --- |
| **HIL** | A typed, C-like language for frontends and humans: `i32 x = 0;`, `^u8` pointers, slices, structs. |
| **LIL** | A target-independent SSA IR with block arguments instead of phi nodes. Optimizations run here. |
| **MIR** | Target-specific machine IR for instruction selection, register allocation and scheduling. |
| **Alpine assembly** | The text form of MIR: one modern syntax shared by every target. |

Every layer can be printed as text and parsed back exactly.

## HIL at a glance

```
struct Point {
    i32 x;
    i32 y;
}

Point add(Point a, Point b) {
    return Point{a.x + b.x, a.y + b.y};
}

export i32 main() {
    Point p = add(Point{1, 2}, Point{y: 10});
    return p.x + p.y;
}
```

The full language is described in [docs/hil.md](docs/hil.md).

## LIL at a glance

```
func @factorial(i64 %n) -> i64 {
entry:
    jmp loop(1, 1)
loop(i64 %i, i64 %acc):
    %done = icmp.sgt i64 %i, %n
    %next_acc = mul i64 %acc, %i
    %next_i = add.nsw i64 %i, 1
    br %done, exit, loop(%next_i, %next_acc)
exit:
    ret %acc
}
```

The full language is described in [docs/lil.md](docs/lil.md).

## Building

Alpine needs CMake 3.25 or newer and a C++23 compiler: GCC 14+, Clang 19+ (or Clang 17+ with
libc++), or MSVC 17.10+.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

## Using the command-line tool

```sh
alpine lil fmt program.lil              # parse, verify and pretty-print
alpine lil verify program.lil           # report errors only
alpine lil run program.lil @main 5      # interpret a function with integer arguments
alpine lil opt program.lil              # optimize at -O1 and print (or --passes=dce,...)

alpine hil fmt program.hil              # parse and print in canonical form
alpine hil check program.hil            # type-check and report errors
alpine hil lower program.hil            # print the LIL the program lowers to
alpine hil run program.hil main 5       # interpret a HIL function

alpine build examples/hello.hil -o hello              # compile and link an executable
alpine build examples/hello.hil -O1 -o hello          # optimize first (-O0 is the default)
alpine build program.hil -O3 -march=x86-64-v3 -o program  # also use AVX2 (256-bit vectors); or -march=native
alpine build program.lil helper.o -o program --strip  # link in other ELF objects, strip symbols
alpine build program.lil --emit=obj -o program.o      # write an ELF object file
alpine build program.lil --emit=asm -o program.s      # print the generated assembly
alpine build program.hil --target=aarch64-linux -o program  # an AArch64 Linux executable
alpine build program.hil libfoo.a -o program          # link against static libraries
alpine build library.hil --emit=lib -o liblibrary.a   # write a static library
alpine archive libfoo.a a.o b.o                       # bundle objects into a static library
alpine build program.hil -lc -o program               # a dynamic executable that uses libc
alpine build library.hil --emit=shared -lc --soname=libx.so -o libx.so   # a shared library
```

Executables are x86-64 Linux programs, or with `--target=aarch64-linux` AArch64 Linux programs
(run them on AArch64 Linux, or elsewhere with `qemu-aarch64`, adding `-L /usr/aarch64-linux-gnu`
for dynamic ones), static or dynamic when they use shared libraries. The entry point calls the exported LIL function `main`
(`export i32 main()` in HIL, `@main` in LIL), and its result becomes the exit status.

## Using the library

Compile HIL to LIL, then to an object file:

```cpp
#include "alpine/codegen/codegen.hpp"
#include "alpine/hil/lower.hpp"

alpine::context ctx;
alpine::source_manager sources;
alpine::diagnostic_engine diags(&sources);
alpine::u32 file = sources.add_buffer("demo.hil", "export i32 answer() { return 42; }");
auto m = alpine::hil::compile(ctx, sources, file, diags);  // null on errors: see diags.render()
auto object = alpine::codegen::compile(*m);                // an obj::object_file
```

Or build LIL directly:

```cpp
#include "alpine/context.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/interpreter.hpp"
#include "alpine/lil/verifier.hpp"

alpine::context ctx;
alpine::lil::module m(ctx, "demo");
auto& t = m.types();
const alpine::lil::type* params[] = {t.i32(), t.i32()};
auto* add = m.create_function("add", t.function(t.i32(), params));

alpine::lil::builder b(m);
b.set_insert_point(add->create_block("entry"));
b.ret(b.add(add->arg(0), add->arg(1)));

alpine::diagnostic_engine diags;
bool ok = alpine::lil::verify(m, diags);
```

## Repository layout

```
include/alpine/   public headers (support, target, hil, lil, opt, mir, x86, obj, link, codegen)
src/              library sources
tools/alpine/     the alpine command-line tool
examples/         small LIL programs
tests/unit/       unit tests (in-house test framework, no dependencies)
tests/hil/        HIL file tests: printing, lowering, errors, and programs run natively
tests/lil/        LIL file tests checked with a small FileCheck, and run natively
tests/native/     the LIL support library native test programs link against
tests/cli/        end-to-end tests of the command-line tool
bench/            benchmarks in HIL and C, and a script that times them
docs/             design notes and language references
```

## License

Apache License 2.0 with LLVM Exceptions. See [LICENSE](LICENSE).
