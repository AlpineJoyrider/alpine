# Alpine

Alpine is a native code generation library written in C++23 with no dependencies. A frontend
hands Alpine a program in one of its intermediate languages, and Alpine checks it, optimizes
it, generates machine code for x86-64 or AArch64, and links executables and libraries itself:
no assembler, linker or C compiler needed.

```sh
alpine build examples/hello.hil -O2 -o hello && ./hello
alpine build examples/hello.hil -O2 --target=aarch64-linux -o hello-arm64
```

## What works today

| Area | Status |
| --- | --- |
| **Languages** | HIL (a typed, C-like language for frontends) and LIL (a target-independent SSA IR), each with a parser, printer, checker or verifier, and a lossless text form. A C++ builder for LIL and a public syntax tree for HIL. |
| **Backends** | x86-64 Linux and AArch64 Linux, both complete: every LIL type and operation, the SysV and AAPCS64 C ABIs (structs, unions and arrays by value, variadic functions), checked against GCC. |
| **Types** | Integers of every width from `i1` to `i65535` (up to 128 bits in registers, wider ones as 64-bit limbs laid out like C's `_BitInt`), `f16`, `bf16`, `f32`, `f64` and `f128`, pointers, structs, packed structs, unions, arrays, and SIMD vectors of any shape. |
| **Vectors** | First-class `<N x T>` vectors: SSE2, AVX2 with `-march=x86-64-v3`, and Advanced SIMD on AArch64; other shapes are split into lanes. Loop and SLP vectorizers. |
| **Optimizer** | A pass manager with textual pipelines and `-O0`, `-O1`, `-O2`, `-O3`, `-Os` and `-Oz`: SROA, mem2reg, SCCP and IPSCCP, instcombine, GVN with PRE, DSE on memory SSA, LICM, loop rotation, unswitching, unrolling, distribution and fusion, induction variables, strength reduction, a cost-model inliner, partial inlining, function specialization, and more. |
| **Backend optimization** | Linear-scan register allocation, peephole rewrites, block placement, a machine scheduler (x86-64), branch relaxation, and a machine outliner for size, on both targets. |
| **Safety** | `safety=none`, `checks` (overflow, bounds and null traps) and `full`, which adds AddressSanitizer-style shadow-memory checks through Alpine's own runtime. |
| **Objects and linking** | ELF objects, static archives, a linker for static and dynamic executables and shared libraries, with PLT/GOT, copy relocations and symbol versioning. Links objects from GCC and Clang and against the system's shared libraries. |
| **Runtime** | Alpine's own startup code and system-call wrappers, a float runtime (f128, `frem`, wide-integer division) and a memory runtime, written in LIL and linked in only when needed. |
| **Interpreter** | A LIL interpreter that detects undefined behavior, used for compile-time evaluation and as the reference the native code is tested against. |

Not there yet: macOS, Windows and RISC-V targets, a JIT, debug information, LTO, the C API,
and an assembler for Alpine assembly. The [design](docs/design.md) records the whole plan and
which parts are done.

## The layers

| Layer | What it is |
| --- | --- |
| **HIL** | A typed, C-like language for frontends and humans: `i32 x = 0;`, `^u8` pointers, slices, structs, enums, vectors. |
| **LIL** | A target-independent SSA IR with block arguments instead of phi nodes. Optimizations run here. |
| **MIR** | Target-specific machine IR for instruction selection, register allocation and scheduling. |
| **Alpine assembly** | The text form of MIR: one modern syntax shared by every target (output only, for now). |

### HIL at a glance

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

### LIL at a glance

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
libc++), or MSVC 17.10+. The library builds on Linux, macOS and Windows; the programs it
generates run on Linux.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

| CMake option | Default | Meaning |
| --- | --- | --- |
| `ALPINE_BUILD_TESTS` | on when top level | The test suite. |
| `ALPINE_BUILD_TOOLS` | on when top level | The `alpine` command-line tool. |
| `ALPINE_WARNINGS_AS_ERRORS` | off | `-Werror` / `/WX`. |

On Linux, the tests also run every native test for AArch64 when `qemu-aarch64` is installed,
and the C ABI tests use the system C compiler (and `aarch64-linux-gnu-gcc` for AArch64).

## Using the command-line tool

```sh
alpine lil fmt program.lil              # parse, verify and pretty-print
alpine lil verify program.lil           # report errors only
alpine lil run program.lil @main 5      # interpret a function with integer arguments
alpine lil opt program.lil -O2          # optimize and print (default -O1; or --passes=dce,...)

alpine hil fmt program.hil              # parse and print in canonical form
alpine hil check program.hil            # type-check and report errors
alpine hil lower program.hil            # print the LIL the program lowers to
alpine hil run program.hil main 5       # interpret a HIL function

alpine build examples/hello.hil -o hello              # compile and link an executable (-O0)
alpine build program.hil -O2 -o program               # optimize: -O1, -O2, -O3, -Os or -Oz
alpine build program.hil -O3 -march=x86-64-v3 -o p    # also use AVX2 (256-bit vectors); or -march=native
alpine build program.hil --safety=checks -o program   # trap on overflow, bad indexes and null
alpine build program.hil --safety=full -o program     # also check every memory access
alpine build program.hil --target=aarch64-linux -o p  # an AArch64 Linux executable
alpine build program.lil helper.o -o program --strip  # link in other ELF objects, strip symbols
alpine build program.lil --emit=obj -o program.o      # write an ELF object file
alpine build program.lil --emit=asm -o program.s      # print the generated assembly
alpine build program.hil libfoo.a -o program          # link against static libraries
alpine build library.hil --emit=lib -o liblibrary.a   # write a static library
alpine archive libfoo.a a.o b.o                       # bundle objects into a static library
alpine build program.hil -lc -o program               # a dynamic executable that uses libc
alpine build library.hil --emit=shared -lc --soname=libx.so -o libx.so   # a shared library
```

Executables are x86-64 Linux programs, or with `--target=aarch64-linux` AArch64 Linux programs
(run them on AArch64 Linux, or elsewhere with `qemu-aarch64`, adding `-L /usr/aarch64-linux-gnu`
for dynamic ones), static, or dynamic when they use shared libraries. The entry point calls
the exported function `main` (`export i32 main()` in HIL, `@main` in LIL), and its result
becomes the exit status. Programs can write output without a C library through the runtime's
`alpine_rt_write`, as `examples/hello.hil` does.

## Using the library

The whole pipeline is a public C++ API. Compiling HIL text to an executable:

```cpp
#include "alpine/codegen/codegen.hpp"
#include "alpine/hil/lower.hpp"
#include "alpine/opt/pass.hpp"

alpine::context ctx;
alpine::source_manager sources;
alpine::diagnostic_engine diags(&sources);
alpine::u32 file = sources.add_buffer("demo.hil", "export i32 main() { return 42; }");

auto m = alpine::hil::compile(ctx, sources, file, diags);    // null on errors: see diags.render()
alpine::opt::default_pipeline(alpine::opt::level::o2).run(*m);
auto object = alpine::codegen::compile(*m, {.opt = alpine::codegen::opt_level::o2});
auto executable = alpine::codegen::link_executable(std::span(&*object, 1));   // ELF bytes
```

**[docs/api.md](docs/api.md)** is the guide to the API: generating HIL text, building HIL
trees or LIL in C++, the interpreter, writing passes, code generation, linking, and pitfalls.
The programs in [examples/api](examples/api) are complete, tested versions of its examples.

## Documentation

| Document | Contents |
| --- | --- |
| [docs/api.md](docs/api.md) | How to use Alpine as a library. |
| [docs/hil.md](docs/hil.md) | The HIL language reference. |
| [docs/lil.md](docs/lil.md) | The LIL language reference. |
| [docs/optimization.md](docs/optimization.md) | The pass manager, analyses, every pass and the pipelines. |
| [docs/codegen.md](docs/codegen.md) | The backends, objects, the linker and the runtimes. |
| [docs/design.md](docs/design.md) | Design decisions and their implementation status. |

## Repository layout

```
include/alpine/   public headers (support, target, hil, lil, opt, mir, x86, aarch64, codegen,
                  obj, link)
src/              library sources, by the same areas; src/codegen/*.lil are the runtimes
tools/alpine/     the alpine command-line tool
examples/         hello world in HIL and LIL, and the C++ API examples (examples/api)
tests/unit/       unit tests (in-house test framework, no dependencies)
tests/lil/        LIL file tests checked with a small FileCheck, interpreted and run natively
tests/hil/        HIL file tests: printing, lowering, errors, safety, and programs run natively
tests/abi/        C ABI cross-tests against the system C compiler
tests/native/     the LIL support library native test programs link against
tests/cli/        end-to-end tests of the command-line tool and the API examples
bench/            benchmarks in HIL and C, and a script that times them
docs/             language references, guides and design notes
```

## License

Apache License 2.0 with LLVM Exceptions. See [LICENSE](LICENSE).
