# Alpine design decisions

A dependency-free C++23 native code generation library. This file records decisions as they are agreed.

## Round 1: Core architecture (agreed 2026-12-09)

1. **Pipeline:** HIL -> LIL -> MIR -> machine code.
   - HIL: typed, C-like, human-friendly IL for frontends.
   - LIL: target-independent SSA IR; home of nearly all optimization.
   - MIR: target-specific machine IR (isel, regalloc, scheduling).
   - Alpine assembly: the textual form of MIR. One unified modern syntax, per-architecture instructions.
     Shared by assembler, disassembler and `-S` output.
   - Every layer has a lossless print/parse text format.
2. **LIL SSA form:** basic-block arguments (no phi nodes) on a classic CFG. Sign-less integer types
   (signedness lives on operations, e.g. `sdiv`/`udiv`). Single opaque `ptr` type.
3. **Target order:** x86-64 Linux ELF end to end, then AArch64 (Linux, macOS), then Windows x64
   (COFF/PE), then RISC-V 64. Backends are mostly table-driven with a small hook interface.
   Cross-compilation by default; host is only consulted via `target::host()`.
4. **C++ rules:** C++23, CMake (build-time only). No exceptions, no RTTI; `std::expected` plus collected
   diagnostics. Standard library allowed. No C++20 modules yet. Minimum: GCC 14, Clang 19 (or Clang 17 with libc++), MSVC 17.10. Clang 18 with libstdc++ lacks `std::expected`.
5. **Memory/threading:** `alpine::context` owns everything; arena-allocated IR. Modules are independent.
   Function-level passes and codegen run in parallel on an internal thread pool with deterministic output.

### Extra features accepted
- JIT / in-memory execution
- Debug info: DWARF, CodeView/PDB
- LIL interpreter (comptime eval, differential testing)
- Unwind tables and exception handling (`.eh_frame`, SEH)
- Atomics (C11 memory model), TLS, inline asm in HIL
- First-class SIMD vectors, guaranteed tail calls
- Optimization remarks, reproducible builds
- Binary IR format (needed for LTO/ThinLTO)
- Test tooling: FileCheck-style runner, IR fuzzer, automatic test-case reducer
- WebAssembly target (later)

## Round 2: Types and HIL syntax (agreed 2026-12-09)

6. **Integer widths:** `u1`..`u65535`, `i1`..`i65535`, legalized to native widths. `u128`/`i128` as register
   pairs on 64-bit targets. Storage: byte-rounded size, alignment rounded to next power of two (max 16).
   Bit-dense layout only in `packed struct`. `usize`/`isize` are target pointer-sized.
7. **Overflow:** `+ - *` wrap and are always defined. Opt-in no-overflow forms (`add.nsw`, `add.nuw`) and
   checked forms. In memory safety mode, no-overflow forms trap. Division by zero always traps or is checked.
8. **Floats:** `f16`, `bf16`, `f32`, `f64`, `f128`. Strict IEEE by default; per-op fast-math flags
   (`reassoc`, `nnan`, `ninf`, `contract`). Alpine ships its own runtime, **alpine-rt** (soft-float, f128,
   128-bit division, memcpy/memset, stack probes), auto-emitted when needed.
9. **Type syntax (prefix modifiers):** `^T` non-null pointer, `?^T` nullable, `^const T` read-only,
   `[N]T` array, `[]T` slice, `<N>T` SIMD vector, `struct`, `packed struct`, `union`,
   `enum Name : u8`, function pointers `^fun(i32, i32) -> i32`. `bool` is `i1` in LIL, 1 byte in memory.
   `never` is the bottom type; returning from a `never` function is a verifier error.
10. **HIL syntax:** type-first, C-like. No preprocessor, no implicit conversions (`as` casts), no generics.
    Built-in parser; the C++ API builds the same structures. Intrinsics use `@` (`@trap`, `@sizeof`,
    `@cpu_has(avx2)`). Function multiversioning by CPU feature with load-time dispatch.

## Round 3: Backends, linker, LTO (agreed 2026-12-09)

11. **Instruction selection:** target instruction descriptions as C++23 `constexpr` tables (no TableGen).
    Tables drive the assembler, disassembler, encoder and selector. O0: fast local one-pass expander.
    O1+: SSA tree-covering pattern selector (address modes, immediates, compare+branch fusion).
12. **Register allocation:** O0 fast local allocator; O1 linear scan with lifetime holes and splitting;
    O2/O3/Os greedy allocator (priority queue, eviction, region splitting, rematerialization). Shared interface.
13. **Linker:** mold-style parallel linker. Inputs: ELF/COFF/Mach-O objects and archives from GCC, Clang,
    MSVC; shared libs (`.so`, `.tbd`/`.dylib`, Windows import libs). Outputs: static/PIE/dynamic executables,
    shared libraries (+ import `.lib`), static archives. gc-sections, ICF, strip, symbol versioning,
    `.def`-style exports. GNU linker scripts later (subset). macOS arm64 ad-hoc code signing (own SHA-256).
14. **Sysroots:** no bundled libc. Auto-detect host SDKs (Linux paths, Xcode SDK, MSVC/Windows SDK);
    explicit sysroot for cross targets. Freestanding mode: alpine-rt + provided `_start`.
15. **LTO:** LIL bitcode in `.alpine.lil` section (optional fat objects). Full LTO: merge, optimize,
    parallel codegen partitions. ThinLTO: per-module summaries, import decisions, parallel per-module
    optimization, content-hash cache. Native objects participate in symbol resolution. Alpine IR only.
16. **ABI lowering:** in each backend, from LIL types (SysV x86-64, Win64, AAPCS64 + Apple, RISC-V LP64D,
    full struct classification). LIL passes and returns structs and arrays by value, and LIL struct
    types carry the C layout the classification needs. *(Revised 2026-12-09, decision 36.)* Internal
    `fastcc`, `tailcc`, `coldcc`. ABI cross-tests against the system C compiler when present (test-only).

## Round 4: Optimization (agreed 2026-12-09)

17. **Pass manager:** new-PM style; module, function, CGSCC levels; cached analyses with precise
    invalidation; passes registered by name; textual pipelines (`-passes="sroa,gvn,licm"`). O-levels are
    named pipelines.
18. **O0:** no LIL opts; fast isel + fast regalloc; variables in stack slots; target several times faster
    compile than `clang -O0`. **O1:** mem2reg, SCCP, DCE, simplify-cfg, local CSE, light instcombine, tiny
    inlining, linear scan. Target ~70-80% of O2 runtime performance.
19. **O2/O3/Os/Oz:**
    - Analyses: dom/post-dom, loops, SCEV, alias analysis (basic, type-based, field-sensitive), MemorySSA,
      known/demanded bits, value ranges, call graph.
    - O2: cost-model inliner, SROA, GVN+PRE, IPSCCP, instcombine, jump threading, LICM, loop rotate/unswitch,
      IV simplify, LSR, DSE, memcpy opt, TCE, global opt, dead-arg elim, loop + SLP vectorizers. Backend:
      machine scheduler (per-CPU models), peephole, block placement, machine LICM/CSE, if-conversion.
    - O3: aggressive unrolling, function specialization, partial inlining, loop fusion/distribution, wider
      vectorization.
    - Os: size cost model, no unrolling, lower inline threshold, machine outliner, shorter encodings.
    - Oz: smallest possible output.
20. **Instcombine correctness:** declarative pattern rules in a C++ DSL; exhaustively tested at `i4`/`i8`
    via the LIL interpreter.
21. **UB semantics:** poison only (no `undef`) plus `freeze`. Poison only from opt-in flags
    (`nsw`, `nuw`, `exact`, `inbounds`).
22. **Tuning:** `-march`/`-mtune` CPU models; instrumented PGO later; benchmark harness vs GCC/Clang in CI
    (benchmarks only).

## Round 5: API, verification, safety, style, repo (agreed 2026-12-09)

23. **C++ API:** public HIL and LIL builders; single `alpine::compile(module, options)` runs the full
    pipeline including linking. One `alpine` CLI with subcommands: `build`, `link`, `asm`, `objdump`,
    `run` (JIT), `reduce`.
24. **C API:** single C99 `alpine.h`; opaque `alp_`-prefixed handles; status codes + diagnostic retrieval;
    context owns all objects; stable, versioned ABI; hand-written thin wrapper.
25. **Verifiers:** per layer (HIL types; LIL SSA/dominance/types; MIR register classes/liveness;
    object/link structure). Release: verify at layer boundaries. `verify_each` after every pass, on in all
    tests. Diagnostics with source locations, source line and caret.
26. **Memory safety:** `safety=none|checks|full`. `checks`: slice/array bounds, `?^` null checks, overflow
    traps; redundant checks optimized away. `full`: adds ASan-style shadow-memory runtime in alpine-rt.
    Hardening at any level: stack protector, stack-clash protection, CFI via `fun` type hashes.
27. **Code style:** snake_case everywhere (std style), PascalCase template params, private members end in
    `_`. Namespaces `alpine::hil`, `alpine::lil`, `alpine::mir`, `alpine::link`, ... Files
    `snake_case.hpp/.cpp`, `#pragma once`. 4-space indent, 100 columns, attached braces. `[[nodiscard]]` on
    all `expected` returns; no `using namespace` in headers. `.clang-format` and `.clang-tidy` checked in.
    In-house test framework + FileCheck-style runner (no GoogleTest).
28. **Repo and plan:** private GitHub repo `AlpineJoyrider/alpine`, Apache-2.0 WITH LLVM-exception.
    - Milestone 1: CMake, arenas, diagnostics, test framework; LIL types, IR, text parser/printer,
      verifier, interpreter.
    - Milestone 2: x86-64 MIR, encoder, ELF writer, minimal linker; "hello world" executable at O0.
    - Then HIL. Each milestone is its own PR.

## Round 6: HIL details (agreed 2026-12-09)

These fill in syntax that rounds 2 and 5 left open, following "type-first, C-like". They were
settled while implementing milestone 3 and then agreed.

29. **Declarations are C-style:** `i32 add(i32 a, i32 b) { ... }`, `i32 x = 0;`,
    `struct Point { i32 x; i32 y; }`. `export` makes a symbol visible to other objects; `extern`
    declares one defined elsewhere. Everything else is internal. `const` makes a variable
    read-only. Variables without an initializer are zeroed.
30. **Pointer operators:** `&x` takes an address; `p^` dereferences (postfix, matching the `^T`
    prefix type); `p.f` reaches through a pointer to a struct; `p[i]` indexes from a pointer.
    Because `^` is the pointer operator, binary xor is `~` (as in Odin), and prefix `~` is not.
31. **Precedence is Go-like:** `|| && comparisons (+ - | ~) (* / % << >> &) as prefix postfix`.
    Bitwise operators bind tighter than comparisons, and comparisons do not chain.
32. **Literals adapt to their context** (`u8 b = x + 1` makes `1` a `u8`); without context they
    are `i32` or `f64`. Out-of-range literals are errors. These are not implicit conversions.
33. **Only safe implicit conversions:** `^T` to `?^T` or `^const T`, and `never` to anything.
34. **Every operation is defined:** `+ - *` wrap; division by zero and `MIN / -1` trap; shifts by
    the width or more trap; float-to-integer casts saturate (NaN gives 0).
35. **Aggregates are values.** Every function, internal or C-visible, passes structs and arrays
    by value under the target's C ABI, so function pointers never depend on where a function
    is defined. *(Revised 2026-12-09, decision 36.)*

## Round 7: C ABI placement (agreed 2026-12-09)

36. **The C ABI lives in the backend.** LIL gains aggregate values, which only move between
    memory, calls and returns: `load`, `store`, function parameters and results, call arguments
    and results, and `ret`. Each backend classifies them by its C ABI (on x86-64: registers by
    eightbyte, or memory over 16 bytes, with a hidden result pointer returned in `rax`). HIL
    lowers every function this way. This replaces lowering the ABI in HIL (decision 16) and
    internal by-address passing (decision 35).

## Round 8: The rest of HIL (agreed 2026-12-10)

These complete the HIL feature list: slices, unions, enums, packed structs, SIMD vectors,
variadic functions, pointers inside global aggregates, `safety=checks` and `@cpu_has`. Each
lands as its own PR.

37. **Packed structs are bit-packed:** fields follow each other bit by bit with no padding, and
    the struct is stored like one integer of the total width (`u3` + `u5` is one byte). Field
    addresses cannot be taken. C's byte-packed layout can come with the C header importer.
38. **Overflow under `safety=checks`:** `+ - *` trap on overflow; under `safety=none` they wrap,
    so release builds never have undefined behavior. `+% -% *%` always wrap. This revises
    decision 34 for the checked mode and matches Blitz's operators one to one.
39. **Variadic functions:** HIL calls C variadic functions and defines its own with
    `@va_start`, `@va_arg` and `@va_end`, following each target's C ABI. Calls come first.
40. **Unions are a LIL type**, `union {T, U}`, so each backend classifies them by its C ABI
    (on x86-64, every member's classes merge per eightbyte). HIL unions are untagged and lay out
    every field at offset 0; reading a field reads the bytes the last write left.
41. **Enums are distinct types** stored as their integer type (`i32` unless given). Members are
    written `Color.red`; any value of the integer type is allowed (C-compatible), and `as`
    converts between enums and integers.
42. **HIL vectors are LIL vectors.** `<N>T` lowers to `<N x T>`, and integer `+ - *` on
    vectors always wrap (a lane-wise overflow check would cost more than the vector op it
    guards). `<N>bool` lowers to integer lanes holding 0 or 1, as wide as the x86 compare
    masks for N lanes (128/N bits for 2, 4, 8 and 16 lanes, 8 bits otherwise), so a compare
    and its conversion to bools stay in one register. Reductions of power-of-two vectors fold
    halves, which fixes the order of float sums.
43. **Variadic definitions.** LIL has no va_arg instruction: `@alpine.va_start` is a built-in
    declared function that fills the target's C `va_list`, and HIL expands `@va_arg` into the
    loads, compares and stores the C ABI describes. The optimizer needs no new cases (the call
    is opaque), the code can be inlined into and optimized like any other, and a `va_list` can
    be handed to C (`vprintf`). The interpreter lays out the extra arguments as the SysV ABI
    does, so the same va_arg code runs there.
44. **`@cpu_has` folds or caches.** HIL lowers `@cpu_has(f)` to a test of
    `@alpine.cpu_at_least(level)`, which folds once the module's CPU is known, and otherwise to
    a bit of `@alpine.cpu_features()`, an internal function made from `@alpine.cpuid` and
    `@alpine.xgetbv` that reads the CPU once and caches the mask. The interpreter runs cpuid on
    the host, so it agrees with native runs. Multiversioned functions can build on this later.
45. **Odd vector shapes are split into lanes before instruction selection**, not widened to
    the next register size. Widening would need a rule for every operation on the padding
    lanes (division, compares, reductions, memory past the end), while lanes need none and
    reuse the scalar instructions. Odd shapes are rare in real code, which the vectorizers
    make at register width, so the speed of the split code matters little. Shapes C can pass
    (8, 16, 32 and 64 bytes) cross function boundaries the way GCC passes a `vector_size`
    vector; internal functions pass the others as arrays of lanes, and exported ones cannot.
46. **`safety=full` has its own runtime.** The code generator checks loads and stores against
    ASan-style shadow memory (one byte per 8, at `(address >> 3) + 0x7fff8000`) and sends the
    C heap functions to a heap with guard bytes. The runtime is LIL source in the repository,
    compiled when an executable that needs it is linked, and reaches the kernel through
    `alpine-rt` system call stubs, so it needs neither libasan nor the C library. HIL lowers
    `full` like `checks`; the memory checks are a code generator option, so LIL programs get
    them too. Stack slots get guard bytes on both sides while their function runs, and globals
    padding after them, which each module lists in a table the linker hands to the runtime.
47. **AArch64 shares everything above the instruction.** The second backend (AArch64 Linux)
    reuses MIR, the fast and linear-scan register allocators (now behind a
    `mir::register_target` interface), vector scalarization and the linker, and adds only
    instruction selection (AAPCS64), frame lowering, an encoder, AArch64 relocations, and its
    own peephole, block placement and outliner (ported from x86-64's, with the link register
    in mind). f128 has no hardware on either machine, so its arithmetic is calls to a runtime
    written in LIL, which the interpreter runs too. HIL
    picks the `va_list` layout and `@va_arg` expansion by the target, and the interpreter lays
    out variadic arguments the same way, so one module can be checked against native runs on
    either machine. Tests run AArch64 code under qemu-aarch64 where the host is not AArch64,
    and compare it with the interpreter at every level, like x86-64 code.
48. **Integers wider than 128 bits become 64-bit limbs in LIL**, before instruction selection,
    in one pass both backends share, rather than in each backend's instruction selection. Most
    operations are a few instructions a limb; what needs a loop (division, multiplication of
    over eight limbs, float conversions) calls the LIL runtime on copies in memory, which keeps
    the generated code small for widths up to 65535. They cross calls, and lie in memory, as C
    lays out and passes `_BitInt(N)`, so HIL code can share them with C.
