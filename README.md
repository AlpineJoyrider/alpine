# Alpine

Alpine is a native code generation library written in C++23 with no dependencies. A frontend
hands Alpine a program in one of its intermediate languages, and Alpine optimizes it, generates
machine code for the chosen target, and links executables and libraries itself.

> **Status:** early development. Milestone 1 (the LIL core) is done: LIL types, IR, builder,
> text parser and printer, verifier and a checking interpreter. Code generation comes next.
> See [the design](docs/design.md) for the full plan.

## The layers

| Layer | What it is |
| --- | --- |
| **HIL** | A typed, C-like language for frontends and humans: `i32 x = 0;`, `^u8` pointers, slices, structs. |
| **LIL** | A target-independent SSA IR with block arguments instead of phi nodes. Optimizations run here. |
| **MIR** | Target-specific machine IR for instruction selection, register allocation and scheduling. |
| **Alpine assembly** | The text form of MIR: one modern syntax shared by every target. |

Every layer can be printed as text and parsed back exactly.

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
```

## Using the library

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
include/alpine/   public headers (support, target, lil)
src/              library sources
tools/alpine/     the alpine command-line tool
tests/unit/       unit tests (in-house test framework, no dependencies)
tests/lil/        LIL file tests checked with a small FileCheck
docs/             design notes and language references
```

## License

Apache License 2.0 with LLVM Exceptions. See [LICENSE](LICENSE).
