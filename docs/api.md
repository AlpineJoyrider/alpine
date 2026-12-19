# Using Alpine as a library

This guide is for people building a compiler, a language runtime or a tool on top of Alpine.
It walks through the C++ API from the first include to a linked executable: how to hand
Alpine a program, check it, run it in the interpreter, optimize it, generate machine code and
link it, and what to watch out for along the way.

Every snippet here comes from, or is checked against, four complete programs in
[`examples/api/`](../examples/api), which the test suite builds and runs:

| Example | What it shows |
| --- | --- |
| [`compile_hil.cpp`](../examples/api/compile_hil.cpp) | HIL source text to an optimized executable, for x86-64 or AArch64 Linux. |
| [`build_hil.cpp`](../examples/api/build_hil.cpp) | A HIL syntax tree built in C++, then checked, printed, lowered and interpreted. |
| [`build_lil.cpp`](../examples/api/build_lil.cpp) | LIL built with the IR builder: loops, globals, external calls, then the interpreter, codegen and the linker. |
| [`custom_pass.cpp`](../examples/api/custom_pass.cpp) | LIL text parsed, a pass of your own in a pipeline, and the interpreter calling back into C++. |

The language references are separate: [HIL](hil.md) and [LIL](lil.md). How the backends and
the optimizer work inside is in [code generation](codegen.md) and
[optimization](optimization.md).

## Contents

1. [The big picture](#the-big-picture)
2. [Adding Alpine to your build](#adding-alpine-to-your-build)
3. [Core concepts](#core-concepts)
4. [Route 1: generate HIL text](#route-1-generate-hil-text)
5. [Route 2: build a HIL syntax tree](#route-2-build-a-hil-syntax-tree)
6. [Route 3: build LIL directly](#route-3-build-lil-directly)
7. [Running code in the interpreter](#running-code-in-the-interpreter)
8. [Optimizing](#optimizing)
9. [Generating machine code](#generating-machine-code)
10. [Objects, archives and linking](#objects-archives-and-linking)
11. [Safety levels](#safety-levels)
12. [Driving the backend step by step](#driving-the-backend-step-by-step)
13. [Pitfalls](#pitfalls)
14. [Header map](#header-map)

## The big picture

```
            your frontend
     ┌───────────┼────────────────────┐
     │           │                    │
  HIL text    HIL syntax tree      LIL (builder or text)
     │           │                    │
     └─ hil::parse ─► hil::check ─► hil::lower ─► lil::module ◄─ lil::parse / lil::builder
                                                   │
                         lil::verify  ·  lil::interpreter  ·  lil::print
                                                   │
                                  opt::pass_manager (default_pipeline / parse_pipeline)
                                                   │
                                       codegen::compile  ──► obj::object_file
                                                   │            │
                                                   │      obj::write_elf_relocatable → .o
                                                   │      obj::write_archive         → .a
                                                   ▼
                    codegen::link_executable / codegen::link_shared_library → ELF bytes
```

There are three ways in, and they all meet at a `lil::module`:

- **HIL text** is the easiest. Your frontend prints a C-like program and Alpine parses it,
  type-checks it with source locations and lowers it. HIL already handles structs, slices,
  unions, enums, vectors, variadic calls, the C ABI and run-time safety checks, so this route
  needs the least code on your side.
- **A HIL syntax tree** gives the same checking and lowering without printing and re-parsing
  text. You allocate HIL nodes in C++ and hand the tree to the checker.
- **LIL** is the low-level SSA form every optimization works on. Building it directly gives
  full control (any integer width, explicit poison flags, your own memory layout) but you do
  the work HIL would do: stack slots, control flow, the meaning of each operation.

Everything after the `lil::module` is the same for all three.

## Adding Alpine to your build

Alpine is one static library, `alpine` (alias `alpine::alpine`), with public headers under
`include/alpine/` and no dependencies beyond the C++ standard library. It needs CMake 3.25+
and a C++23 compiler (GCC 14+, Clang 19+ or Clang 17+ with libc++, MSVC 17.10+), and so does
code that includes its headers.

The simplest way to use it is as a subdirectory or with `FetchContent`:

```cmake
include(FetchContent)
FetchContent_Declare(alpine GIT_REPOSITORY https://github.com/AlpineJoyrider/alpine GIT_TAG main)
FetchContent_MakeAvailable(alpine)
# or: add_subdirectory(third_party/alpine)

add_executable(mycompiler main.cpp)
target_link_libraries(mycompiler PRIVATE alpine::alpine)
```

When Alpine is not the top-level project, its tests and the `alpine` tool are not built
(`ALPINE_BUILD_TESTS` and `ALPINE_BUILD_TOOLS` default to off); turn them on if you want
them. The library is compiled without exceptions and RTTI, but your code may use both: no
Alpine API throws, and none relies on `dynamic_cast` of your types.

There is no install target or C API yet ([design](design.md) decision 24 plans a C99
`alpine.h`), so consume it from source.

## Core concepts

### Context and modules

```cpp
#include "alpine/context.hpp"

alpine::context ctx;                                          // owns the uniqued LIL types
alpine::lil::module m(ctx, "demo", *alpine::triple::parse("x86_64-linux"));
```

- An `alpine::context` owns state shared by modules, today the LIL type table. **It must
  outlive every module created with it.** Types are uniqued per context, so compare them by
  pointer.
- A `lil::module` owns its functions, globals, constants and instructions, all allocated in
  an arena that is freed with the module. It records a target (`triple`) and a CPU (`cpu`).
- `hil::module` is the HIL syntax tree. It has its own arena and does not need a context;
  lowering it creates a `lil::module` in the context you pass.
- A context may be used from one thread at a time. Modules do not share state with other
  contexts, so to compile in parallel, give each thread its own context.

> Write `lil::module m(...)`, never `module m(...)` after `using namespace alpine::lil`: since
> C++20 a line that starts with `module name` is a module declaration, and MSVC rejects it.

### Errors

Alpine uses no exceptions. Failures come back in one of three ways:

| Kind of failure | How it is reported |
| --- | --- |
| Errors in the input program (syntax, types, LIL rules) | A `diagnostic_engine` collects them; the function returns null or `false`. |
| Failures of a later stage (an unsupported construct in a backend, an undefined symbol at link time, a broken pass) | `std::expected<T, std::string>` with a one-line message. |
| Misuse of the API (an invariant you broke, such as building on a block that is not set) | `ALPINE_ASSERT` prints the expression, file and line, and aborts, in every build mode. |

Check every `std::expected`; the results are `[[nodiscard]]`.

### Source text and diagnostics

```cpp
alpine::source_manager sources;
alpine::diagnostic_engine diags(&sources);
alpine::u32 file = sources.add_buffer("program.hil", text);   // returns a file id (never 0)
// ... parse / check / lower ...
if (diags.has_errors()) {
    std::fputs(diags.render().c_str(), stderr);
}
```

`diags.render()` formats each diagnostic as `file:line:column: error: message`, followed by
the source line and a caret, with any notes. Use `diags.all()` to read the `diagnostic`
structs (`level`, `location`, `message`, `notes`) and present them your own way, and
`sources.position(location)` to turn a `source_location` into a 1-based line and column.

A `source_location` is a file id and a byte offset; file id 0 means no location. The
`source_manager` must outlive the diagnostics that point into it. A `diagnostic_engine`
without a `source_manager` still works, but prints no positions.

### Targets and CPUs

```cpp
std::optional<alpine::triple> t = alpine::triple::parse("aarch64-linux");   // or "x86_64-linux-gnu"
alpine::triple host = alpine::triple::host();                                // what Alpine was built for
std::optional<alpine::cpu> c = alpine::cpu::parse("x86-64-v3");             // or "native"
```

The backends generate code for **x86-64 Linux** and **AArch64 Linux**; other triples parse
(`aarch64-macos`, `x86_64-windows-msvc`, `riscv64-linux`) but `codegen::compile` rejects them
with "no backend for ... yet". A module's triple decides its data layout (`m.layout()`), the
C ABI the backend follows, the `va_list` layout HIL uses, and which `@cpu_has` features exist.

`alpine::cpu` is an x86-64 microarchitecture level: 1 (`x86-64`, SSE2, the default), 2, 3
(`x86-64-v3`, AVX2) or 4. Set it with `m.set_cpu(...)` before optimizing: from level 3 the
vectorizers make 256-bit vectors and the backend keeps them in ymm registers, and the program
then needs an AVX2 machine. It does not apply to AArch64 modules.

### The pipeline in one table

| Step | Call | Header |
| --- | --- | --- |
| HIL text to checked, verified LIL | `hil::compile(ctx, sources, file, diags, lower_options)` | `alpine/hil/lower.hpp` |
| HIL text to a tree | `hil::parse(sources, file, diags, target)` | `alpine/hil/parser.hpp` |
| Check a tree | `hil::check(tree, diags)` | `alpine/hil/checker.hpp` |
| Lower a checked tree | `hil::lower(tree, ctx, lower_options)` | `alpine/hil/lower.hpp` |
| LIL text to a module | `lil::parse(ctx, sources, file, diags)` | `alpine/lil/parser.hpp` |
| Build LIL | `lil::builder` | `alpine/lil/builder.hpp` |
| Verify | `lil::verify(module or function, diags)` | `alpine/lil/verifier.hpp` |
| Print | `lil::print(module or function)`, `hil::print(tree)` | `alpine/lil/printer.hpp`, `alpine/hil/printer.hpp` |
| Interpret | `lil::interpreter(m).call(f, args)` | `alpine/lil/interpreter.hpp` |
| Optimize | `opt::default_pipeline(level).run(m)` | `alpine/opt/pass.hpp` |
| Compile to an object | `codegen::compile(m, options)` | `alpine/codegen/codegen.hpp` |
| Write a `.o` | `obj::write_elf_relocatable(object)` | `alpine/obj/elf.hpp` |
| Write a `.a` | `obj::write_archive(members)` | `alpine/obj/archive.hpp` |
| Link | `codegen::link_executable(...)`, `codegen::link_shared_library(...)` | `alpine/codegen/codegen.hpp` |

## Route 1: generate HIL text

This is [`compile_hil.cpp`](../examples/api/compile_hil.cpp), trimmed of error handling:

```cpp
#include "alpine/codegen/codegen.hpp"
#include "alpine/context.hpp"
#include "alpine/hil/lower.hpp"
#include "alpine/opt/pass.hpp"

alpine::context ctx;
alpine::source_manager sources;
alpine::diagnostic_engine diags(&sources);
alpine::u32 file = sources.add_buffer("program.hil", program_text);

alpine::hil::lower_options lower;
lower.safety = alpine::hil::safety::checks;                  // trap on overflow, bounds, null
lower.target = alpine::triple::parse("aarch64-linux");       // optional; defaults to the host

std::unique_ptr<alpine::lil::module> m = alpine::hil::compile(ctx, sources, file, diags, lower);
if (m == nullptr) { /* diags.render() */ }

if (auto r = alpine::opt::default_pipeline(alpine::opt::level::o2).run(*m); !r) { /* r.error() */ }

auto object = alpine::codegen::compile(*m, {.opt = alpine::codegen::opt_level::o2});
auto executable = alpine::codegen::link_executable(std::span(&*object, 1));
// write *executable (a std::vector<u8>) to a file and make it executable
```

`hil::compile` parses, checks, lowers and verifies in one call and returns null after
reporting errors. The program can call `alpine_rt_write` and the other
[runtime functions](#the-startup-runtime) with no C library at all, or `extern` functions
from objects and libraries you link in.

To do the steps yourself, for example to keep the tree for an IDE:

```cpp
#include "alpine/hil/checker.hpp"
#include "alpine/hil/parser.hpp"

std::unique_ptr<alpine::hil::module> tree = alpine::hil::parse(sources, file, diags, target);
if (tree == nullptr || !alpine::hil::check(*tree, diags)) { /* errors */ }
std::unique_ptr<alpine::lil::module> m = alpine::hil::lower(*tree, ctx, lower);
// hil::lower assumes a checked tree; verify its output with lil::verify if in doubt
```

`hil::parse` stops at the first syntax error. `hil::check` reports every error it finds.
`hil::print(*tree)` prints the canonical form (comments are not kept).

### `lower_options`

| Field | Meaning |
| --- | --- |
| `safety` | `none` (default), `checks` or `full`. See [Safety levels](#safety-levels). |
| `target` | The triple to lower for. It decides the `va_list` layout, `@va_arg`, and the `@cpu_has` feature names; the LIL module gets this target. When unset, the HIL module's target (the host, unless you passed one to `hil::parse`). |

### Tips for HIL-emitting frontends

- Mark the entry point `export i32 main()` (it may also take `i32 argc, ^^u8 argv`), so the
  linker's startup code finds it. Everything not `export`ed is internal, so the optimizer may
  inline and delete it.
- HIL has no implicit conversions. Emit an `as` cast wherever your language converts.
- Use `+% -% *%` for arithmetic that must wrap even under `safety=checks`, and `+ - *` for
  arithmetic that should trap on overflow when checks are on.
- Every function follows the target's C ABI, so `extern` declarations can call C directly,
  and structs pass by value as C passes them.
- Names you generate must avoid HIL keywords and type names; `hil::is_keyword` and
  `hil::is_primitive_type_name` tell you which.

## Route 2: build a HIL syntax tree

The tree types are in `alpine/hil/ast.hpp`. Allocate every node with `tree.make<T>(...)` and
copy names into the tree's arena with `tree.intern(...)`; the tree owns both.
[`build_hil.cpp`](../examples/api/build_hil.cpp) builds this function:

```
export i32 clamp_add(i32 a, i32 b, i32 limit) {
    i32 sum = a +% b;
    if (sum > limit) {
        return limit;
    }
    return sum;
}
```

The core of it:

```cpp
alpine::hil::module tree("clamp", *alpine::triple::parse("x86_64-linux"));
alpine::source_location none;   // or real locations, so diagnostics point into your source

auto named_type = [&](std::string_view n) {
    auto* t = tree.make<alpine::hil::type_expr>();
    t->kind = alpine::hil::type_expr_kind::named;
    t->name = tree.intern(n);
    return t;
};
auto name = [&](std::string_view n) { return tree.make<alpine::hil::name_expr>(none, tree.intern(n)); };

auto* f = tree.make<alpine::hil::function_decl>(none, tree.intern("clamp_add"));
f->is_export = true;
f->return_syntax = named_type("i32");
// params: variable_decl(location, name, variable_kind::param) with type_syntax set
auto* sum = tree.make<alpine::hil::variable_decl>(none, tree.intern("sum"), alpine::hil::variable_kind::local);
sum->type_syntax = named_type("i32");
sum->init = tree.make<alpine::hil::binary_expr>(none, alpine::hil::binary_op::add_wrap, name("a"), name("b"));
// ... if_stmt, return_stmt, block_stmt ...
tree.decls.push_back(f);

alpine::diagnostic_engine diags;
if (!alpine::hil::check(tree, diags)) { /* errors */ }
std::unique_ptr<alpine::lil::module> m = alpine::hil::lower(tree, ctx);
```

Leave the fields marked "set by the checker" (`ty`, `resolved`, `target` and the like) alone;
`hil::check` fills them in. Check a tree, successfully, before you lower it. To give
diagnostics real positions, add your source to a `source_manager` and put `source_location`s
(file id and byte offset) on the nodes. `hil::print(tree)` is a quick way to see what you
built.

## Route 3: build LIL directly

### Types

Types come from the module's type table (`m.types()`, the context's table) and are compared
by pointer:

```cpp
alpine::lil::type_table& t = m.types();
t.i1(); t.i8(); t.i32(); t.i64(); t.i128(); t.integer(200);   // any width 1..65535
t.f32(); t.f64(); t.floating(alpine::float_format::f16);      // f16, bf16, f32, f64, f128
t.ptr();                                                      // the one opaque pointer type
t.vector(t.f32(), 4);                                         // <4 x f32>
t.array(t.i8(), 16);                                          // [16 x i8]
const alpine::lil::type* fields[] = {t.i32(), t.f64()};
t.structure(fields);                                          // {i32, f64}; packed = true for <{...}>
t.union_(fields);                                             // union {i32, f64}
const alpine::lil::type* params[] = {t.ptr(), t.i64()};
t.function(t.i32(), params, /*variadic=*/false);              // a signature
```

Integers are sign-less; signedness lives on operations (`sdiv`/`udiv`, `icmp.slt`/`icmp.ult`).
`m.layout()` gives sizes, alignments and field offsets for the module's target
(`alloc_size`, `store_size`, `alignment`, `field_offsets`), which you need to compute
`ptradd` offsets into structs and arrays.

### Functions, blocks and the builder

[`build_lil.cpp`](../examples/api/build_lil.cpp) builds a factorial loop. LIL has no phi
nodes; a block declares parameters and every branch to it passes arguments:

```cpp
#include "alpine/lil/builder.hpp"

using namespace alpine;
lil::type_table& t = m.types();
const lil::type* params[] = {t.i64()};
lil::function* f = m.create_function("factorial", t.function(t.i64(), params),
                                     lil::linkage::internal);
f->arg(0)->set_name("n");

lil::basic_block* entry = f->create_block("entry");      // the first block is the entry
lil::basic_block* loop = f->create_block("loop");
lil::basic_block* exit = f->create_block("exit");
lil::block_param* i = loop->add_param(t.i64(), "i");
lil::block_param* acc = loop->add_param(t.i64(), "acc");

lil::builder b(m);
b.set_insert_point(entry);
lil::value* start[] = {b.int_const(t.i64(), 1), b.int_const(t.i64(), 1)};
b.jmp({loop, start});                                     // jmp loop(1, 1)

b.set_insert_point(loop);
lil::instruction* done = b.icmp(lil::int_predicate::sgt, i, f->arg(0), "done");
lil::instruction* next_acc = b.binary(lil::opcode::mul, acc, i, 0, "next_acc");
lil::instruction* next_i = b.binary(lil::opcode::add, i, b.int_const(t.i64(), 1),
                                    lil::flag::nsw, "next_i");
lil::value* again[] = {next_i, next_acc};
b.br(done, {exit}, {loop, again});                        // br %done, exit, loop(...)

b.set_insert_point(exit);
b.ret(acc);
```

Printed with `lil::print(m)`, that is:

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

Rules the verifier enforces (see [LIL](lil.md#functions-and-blocks)): the entry block has no
parameters and nothing branches to it; every block ends in exactly one terminator; each
branch passes one argument per parameter of its target; every value dominates its uses.

**Linkage.** `linkage::external` on a definition exports it; on a function without blocks (a
declaration) it imports it. `linkage::internal` keeps a symbol inside the module, which lets
the optimizer inline, specialize or delete it. `f->set_noinline(true)` keeps the inliner
away.

**Names.** Names are optional; unnamed values print as `%0`, `%1`, …. Names passed to the
builder, `create_function`, `create_block` and `add_param` are copied into the module. If you
call `value::set_name` yourself, pass `m.intern(text)`, because the module keeps only a view.

### The builder at a glance

| Group | Calls |
| --- | --- |
| Insertion | `set_insert_point(block)` appends; `set_insert_point(instruction)` inserts before it; `set_location(loc)` tags new instructions with a source location. |
| Constants | `int_const(type, u64 or apint)`, `bool_const`, `float_const(type, double)`, `null()`, `poison(type)`; vector constants with `m.get_vector` and `m.get_splat`; exact float bits with `m.get_float_bits`. |
| Arithmetic | `binary(opcode, a, b, flags, name)`, shorthands `add`, `sub`, `mul`; `fneg`; `icmp(pred, a, b)`; `fcmp(pred, a, b, flags)`; `select(c, a, b)`; `freeze(v)`. |
| Casts | `cast(opcode, v, to)` with `trunc zext sext fptrunc fpext fptoui fptosi uitofp sitofp ptrtoint inttoptr bitcast`. |
| Vectors | `extract_element`, `insert_element`, `shuffle_vector(a, b, constant mask)`. |
| Memory | `alloca_(type, align)`, `load(type, ptr, align, flags)`, `store(v, ptr, align, flags)`, `ptradd(ptr, byte offset, flags)`. |
| Calls | `call(function*, args)`, or `call(signature, callee value, args, flags)` for indirect and variadic calls (the signature lists every argument passed). |
| Terminators | `ret(v)` / `ret()`, `jmp({block, args})`, `br(cond, {then, args}, {else, args})`, `switch_(v, default, cases)`, `unreachable()`, `trap()`. |
| Copying | `clone(instruction, map_value, map_block)`. |

Flags are bits from `lil::flag`: `nsw`, `nuw` and `exact` make overflow or a remainder
poison; `inbounds` on `ptradd`; `volatile_` on loads and stores; the fast-math flags
(`reassoc`, `nnan`, `ninf`, `nsz`, `arcp`, `contract`) on float operations; `tail` on calls.
Without flags every operation is defined, so LIL you build never has hidden undefined
behavior unless you opt in. `lil::allowed_flags(opcode)` says which flags an opcode takes.

**The builder does not check types.** Always run `lil::verify(m, diags)` on what you built
before you interpret, optimize or compile it; the verifier reports the function and
instruction at fault (`in function '@f': 'add': right operand has type i64, expected i32`).

### Globals

```cpp
// const @greeting : [7 x i8] = c"hello!\n"
lil::global_variable* g = m.create_global("greeting", t.array(t.i8(), 7),
                                          lil::linkage::internal, /*is_const=*/true);
lil::initializer init;
init.which = lil::initializer::kind::bytes;
init.bytes = m.intern("hello!\n");        // the module must own the bytes
g->set_initializer(init);
```

| `initializer::kind` | Meaning |
| --- | --- |
| `none` | A declaration of a global defined elsewhere (use `linkage::external`). |
| `zero` | All zero bytes. |
| `constant` | `init.constant`: one constant or the address of a global or function. |
| `bytes` | `init.bytes`, exactly the global's size, plus `init.pointers`: `pointer_fixup`s (offset, target, addend) for addresses inside it, each over pointer-sized zero bytes and in order of offset. The fixup array must be owned by the module too (`m.memory().copy_array(...)`). |

A global's value as an operand is its address (type `ptr`). `g->set_align(n)` asks for more
alignment than the natural one.

### Reading and changing IR

The IR is an ordinary object graph:

- `m.functions()`, `m.globals()`, `m.find_function(name)`, `m.find_global(name)`.
- `f.blocks()` and `block.instructions()` are intrusive lists you can range-for over.
  `block.params()`, `block.terminator()`.
- `inst.op()`, `inst.operand(i)`, `inst.flags()`, `inst.int_pred()`, `inst.aux_type()` (the
  loaded, stored or allocated type, or a call's signature), `inst.target(i)` and
  `inst.target_args(i)` for branches, `inst.callee()` and `inst.call_arg(i)` for calls.
- `value.kind()` says what a value is (`constant_int`, `argument`, `block_param`,
  `instruction`, `function`, ...); `static_cast` to the matching class.
- Every value keeps a list of its uses: `first_use()`, `use_count()`,
  `replace_all_uses_with(other)`. `inst.erase_from_parent()` deletes an instruction that has
  no uses left; `move_before`, `block.splice_from`, `block.move_tail_to` move code;
  `m.erase_function` and `m.erase_global` delete unused symbols.

`lil::print(f)` prints one function, which is handy in debuggers and error messages.

### LIL as text

`lil::print(m)` writes a module as text, and `lil::parse(ctx, sources, file, diags)` reads it
back; `parse(print(m))` reproduces `m` exactly, and printing that again gives identical text.
Text is a good interchange format for tests and debugging: a frontend can dump the LIL it
built, and `alpine lil opt` or `alpine lil run` can take it from there. The parser checks
syntax, names and operand types; run the verifier for the rest.

## Running code in the interpreter

`lil::interpreter` runs LIL directly and stops at the first undefined behavior: out-of-bounds,
misaligned or use-after-free accesses, branching on poison, division by zero, `trap` and
`unreachable`. It handles every integer width, every float format (f128 through the same
runtime the code generator uses, so results agree bit for bit), pointers and vectors. It is
the reference the test suite compares native code against, and a convenient way to evaluate
code at compile time.

```cpp
#include "alpine/lil/interpreter.hpp"

alpine::lil::interpreter interp(m);                      // m must outlive interp
interp.register_external("report",
    [](alpine::lil::interpreter&, std::span<const alpine::lil::rt_value> args)
        -> std::expected<alpine::lil::rt_value, std::string> {
        std::printf("report(%s)\n", args[0].bits.to_string(10, true).c_str());
        return args[0];                                  // or std::unexpected("message") to stop
    });

alpine::lil::rt_value n = alpine::lil::rt_value::of(alpine::apint(64, 5));
auto result = interp.call(*m.find_function("main"), std::span(&n, 1));
if (!result) { /* result.error() says what stopped execution */ }
```

- Values are `rt_value`s: `bits` is an `apint` of the type's width (floats as their bit
  pattern: `alpine::encode_float` and `decode_float` convert), `poison` marks poison, vectors
  use `lanes`, and aggregates hold their bytes with a poison flag per byte. A void function
  returns a 1-bit zero.
- `register_external(name, fn)` supplies the behavior of a function the module only declares
  (like `@report` above, or `putchar` in the `alpine` tool). Calling a declaration with no
  registered behavior is an error.
- `interpreter_options` limits the run: `max_steps` (100 million instructions by default),
  `max_memory` (1 GiB) and `max_call_depth` (4096).
- `address_of(global)` and `read_memory(address, size)` let you inspect memory after a call;
  `steps_executed()` counts instructions.
- `@alpine.cpuid` and `@alpine.xgetbv` run on the host, so `@cpu_has` agrees with native runs.
- The interpreter checks memory its own way and does not run the `safety=full` runtime.

## Optimizing

```cpp
#include "alpine/opt/pass.hpp"

alpine::opt::pass_manager pm = alpine::opt::default_pipeline(alpine::opt::level::o2);
pm.set_verify_each(true);                     // verify after every pass (slower; good in tests)
if (auto r = pm.run(m); !r) { /* r.error() names the pass that broke the module */ }
```

| Level | What it is for |
| --- | --- |
| `o0` | No passes. |
| `o1` | Fast cleanup: mem2reg, SCCP, instcombine, CSE, DCE, CFG simplification, a small inliner. |
| `o2` | The usual choice: adds SROA, GVN with PRE, DSE, interprocedural passes, a cost-model inliner, the loop passes, and both vectorizers. |
| `o3` | O2 plus function specialization, partial inlining, loop distribution and fusion, a bigger inlining and unrolling budget. |
| `os`, `oz` | O2 without unswitching, vectorization and unrolling, and with a lower inlining threshold. |

The exact pass lists are in [optimization](optimization.md#pipelines).

`opt::parse_pipeline("sroa,gvn,licm")` builds a pipeline from pass names and level names
(`"O1,dce"` runs O1 and then one more `dce`); `opt::registered_passes()` lists the names.
You can also create passes one by one with the `opt::create_*` functions in
`alpine/opt/passes.hpp` and `pm.add(...)` them, which is how you set parameters such as
`opt::inline_params` or the unrolling budget.

What the optimizer may do depends on linkage: an internal function whose calls are all
visible can be inlined, specialized, have its parameters removed, or be deleted. Export what
must stay callable from outside the module.

### Writing a pass

A function pass subclasses `opt::function_pass` and returns what it left valid. This is the
pass in [`custom_pass.cpp`](../examples/api/custom_pass.cpp):

```cpp
#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

class mul_to_shift final : public alpine::opt::function_pass {
public:
    std::string_view name() const override { return "mul-to-shift"; }

    alpine::opt::preserved_analyses run(alpine::lil::function& f,
                                        alpine::opt::analysis_manager& am) override {
        const alpine::lil::dominator_tree& dom = am.get<alpine::opt::dominators>(f);  // cached
        (void)dom;
        bool changed = false;
        for (alpine::lil::basic_block& block : f.blocks()) {
            for (alpine::lil::instruction& i : block.instructions()) {
                // find `mul x, 2^k`, build `shl x, k` before it, i.replace_all_uses_with(shl)
            }
        }
        return changed ? alpine::opt::preserved_analyses::none().preserve_cfg()
                       : alpine::opt::preserved_analyses::all();
    }
};

alpine::opt::pass_manager pm;
pm.add(std::make_unique<mul_to_shift>());
```

- Return `preserved_analyses::all()` when nothing changed, `none()` when anything may have,
  and `none().preserve_cfg()` when instructions changed but no block or edge did, which keeps
  `cfg_only` analyses such as the dominator tree. `preserve<A>()` keeps one analysis.
- The analyses in `alpine/opt/passes.hpp` are `opt::dominators`, `opt::loops`,
  `opt::aliases` and `opt::memory_ssa_analysis`. An analysis of your own is a type with a
  `result` type, `static constexpr bool cfg_only`, and
  `static result run(lil::function&, analysis_manager&)`.
- A module pass subclasses `opt::module_pass` and gets the whole `lil::module`.
- Leave dead instructions for `dce` if that is simpler, and verify with
  `set_verify_each(true)` while you develop.

## Generating machine code

```cpp
#include "alpine/codegen/codegen.hpp"

alpine::codegen::options opts;
opts.opt = alpine::codegen::opt_level::o2;     // the backend's level
opts.check_memory = false;                     // safety=full instrumentation
std::expected<alpine::obj::object_file, std::string> object = alpine::codegen::compile(m, opts);
```

`codegen::compile` compiles a verified module into one relocatable object for the module's
target. Two things to know:

- **It changes the module.** Before instruction selection it rewrites what the target has no
  instruction for: memory checks (`instrument_memory`, with `check_memory`), float operations
  that become runtime calls (`lower_float_operations`: `frem`, f128 arithmetic, and on x86-64
  f16 and bf16 arithmetic), vector shapes the target cannot hold (`scalarize_vectors`),
  integers wider than 128 bits (`lower_wide_integers`) and vector operations with no
  instruction (`legalize_vectors`). Print or interpret the module before you compile it, not
  after, and compile a module once.
- **It does not run the optimizer.** The LIL pipeline and the backend level are separate
  choices. The `alpine` tool pairs them like this:

| CLI flag | LIL pipeline | `codegen::opt_level` | What the backend adds |
| --- | --- | --- | --- |
| `-O0` | `o0` | `o0` | Fast instruction selection and register allocation; every value in a stack slot. |
| `-O1` | `o1` | `o1` | Linear-scan register allocation, peephole rewrites, block placement. |
| `-O2` | `o2` | `o2` | On x86-64, also the machine scheduler. |
| `-O3` | `o3` | `o3` | As O2. |
| `-Os` | `os` | `os` | No function alignment, the machine outliner (and on AArch64 a shared epilogue). |
| `-Oz` | `oz` | `oz` | On x86-64, also size tricks that cost speed (`div` by constants, `push imm8; pop`). |

Everything LIL can express compiles on both backends: integers of every width, all five float
formats, vectors of any shape (legal ones in SIMD registers, others split into lanes),
structs, arrays and unions by value under the C ABI, variadic functions, indirect calls, and
globals with pointers in them. (A `tail` call is verified but not yet turned into a jump.) See [code generation](codegen.md) for how.

## Objects, archives and linking

### Objects

`obj::object_file` is a format-neutral object: sections, symbols and relocations, plus
`arch`. Write it as an ELF file, or read ELF objects from GCC and Clang to link with:

```cpp
#include "alpine/obj/elf.hpp"

std::vector<alpine::u8> elf = alpine::obj::write_elf_relocatable(*object);   // a .o file's bytes
auto c_object = alpine::obj::read_elf_relocatable(bytes_of_helper_o, "helper.o");
```

### Executables

```cpp
std::vector<alpine::obj::object_file> objects{std::move(*object), std::move(*c_object)};
alpine::link::options link;            // entry, base_address, strip, interpreter, soname
link.strip = true;
auto exe = alpine::codegen::link_executable(objects, link, /*main_symbol=*/"main",
                                            archives, shared_libraries);
```

`codegen::link_executable` links x86-64 or AArch64 Linux executables, by the objects'
machine. Use it rather than `link::link_executable`, because it adds what Alpine-generated
code needs:

- the startup runtime (below), whose `_start` calls `main_symbol` and exits with its result;
- the float runtime, when the objects call it (`codegen::needs_float_runtime`);
- the memory runtime, when they were compiled with `check_memory`
  (`codegen::needs_memory_runtime`).

The executable is static unless a shared library provides one of its symbols; then it is a
dynamic executable with PLT and GOT entries, copy relocations and symbol versions, bound at
load time. When a library provides glibc's `__libc_start_main`, `_start` goes through it, so
the C library is initialized and `exit` flushes stdio.

### The startup runtime

Every executable `codegen::link_executable` builds carries `x86::linux_runtime` or
`aarch64::linux_runtime`, so programs can do I/O without a C library. Declare what you use:

| Function | Meaning |
| --- | --- |
| `i64 alpine_rt_write(i32 fd, ptr data, i64 length)` | The `write` system call. |
| `void alpine_rt_exit(i32 status)` | The `exit_group` system call. |
| `i64 alpine_rt_mmap(i64 address, i64 length, i32 protection, i32 flags)` | An anonymous `mmap`. |
| `i32 alpine_rt_madvise(i64 address, i64 length, i32 advice)` | The `madvise` system call. |

### Libraries to link against

```cpp
#include "alpine/obj/archive.hpp"

auto archive = alpine::obj::read_archive(bytes_of_libfoo_a, "libfoo.a");     // GNU or BSD ar
auto libc = alpine::obj::read_elf_shared(bytes_of_libc_so_6, "libc.so.6");   // a real ELF .so
```

Archive members are taken only when they define a symbol that is still needed, and can pull
in members of any archive, so their order does not matter. `read_elf_shared` needs the real
shared object: on most Linux systems `libc.so` is a linker script that names `libc.so.6`,
which your code must follow (the `alpine` tool's `library_loader` in
`tools/alpine/main.cpp` shows how, including the `-L` search). Libraries for another machine
than the objects' are rejected.

### Static and shared libraries

```cpp
// A static library: any objects, written with a symbol index.
std::vector<alpine::obj::archive_member> members{{"mylib.o", alpine::obj::write_elf_relocatable(*object)}};
std::vector<alpine::u8> a = alpine::obj::write_archive(members);

// A shared library.
alpine::link::options so;
so.soname = "libmylib.so";
auto shared = alpine::codegen::link_shared_library(objects, so, archives, shared_libraries);
```

Generated code is position-independent enough for both: declarations and exported variables
are reached through the GOT. Unlike `link_executable`, **neither of these adds the float
runtime**. If `codegen::needs_float_runtime(objects)` is true, add
`codegen::float_runtime(objects)` to the archive members or to the objects you link, as
`alpine build --emit=lib` does; otherwise the `alpine_rt_f128_*` (and similar) calls stay
undefined. Shared libraries cannot be built with `safety=full`.

## Safety levels

Safety is chosen in two places, and for `full` you need both:

| Level | HIL (`hil::lower_options::safety`) | Code generator (`codegen::options::check_memory`) |
| --- | --- | --- |
| `none` | `safety::none`: `+ - *` wrap; no bounds or null checks. | `false` |
| `checks` | `safety::checks`: traps on overflow of `+ - *`, out-of-range indexes and slices, and null `?^T` dereferences. | `false` |
| `full` | `safety::full`: lowers like `checks`. | `true`: shadow-memory checks on loads and stores, a checking heap, guard bytes around stack slots and globals. |

LIL you build yourself gets the memory checks with `check_memory` alone. Division by zero,
`MIN / -1` and oversized shifts trap at every level. See [HIL](hil.md#safety) for what is
caught and [code generation](codegen.md#memory-checks-safetyfull) for how.

## Driving the backend step by step

`codegen::compile` is a convenience over each backend's own stages, which are public for
tools that want assembly listings, machine IR, or a different order. This prints x86-64
assembly, as `alpine build --emit=asm` does:

```cpp
#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

alpine::codegen::lower_float_operations(m);
if (auto r = alpine::x86::scalarize_vectors(m); !r) { /* error */ }
if (auto r = alpine::codegen::lower_wide_integers(m); !r) { /* error */ }
alpine::x86::legalize_vectors(m);

alpine::x86::compile_options x;
x.optimize = true;                           // O1 and up
auto machine = alpine::x86::select_instructions(m, x);   // std::expected<mir::module, ...>
for (auto& f : machine->functions) {
    if (auto r = alpine::x86::allocate_registers_linear(*f); !r) { /* error */ }
    alpine::x86::optimize_machine_code(*f, x);
    alpine::x86::lower_frame(*f);
}
std::string listing;
for (auto& f : machine->functions) {
    listing += alpine::x86::print(*machine, *f) + "\n";
}
auto object = alpine::x86::emit_object(*machine, "demo", x);
```

The AArch64 backend has the same stages in `alpine/aarch64/codegen.hpp`
(`aarch64::scalarize_vectors`, `legalize_vectors`, `select_instructions`, the shared
`mir::allocate_registers_fast` or `mir::allocate_registers_linear` with
`aarch64::registers()`, `optimize_machine_code`, `lower_frame`, `outline_machine_code`,
`emit_object`). `build_command` in `tools/alpine/main.cpp` drives both. The assembly syntax
is provisional and has no parser yet.

## Pitfalls

- **The context must outlive its modules**, and the module must outlive any interpreter on
  it. Destroy in reverse order of creation.
- **Verify what you build.** The builder checks nothing; a module that fails verification
  can crash later stages.
- **`codegen::compile` rewrites the module.** Interpret, print or clone before compiling.
- **Optimizing is a separate call.** `codegen::opt_level::o2` alone gives an optimizing
  backend running on unoptimized LIL.
- **Export your entry points.** Internal functions can be inlined into their callers and
  deleted. Calling `interp.call` on a function that the optimizer deleted fails, so look
  functions up again after optimizing.
- **Strings you hand to the IR must live as long as the module**: use `m.intern(...)` for
  names you set yourself and for byte initializers.
- **Shared libraries and static archives need the float runtime added by hand** when
  `needs_float_runtime` says so.
- **`-march` levels are x86-64 only.** A module with `cpu` level 3 or more needs an AVX2
  machine to run.
- **No JIT yet.** Code runs either in the interpreter or as a linked executable or library.

## Header map

| Header | Contents |
| --- | --- |
| `alpine/context.hpp` | `alpine::context`. |
| `alpine/support/common.hpp` | `u8`…`u64`, `i8`…`i64`, `usize`, `ALPINE_ASSERT`, `ALPINE_UNREACHABLE`. |
| `alpine/support/source.hpp`, `diagnostics.hpp` | `source_manager`, `source_location`, `diagnostic_engine`. |
| `alpine/support/apint.hpp` | `apint`, fixed-width integers of 1 to 65535 bits. |
| `alpine/support/float_format.hpp` | `float_format`, `encode_float`, `decode_float`. |
| `alpine/support/arena.hpp`, `ilist.hpp` | The arena allocator and intrusive lists behind the IR. |
| `alpine/target/triple.hpp` | `triple`, `cpu`. |
| `alpine/hil/ast.hpp`, `type.hpp` | The HIL syntax tree and HIL types. |
| `alpine/hil/parser.hpp`, `checker.hpp`, `printer.hpp`, `lower.hpp` | HIL parsing, checking, printing, lowering; `hil::compile`. |
| `alpine/lil/type.hpp` | LIL types and the `type_table`. |
| `alpine/lil/ir.hpp` | Modules, functions, blocks, instructions, values, globals. |
| `alpine/lil/opcode.hpp` | Opcodes, flags and predicates. |
| `alpine/lil/builder.hpp` | `lil::builder`. |
| `alpine/lil/parser.hpp`, `printer.hpp`, `verifier.hpp` | LIL text and verification. |
| `alpine/lil/interpreter.hpp` | `lil::interpreter`. |
| `alpine/lil/data_layout.hpp`, `dominators.hpp` | Sizes and alignments; the dominator tree. |
| `alpine/opt/pass.hpp` | Pass manager, analysis manager, levels, `parse_pipeline`. |
| `alpine/opt/passes.hpp` | Built-in analyses and every `create_*` pass. |
| `alpine/opt/loops.hpp`, `alias.hpp`, `memory_ssa.hpp`, `scev.hpp`, `fold.hpp` | Analyses for pass writers. |
| `alpine/codegen/codegen.hpp` | `codegen::compile`, the linking front doors, the runtimes, the shared rewrites. |
| `alpine/x86/codegen.hpp`, `x86.hpp` | The x86-64 backend's stages and machine description. |
| `alpine/aarch64/codegen.hpp`, `aarch64.hpp` | The AArch64 backend's stages and machine description. |
| `alpine/mir/mir.hpp`, `regalloc.hpp` | Machine IR and the shared register allocators. |
| `alpine/obj/object.hpp`, `elf.hpp`, `archive.hpp` | Objects, ELF reading and writing, archives, shared library symbols. |
| `alpine/link/linker.hpp` | The linker itself and `link::options`. |
