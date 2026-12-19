# Code generation

This page describes the native code path: LIL to x86-64 or AArch64 machine code, ELF objects,
and executables and libraries. Both backends are complete: they compile every LIL type and
instruction, follow their target's C ABI (SysV x86-64 and AAPCS64), and are tested against
the interpreter at every optimization level and against GCC for the ABI.

There are two backend strategies: O0, built for compile speed, and the optimizing one, which
every level from `-O1` up uses, with extra steps at some levels (the scheduler at O2 and O3,
the outliner and size choices at Os and Oz). The LIL passes that run before the backend are in
[optimization](optimization.md), and how to drive all of this from C++ is in the
[API guide](api.md#generating-machine-code). The x86-64 backend came first and most of this
page describes it; the AArch64 backend (see [AArch64](#aarch64)) shares the MIR, the register
allocators, the LIL rewrites and the linker with it.

| Level | Backend steps (`codegen::opt_level`) |
| --- | --- |
| O0 | Fast instruction selection; every value in a stack slot (`allocate_registers_fast`). |
| O1 | Linear-scan allocation, the selection improvements, peephole rewrites, block placement. |
| O2, O3 | O1 plus the machine scheduler on x86-64. |
| Os | O1 plus no function alignment and the machine outliner (and AArch64's shared epilogue). |
| Oz | Os plus, on x86-64, size choices that cost speed. |

## Pipeline

```
lil::module
  └─ codegen::instrument_memory        safety=full only: shadow-memory checks (rewrites LIL)
  └─ codegen::lower_float_operations   frem, f128 (and x86-64 f16/bf16) arithmetic → runtime calls
  └─ x86::scalarize_vectors           vectors the target cannot hold → one value per lane
  └─ codegen::lower_wide_integers     integers over 128 bits → 64-bit limbs
  └─ x86::legalize_vectors            vector operations with no instruction → lanes
  └─ x86::select_instructions       LIL → MIR with virtual registers
       └─ allocate_registers_fast    O0: every virtual register gets a stack slot
          allocate_registers_linear  O1 and up: linear scan over live intervals
            └─ optimize_machine_code  O1 and up: peephole rewrites and block placement
            └─ schedule_machine_code  O2 and O3: list scheduling within blocks
            └─ lower_frame           fall-through layout; frame offsets; prologue, epilogues
                                     and callee-saved registers
              └─ outline_machine_code  Os and Oz: repeated sequences become shared functions
                 └─ encode         MIR → bytes and relocations
                      └─ emit_object     obj::object_file (ELF writer: obj::write_elf_relocatable)
                           └─ codegen::link_executable   adds the runtimes, then
                                                         link::link_executable
```

`codegen::compile(module, options)` runs the whole chain up to an object file for the module's
target (`lil::module::target()`); the steps above `select_instructions` rewrite the module in
place. AArch64 runs the same chain with its own `aarch64::` stages. `codegen::link_executable(objects,
link_options, main_symbol)` adds the startup runtime for the objects' machine, and the float
and memory runtimes when the objects call them, and links. `codegen::link_shared_library`
adds nothing, so a library that calls the float runtime must link `codegen::float_runtime`
in itself (`alpine build --emit=lib` puts it in the archive).

The register allocators (`include/alpine/mir/regalloc.hpp`) and vector scalarization
(`codegen::scalarize_vectors`) are shared: a backend describes its registers with a
`mir::register_target` (allocatable and scratch registers per class, callee-saved and reserved
registers, copies, spill loads and stores) and its vectors with `codegen::vector_rules`.

## MIR

MIR (`include/alpine/mir/mir.hpp`) is target independent in shape and target specific in content.

- A `mir::function` is a list of blocks; a block is a list of `mir::instr`.
- An instruction has a target opcode, an optional condition code, operands, and lists of
  implicitly used and defined physical registers (for example the argument registers of a call).
- Operands are registers, immediates, memory references, blocks or symbols. Each operand carries
  its access size in bytes and whether it is read, written or both.
- Registers below 1024 are physical (their meaning belongs to the target); registers from 1024 up
  are virtual and are created with `function::new_vreg(size, reg_class)`. The register class
  belongs to the target; on x86-64, class 0 is the general-purpose registers and `xmm_class`
  is the xmm registers.
- Memory references are `[base + index * scale + disp]`, optionally relative to a symbol (the
  RIP-relative form on x86-64) or to a frame object that frame lowering resolves.
- A `mir::module` holds functions, data objects and the symbol table they share.

## The O0 x86-64 strategy

O0 aims for compile speed and simple, obviously correct code.

- Every LIL value lives in its own 8-byte stack slot. Each instruction loads its operands into the
  scratch registers `r10` and `r11`, computes, and stores the result back.
- Values narrower than 64 bits keep undefined upper bits in registers and slots. Instructions that
  care (division, right shifts, comparisons, extensions, calls) extend them first with `movzx`,
  `movsx`, a 32-bit `mov`, or a shift pair for odd widths such as `i7`.
- Block arguments are copied on each edge. A conditional edge that carries arguments gets its
  own small block so copies never run on the wrong path.
- Traps the interpreter reports also trap natively: division by zero faults, and signed division
  overflow (`MIN / -1`) on narrow types is checked explicitly and executes `ud2`.
- Floats (`f32` and `f64`) are kept as bit patterns in the same stack slots. Arithmetic,
  comparisons and conversions move them into `xmm0` and `xmm1` (SSE2), compute, and move the
  result back. `fneg` flips the sign bit in a general-purpose register. `fcmp` uses `ucomiss`
  or `ucomisd` and combines flags for the predicates that need two conditions (`oeq`, `une`).
  Conversions between `u64` and floats handle values at or above 2^63 with a short branch.
- Calls pass integers in `rdi`, `rsi`, `rdx`, `rcx`, `r8`, `r9` and floats in `xmm0` to `xmm7`,
  counted separately, with the rest on the stack in argument order. `al` holds the number of
  vector registers used. Float results come back in `xmm0`.
- Integers of 65 to 128 bits (`i128`, `i80`, ...) live in two slots, the low and the high 64
  bits. Addition and subtraction use `adc` and `sbb`; multiplication uses `mul` for the low
  halves plus two `imul` cross products; shifts use `shld` or `shrd` and then move one half into
  the other with `cmov` when the amount is 64 or more. Division and remainder run a 128-step
  shift-and-subtract loop, with signed operands made positive first. Comparisons subtract with
  `cmp` and `sbb` and read the flags. As SysV requires, an `i128` argument takes two integer
  registers, or two 16-byte aligned stack slots when fewer than two remain, and an `i128` result
  comes back in `rax` and `rdx`.
- Loads and stores of sizes that are not a power of two (`i24`, `i80`, ...) are split into
  pieces of 4, 2 and 1 bytes. Stores write the value zero-extended to whole bytes.
- Structs and arrays passed by value follow the SysV classification. An aggregate of at most
  16 bytes is split into eightbytes: one with any integer or pointer is INTEGER and goes in the
  next of `rdi`, `rsi`, `rdx`, `rcx`, `r8`, `r9`; one with only `f32` and `f64` is SSE and goes
  in the next `xmm` register. If they do not all fit, or the aggregate is larger or has
  unaligned fields, it is copied to the stack (MEMORY). Results come back in `rax`/`rdx` and
  `xmm0`/`xmm1`, or, for MEMORY, through a hidden first argument that the callee returns in
  `rax`. In the function, an aggregate value is the address of a read-only stack copy.
  A union merges the classes of all its members, which start at the same offset.
  `tests/abi` checks all of this against the system C compiler.
- Supported today: integers of every width (`lower_wide_integers` splits those wider than 128
  bits into 64-bit limbs; see [Integers wider than 128 bits](#integers-wider-than-128-bits)),
  structs and arrays by value, `i1`, pointers, every
  float format, globals, `alloca`, loads and stores, calls (direct and indirect), `select`,
  `switch`, all integer arithmetic and all float operations. `f32` and `f64` compute with SSE2;
  `f16` and `bf16` live in the low 16 bits of an xmm register (as the SysV ABI passes `_Float16`
  and `__bf16`) and `lower_float_operations` turns their arithmetic into `f32` arithmetic and
  calls to the float runtime; `f128` lives whole in an xmm register, like a 128-bit vector, and
  is passed as GCC passes `__float128` (a struct of one `f128` is SSE then SSEUP: one xmm
  register). `frem`, `f128` arithmetic and conversions between floats and 65 to 128-bit
  integers are calls to the float runtime (see [The float runtime](#the-float-runtime)).

## The O1 x86-64 strategy

O1 uses the same instruction selection and replaces the O0 register allocator.

- **Liveness and intervals:** block-level liveness of virtual registers, then one interval per
  virtual register made of the ranges where it is live, with holes between them. Positions count
  two per instruction (reads, then writes), so a value whose last use is an instruction can share
  a register with the value that instruction defines.
- **Fixed ranges:** physical registers that instructions name (arguments and results, `rax` and
  `rdx` around division, `rcx` for shifts, and every register a call clobbers) occupy their
  registers from definition to last use. A value live across a call therefore lands in a
  callee-saved register (`rbx`, `r12` to `r15`), which frame lowering saves and restores.
- **Allocation:** intervals in order of their start take a free register: a hinted one first (the
  other side of a copy, so most copies of block arguments and call results disappear), then the
  caller-saved registers, then the callee-saved ones. When none is free, the interval evicts the
  intervals in its way if they are cheaper to spill, by spill cost: uses and definitions, ten
  times more inside loops. Spilled values live in stack slots for their whole life and go
  through `r10` and `r11`, as at O0. Copies between equal registers are deleted.
- **Instruction selection improvements (all levels):** constant right operands of `add`, `sub`,
  `and`, `or`, `xor` and `cmp`, and constant offsets of `ptradd`, are immediates; a compare right before the `br` that uses it sets
  the flags for the branch directly (`cmp; jcc` instead of `cmp; setcc; test; jcc`); a constant
  divisor other than -1 skips the signed-overflow check; and blocks fall through to the next one
  instead of jumping, inverting a conditional jump when that lets it fall through. A jump to a
  block that only jumps on (such as an edge block whose argument moves the register allocator
  deleted) goes straight to the final target.

On a small benchmark (recursive `fib(32)` plus the Collatz steps of every number below a
million), `-O1` runs about 4.5 times faster than `-O0` and close to GCC's `-O1`.

## The O2 x86-64 strategy

These sharpen the optimizing backend. Everything below runs at every level from `-O1` up
(the scheduler only at `-O2` and `-O3`), and the O0 allocator also knows the xmm register
class.

- **Floats in xmm registers:** `f32` and `f64` values live in virtual registers of the xmm class
  instead of passing through general-purpose registers. Arithmetic, compares (`ucomisd` on
  registers), conversions, block arguments, arguments and results all stay in xmm registers;
  only `fneg` (an `xor` of the sign bit), float `select` (a `cmov`) and `bitcast` move to a
  general-purpose register. Float constants come from a read-only constant pool
  (`__alpine_constant_N`), one entry per distinct bit pattern.
- **Register allocation by class:** the linear-scan allocator keeps a pool per class (`xmm0` to
  `xmm13`, with `xmm14` and `xmm15` as spill scratch registers), hints copies within a class,
  and spills xmm values with `movq`. No xmm register survives a call, so a float live across one
  is spilled.
- **Division by constants:** unsigned division and remainder by a constant (other than a power of
  two, which instruction combining already turns into shifts) multiply by a magic number
  (Granlund and Montgomery): `mul` then `shr` when a 64-bit magic is exact enough, otherwise the
  65-bit form `t = hi(x * m); q = (t + ((x - t) >> 1)) >> (l - 1)`. The remainder is
  `x - q * d`. The magic is computed with 192-bit `apint` arithmetic.
- **Immediates:** `imul r, a, imm` for multiplication by a 32-bit constant, and shifts by a
  constant amount use the immediate forms.
- **Bit tests:** an `and` with a constant mask below 2^31 whose only use compares it with zero
  becomes `test a, mask` and is not selected itself; a compare with zero becomes `test x, x`.
- **Calls:** `mov eax, N` (the number of vector registers used, for variadic callees) is set only
  before indirect calls and calls to variadic functions.
- **Peephole** (`optimize_machine_code`, `src/x86/peephole.cpp`): `mov r, a; add r, k` becomes
  `lea r, [a + k]` (also `sub`, and `add r, b` with a register), and `mov r, 0` becomes
  `xor r32, r32`, in both cases only when no later instruction reads the flags before something
  sets them again.
- **Block placement:** fall-through becomes an explicit jump, jumps to blocks that only jump are
  forwarded, unreachable blocks go away, and blocks are laid out in chains that follow each
  block's final jump, preferring the successor with fewer predecessors and, on a tie, the block
  that came next. The encoder then removes jumps to the next block.
- **Machine scheduler** (`schedule_machine_code`, `src/x86/scheduler.cpp`; `-O2` and `-O3`
  only): after register allocation, a list scheduler reorders each stretch of a block between
  calls, pushes, pops and branches. An instruction stays after an earlier one when:
  - one writes a register the other reads or writes. Registers are physical by then, so reuse
    adds false dependences;
  - both access memory, and one of them may write it. Different stack slots never overlap;
  - the flags require it. Almost every arithmetic instruction sets them, but few results are
    read. A flags write that something reads (an instruction before the next write, or the
    branch after the stretch) keeps its readers after it. Every other flags write stays out
    of the span from that write to its last reader, on the side it was on.

  Latencies come from a simple model: loads 4 cycles, multiplies 3, divisions 25,
  floating-point arithmetic 4 and floating-point division 14. One instruction issues per
  cycle. Of the instructions whose inputs are ready, the scheduler picks the one with the
  longest latency path to the end of the stretch, and on a tie the earliest. Stretches of more
  than 512 instructions keep their order. On today's out-of-order cores the benchmarks change
  within their noise, a few percent either way. The order matters more on narrower cores, and
  for code that runs before the window fills.
- **Frames:** callee-saved registers are pushed right after `push rbp; mov rbp, rsp` and popped
  before `pop rbp` (instead of moves to frame slots); frame objects sit below them.

On the benchmarks in `bench/` at `-O2`, `matmul` runs in about a quarter of its O1 time (0.17 s,
GCC `-O1` 0.16 s), `collatz` matches GCC `-O2`, and `particles` beats it (0.07 s against 0.12 s).
Not done yet: a live-range-splitting allocator, machine LICM and CSE, scheduling before
register allocation, shrink-wrapping and omitting the frame pointer.

## Vectors (SSE2)

The backend keeps 128-bit vectors in xmm registers: `<16 x i8>`, `<8 x i16>`, `<4 x i32>`,
`<2 x i64>`, `<4 x f32>`, `<2 x f64>` and `<2 x ptr>` (`x86::is_legal_vector`). A vector of N
`i1` lanes is a *mask* of N lanes of 128/N bits, each all ones or all zeros, which is what the
SSE2 compares produce, so `<4 x i1>` pairs with `<4 x i32>` and `<4 x f32>`. Other vector types
are split into lanes first (see below). Only SSE2 is assumed, the baseline of every x86-64 CPU.

- **Registers:** 16-byte virtual registers in the xmm class. Both allocators spill them to
  16-byte slots and copy them with `movups`. Vector arguments and results use the float
  argument registers (`xmm0` to `xmm7`) and `xmm0`, as the SysV ABI passes `__m128`; further
  vector arguments go on the stack, 16 bytes each, 16-byte aligned.
- **Native instructions:** loads and stores (`movups`, any alignment); integer `add`, `sub`,
  `and`, `or`, `xor` of every lane width; `mul` of 16-bit lanes (`pmullw`) and of 32-bit lanes
  (two `pmuludq` and shuffles); shifts of 16, 32 and 64-bit lanes by one constant amount
  (`ashr` only for 16 and 32); float `fadd`, `fsub`, `fmul`, `fdiv` and `fneg`; integer compares
  of 8, 16 and 32-bit lanes (unsigned ones flip the sign bits first) and 64-bit `eq`/`ne`; float
  compares (`cmpps`/`cmppd`, swapping operands for `ogt`, `oge`, `ult` and `ule`) except `one`
  and `ueq`; `sitofp` and `fptosi` between `<4 x i32>` and `<4 x f32>`; bitcasts; masks widened
  with `zext`/`sext` and narrowed with `trunc`; `select` by a mask or by one `i1`
  (`pand`/`pandn`/`por`); constants from the constant pool (zero is `pxor`).
- **Lanes:** `extractelement` at a constant index uses `pextrw` for 16-bit lanes and `pshufd`
  then `movd`/`movq` for 32 and 64-bit ones; other extracts, and every `insertelement`, go
  through a 16-byte stack slot. A variable index is wrapped to the lane count, so an index past
  the end (poison) never reaches outside the slot. `shufflevector` with one source and 32 or
  64-bit lanes is one `pshufd`; other shuffles copy lanes through stack slots.
- **Legalization** (`x86::legalize_vectors`, before instruction selection): element-wise
  operations on these types that SSE2 lacks (division, multiplication of 8 and 64-bit lanes,
  shifts by varying amounts, other compares and conversions) become one scalar operation per lane
  between `extractelement` and `insertelement`, and loads and stores of masks (one bit a lane in
  memory) become an integer load or store and lane moves (`codegen::legalize_mask_memory`).
  `codegen::compile` therefore rewrites its module.
- **Other shapes** (`x86::scalarize_vectors`, before `legalize_vectors`): a vector of any other
  type, such as `<3 x i8>`, `<7 x i64>`, `<5 x i1>` or `<4 x f64>` without AVX2, becomes one
  scalar value per lane, and each instruction on it one scalar instruction per lane. Lane reads
  and writes at a constant index pick the lane; at a variable index they become a chain of
  compares and selects. Loads and stores go a lane at a time in LIL's memory layout (lanes one
  after another, `i1` lanes one bit each), bitcasts that regroup bits go through a stack slot,
  and a block parameter becomes one parameter per lane. Where such a vector meets a legal one
  (a shuffle, a cast, a compare giving a legal mask), the legal side is read or built lane by
  lane. A function that takes or returns such a vector is changed to pass it the way C passes
  a GCC `vector_size` vector of the same bytes: 8 bytes as an `f64` (the low half of an xmm
  register), 16 as `<2 x i64>`, 32 as `<4 x i64>` in a ymm register with AVX2 or else as
  `[2 x i128]` (in memory), 64 as `[4 x i128]` (in memory). The lanes are packed into that
  carrier in LIL's memory layout. Calls to declarations and through pointers are changed the
  same way, so exported functions and C agree. Other shapes (`i1` lanes, sizes that are not a
  power of two) have no C rule: internal functions pass them as an array of the lanes
  (`[N x T]`, `i8` for `i1` lanes), and for a function other modules can call, or whose
  address is taken, they are an error.

`run_vectors.lil` is generated by a script with its own model of LIL semantics: every lane shape,
operation and predicate, checked natively at every level against values the script computed.

## 256-bit vectors (AVX2)

A module whose CPU is `x86-64-v3` or later (`cpu "x86-64-v3"` in LIL, or `-march=` on the
command line; `-march=native` picks the host's level) may use AVX2. Then 256-bit vectors are
legal too (`<32 x i8>`, `<16 x i16>`, `<8 x i32>`, `<4 x i64>`, `<8 x f32>`, `<4 x f64>`,
`<4 x ptr>`), in 32-byte virtual registers of the xmm class that become ymm registers.

- **Encoding:** a 32-byte operand selects VEX.256. A function with any ymm operand has all its
  SSE instructions VEX-encoded (VEX.128 for the 16-byte and scalar ones), so it never mixes
  legacy SSE with 256-bit AVX; the two-operand forms keep their meaning, with the destination
  also the first source (`vpaddd ymm0, ymm0, ymm1`). Such a function runs `vzeroupper` before
  every call and return that carries no ymm value, so that legacy SSE code elsewhere does not
  pay for the upper halves.
- **Registers:** both allocators spill ymm values to 32-byte slots with `movups`. 256-bit
  arguments and results go in ymm0–ymm7 as in the SysV ABI with AVX; the ninth and later go on
  the stack 32-byte aligned, so a caller that passes one realigns its frame (`and rsp, -32`
  after the pushes; the epilogue restores `rsp` from `rbp`). A call or return that carries a
  ymm value skips `vzeroupper`.
- **Native instructions:** the 128-bit ones above at 256 bits, for arithmetic, shifts, float
  operations, `i32`/`f32` conversions, bitcasts and memory; `mul` of 32-bit lanes is `pmulld`
  at either width; `select` by one `i1` broadcasts it with `vpbroadcastq`.
- **Lanes:** `extractelement` at a constant index takes the high half with `vextracti128`
  when the lane is there, then works as for 128 bits. `insertelement` of lane 0 into poison
  (as in a splat) is one `movd`/`movq` at either width; other inserts go through a stack slot.
  `shufflevector` that broadcasts lane 0 is `vpbroadcastb/w/d/q`; one that moves the high half
  down (with the high half of the result poison, as in reductions) is `vextracti128`, as is
  one whose 128-bit result is either half of its 256-bit operand; one within the low half is
  the 128-bit shuffle; others go through stack slots.
- **Masks stay 128 bits wide**, whatever the width of the lanes they come from: `<8 x i1>` is
  eight 16-bit lanes in an xmm register. So `legalize_vectors` turns compares of 256-bit
  vectors, selects of them by a mask and mask conversions into one scalar operation per lane,
  and the loop vectorizer keeps loops with compares at 128 bits. Masks of 32 lanes (from
  `<32 x i8>`) are not supported.

`run_vectors_avx2.lil` is `run_vectors.lil` for 256-bit vectors, from the same script. The
LIL test runner also runs every `run` test at `-O3` for `x86-64-v3`, and runs the native code
when the host has AVX2.

## Optimizing for size (Os and Oz)

`x86::compile_options` tells the backend what to optimize for: `optimize` (O1 and up), `size`
(Os and Oz) and `min_size` (Oz). Some of the work helps every level:

- **Branch relaxation (all levels):** jumps and conditional jumps to blocks start in their 2-byte
  rel8 form and grow to rel32 only when the target is out of reach. Growing one branch can push
  another out of reach, so layout repeats until nothing grows.
- **Narrow zero extension (all levels):** zero-extending an odd width below 32 bits (such as an
  `i1`) is `mov r32, src; and r32, mask` instead of two 64-bit shifts.

At Os and Oz:

- **No function alignment:** functions follow each other without padding to 16 bytes.
- **Machine outliner** (`outline_machine_code`, `src/x86/outliner.cpp`): after frame lowering,
  instruction sequences that repeat across the module move into local functions named
  `__alpine_outlined_N`, compared by their encodings (bytes and relocations). A sequence in the
  middle of a block becomes `call`, and the outlined function ends with `ret`; because the call
  moves rsp, such a sequence may not push, pop, call or name rsp. A sequence that ends its block
  with `ret` becomes `jmp` instead, which leaves the stack alone, so it may contain all of those:
  shared epilogues and the calls before them leave this way. Candidates of up to 32 instructions
  are taken greedily, the largest saving first: n copies of b bytes save
  `n * (b - 5) - (b + 1)` bytes (`b` for a tail).

At Oz only, where size costs some speed:

- unsigned division by a constant is `div` instead of the multiplication by a magic number;
- `mov r, k` for a constant that fits in a signed byte is `push k; pop r` (3 bytes instead of 5
  to 7; nothing lives below rsp).

On the benchmarks (`.text` bytes of all six files), O2 produced 1856 bytes before this work; O2 now
produces 1751, Os 1500 and Oz 1393. Branch relaxation also made O2 code faster: `fib` 0.52 s to
0.48 s, `collatz` 0.89 s to 0.80 s. Oz costs speed only where it trades: `sieve` takes 0.34 s
against 0.24 s at O2, from `div`.

## AArch64

`--target=aarch64-linux` (`lil::module::set_target`, or `hil::lower_options::target` for HIL)
selects the AArch64 backend, which builds static and dynamic Linux executables and shared
libraries. Its pipeline: `aarch64::select_instructions`, the shared fast (O0) or linear-scan
(O1 and up) allocator, `aarch64::optimize_machine_code` (O1 and up), `aarch64::lower_frame`,
`aarch64::outline_machine_code` (Os and Oz), `aarch64::encode` and `aarch64::emit_object`.

- Registers: MIR registers 1 to 31 are x0 to x30, 32 is sp, 33 the zero register, and 34 to 65
  are v0 to v31 (class `aarch64::fpr_class` for floats, `aarch64::vec_class` for vectors). x0
  to x14 and v0 to v7 and v16 to v29 are caller-saved; x19 to x28 and v8 to v15 callee-saved
  (only their low 64 bits, so vectors are allocated only to the caller-saved v registers). x16 and x17 (v30 and v31) hold values
  from stack slots, x15 is frame lowering's scratch, and x18 (the platform register), x29 (the
  frame pointer) and x30 (the link register) are never allocated.
- Calls follow AAPCS64 as Linux uses it: integers in x0 to x7 and floats in v0 to v7, counted
  separately; 128-bit integers in an even-odd register pair; homogeneous float aggregates of up
  to four members in consecutive v registers; other aggregates up to 16 bytes in one or two x
  registers, and bigger ones by reference to a copy; 128-bit vectors in one q register (or 16
  bytes of the stack, 16-byte aligned); results in x0 and x1, v0 to v3, or memory that x8
  points to. Variadic functions save x0 to x7 and q0 to q7, and `va_list` is the
  AAPCS64 `{ stack, gr_top, vr_top, gr_offs, vr_offs }`, which HIL's `@va_arg` reads.
- Frames: `stp x29, x30, [sp, #-16]!` and `mov x29, sp`, then `sub sp` for the rest; callee-saved
  registers sit right below x29, saved and restored two at a time with `stp` and `ldp`, and
  frame objects and outgoing arguments are addressed from sp. Offsets no load or store reaches
  go through x15. When optimizing, a function that needs no frame (`aarch64::needs_frame`: no
  frame objects, saved registers or calls, and no use of sp, x29 or x30) gets no prologue or
  epilogue at all.
- Integer division does not trap on AArch64, so the backend checks for a zero divisor (and
  `MIN / -1`) and traps with `brk #1000`, as x86-64 does with `ud2`.
- Code: immediates by `movz`/`movn`/`movk` or a logical immediate, symbols by `adrp` and
  `add` (or `ldr` from the GOT), calls by `bl`, and branches fall through where they can.
  Relocations are `R_AARCH64_ADR_PREL_PG_HI21`, `ADD_ABS_LO12_NC`, the `LDST*_ABS_LO12_NC`
  family, `ADR_GOT_PAGE`, `LD64_GOT_LO12_NC`, `JUMP26`, `CALL26`, `ABS64`, `ABS32` and `PREL32`.
- `@cpu_has` reads the ID registers with `mrs` (`@alpine.aarch64_id_reg`).
- `f16` and `bf16` live in the low half of a vector register (`h`), as AAPCS64 passes them,
  and are computed with in single precision: a sum, difference, product or quotient rounded
  to single and then to the half format is the correctly rounded result, as single has more
  than twice their precision plus two bits. `f16` converts with `fcvt`; `bf16` widens by a
  shift and narrows by integer rounding to nearest even (NaNs stay NaNs). From `f64`, `bf16`
  goes through `fcvtxn` (rounding to odd), and integers keep their top 24 bits and a sticky
  bit, so no value is rounded twice the wrong way. Structs of up to four halves of one format
  are homogeneous aggregates (GCC 14 passes structs of `__bf16` in general registers instead,
  unlike Clang and AAPCS64).
- Vectors use Advanced SIMD (NEON), which every AArch64 CPU has. The legal types are the same
  128-bit ones as on x86-64 (`aarch64::is_legal_vector`), in q registers, with masks of 128/N
  bits a lane; other shapes are split into lanes by the shared `codegen::scalarize_vectors`.
  Selected directly: `add`, `sub`, `mul` (8 to 32-bit lanes), the logic operations, shifts by a
  constant (`shl`, `ushr`, `sshr`) or by a vector (`ushl`/`sshl`, with the amount negated for
  right shifts), every integer compare (`cmeq`, `cmgt`, `cmge`, `cmhi`, `cmhs`, swapping the
  operands or inverting), float arithmetic and every float predicate (`fcmeq`, `fcmgt`,
  `fcmge`; `one` and `ord` from two compares, the unordered predicates as the inverse of the
  opposite ordered one), conversions between lanes of one width (`scvtf`, `ucvtf`, `fcvtzs`,
  `fcvtzu`), masks widened and narrowed, `select` (`bsl`; without register allocation, whose
  stack slots go through two scratch registers, `eor`/`and`/`eor`), lanes read and written at a
  constant index (`umov`, `dup`, `ins`) or through a stack slot at a variable one, and
  shuffles (`dup` of one lane, else one `ins` per lane that moves). Constants are `movi` for
  zero, else `dup` and `ins` from general registers. `aarch64::legalize_vectors` splits
  division, remainders, 64-bit multiplication and conversions that change the lane width into
  lanes, and both backends load and store masks (one bit a lane in memory) through
  `codegen::legalize_mask_memory`.
- `aarch64::linux_runtime` provides `_start` and the same `alpine_rt_*` system call wrappers as
  on x86-64, through `svc #0`.

- `f128` lives in q registers, whole, as vectors do; its arithmetic is already calls to the
  float runtime (see below). Constants are built like vector constants, and bitcasts to and
  from `i128` move the halves with `umov` and `dup`/`ins`. Structs of up to four `f128` are
  homogeneous aggregates; `tests/abi/quads.hil` checks this against GCC's `long double`.

- Machine code clean-up (`aarch64::optimize_machine_code`, O1 and up, after register
  allocation): a `cmp r, #0` or a `tst r, #(one bit)` right before the `b.eq` or `b.ne` that
  ends a block becomes `cbz`, `cbnz`, `tbz` or `tbnz` (instruction selection never keeps the
  flags live into another block); a load from the address the instruction before stored to
  becomes a move from the stored register; and blocks are placed as on x86-64: fall-through
  made explicit, branches to blocks that only jump sent to the final target, unreachable
  blocks removed, and chains laid out from the entry. A `tbz` or `tbnz` reaches 32 KiB; the
  encoder turns one that cannot reach into `tst` and `b.cond` and encodes the function again.
- For size (Os and Oz): the returns of a function with a frame branch to one shared epilogue,
  functions are aligned to 4 bytes instead of 16, and the machine outliner
  (`aarch64::outline_machine_code`) moves instruction sequences that repeat across the module
  into local `__alpine_outlined_N` functions, as on x86-64. A sequence becomes a `bl` only in
  a function with a frame (whose prologue saved x30) and must not touch sp, x29 or x30 or call;
  a sequence that ends in `ret` becomes a `b` and may hold anything, such as the epilogue.
  Over the run tests, `.text` shrinks by about 6% at O2 and 27% at Os with these passes.

Not yet: there is no AArch64 instruction scheduler.

## Alpine assembly (provisional)

`alpine build --emit=asm` prints MIR after frame lowering (`x86::print` and `aarch64::print`).
The syntax is provisional: it has no parser yet, and will be formalized with one. On x86-64 it
reads like Intel syntax with explicit sizes:

```
func main global
entry:
    push    rbp
    mov     rbp, rsp
    sub     rsp, 48
    lea     r10, qword [message]
    mov     qword [rbp - 16], r10
    call    alpine_rt_write
    mov     rsp, rbp
    pop     rbp
    ret
```

- Destination first; memory operands are `size [base + index * scale + disp]`.
- A bare symbol inside brackets is RIP-relative.
- Conditional instructions spell the condition in the mnemonic (`je`, `setl`, `cmovne`).

## Objects

`obj::object_file` is a format-neutral object: sections (text, rodata, data, bss), symbols
(local, global, weak and common) and relocations. The relocation kinds are:

| Kind | Meaning | ELF x86-64 |
| --- | --- | --- |
| `abs64` | S + A, 64 bits | `R_X86_64_64` |
| `abs32` | S + A, zero-extended 32 bits | `R_X86_64_32` |
| `abs32s` | S + A, sign-extended 32 bits | `R_X86_64_32S` |
| `pc32` | S + A − P | `R_X86_64_PC32` |
| `plt32` | L + A − P (a call) | `R_X86_64_PLT32` |
| `gotpc32` | G + GOT + A − P | `R_X86_64_GOTPCREL`, `GOTPCRELX`, `REX_GOTPCRELX` |

AArch64 adds kinds for instruction fields (`page21`, `lo12`, `lo12_ldst8` to `lo12_ldst128`,
`got_page21`, `got_lo12`, `branch26`, `call26`), and `object_file::arch` names the machine.

`obj::write_elf_relocatable` and `obj::read_elf_relocatable` convert between this model and ELF64
relocatable files, so objects from GCC and Clang can be linked too.

## The linker

`link::link_executable` produces a non-PIE ELF executable for x86-64 or AArch64 Linux at
`0x400000`, and `link::link_shared_library` produces a shared library. AArch64 images use 64 KiB
pages (Linux may run with 4, 16 or 64 KiB ones there).

- Symbol resolution: one strong definition per name; weak definitions yield to strong ones; an
  undefined weak symbol resolves to 0; common symbols are merged and placed in bss unless a real
  definition exists. Symbols the objects do not define come from shared libraries, the first
  one that defines each.
- Layout: three `PT_LOAD` segments (headers and text, read-only data, and data plus bss) and a
  `PT_GNU_STACK` header for a non-executable stack.
- References through the GOT get a small GOT in the data segment.
- `strip` drops the symbol table (and, for static executables, all section headers).
- Static archives: members are taken only when they define a symbol that is still undefined
  (and not weak). Members can pull in more members from any archive until nothing changes, so
  archive order does not matter, as with GNU ld's `--start-group`. `link::select_archive_members`
  exposes this step on its own.

Not yet: other formats (Mach-O, COFF), PIE, LTO, parallel linking, gc-sections and ICF (see
the [design status](design.md#implementation-status)).

## Dynamic linking

An executable becomes dynamic as soon as a shared library provides one of its symbols. It then
gets `PT_PHDR`, `PT_INTERP` (`/lib64/ld-linux-x86-64.so.2`, or `/lib/ld-linux-aarch64.so.1`
for AArch64, by default) and `PT_DYNAMIC`, and:

- Calls to imported functions go through PLT entries (`jmp [rip + GOT slot]` on x86-64; `adrp
  x16`, `ldr x17`, `br x17` on AArch64, for `CALL26` and `JUMP26`), and other references to them
  through the GOT. Everything is bound at load time (`BIND_NOW`), so there is no lazy-binding
  machinery, and GOT entries use `GLOB_DAT` relocations on both machines.
- Imported data that code addresses directly (as GCC's non-PIC code does, and its PIE code on
  x86-64) is copied into the executable's bss with an `R_X86_64_COPY` or `R_AARCH64_COPY`
  relocation and exported, so the library uses the copy. On AArch64 an import addressed with
  `adrp` is a copy, or the PLT entry for a function.
- Each library that provides a symbol becomes a `DT_NEEDED` entry (others are dropped, as with
  `--as-needed`). Imported symbols carry the version that defines them by default in their
  library (`.gnu.version` and `.gnu.version_r`), so `memcpy` binds to `GLIBC_2.14`, not the old
  one.
- Definitions that the libraries look up in the program (callbacks, copies) are exported.
- `.init_array` and `.fini_array` sections are gathered in priority order and recorded as
  `DT_INIT_ARRAY` and `DT_FINI_ARRAY`.
- When a library provides glibc's `__libc_start_main`, `codegen::link_executable` starts the
  program through it (on both machines), like `crt1.o` does, so the C library is initialized and `exit` flushes
  stdio. Programs that use libc should therefore link it (`-lc`).

Shared libraries are `ET_DYN` images based at 0. Every global symbol the objects define is
exported, absolute addresses become `RELATIVE` relocations, and read-only data that needs
relocations moves to the writable segment. GOT entries for exported symbols use `GLOB_DAT`, so a
program's copy of an exported variable wins. Undefined symbols are left for the dynamic linker.
32-bit absolute relocations and direct references to another library's data (on AArch64, any
`adrp` of an import) are rejected with a hint to compile with `-fPIC`.

The code generator loads the addresses of declarations and of exported variables from the GOT
(`mov reg, [rip + sym@GOTPCREL]`), which works in executables and shared libraries alike;
everything else is addressed directly. `obj::read_elf_shared` reads the dynamic symbols,
`DT_SONAME` and symbol versions of a shared library. The CLI finds `-l` libraries in the `-L`
directories and then the system ones, preferring `.so` to `.a`, and follows GNU linker scripts
such as `libc.so` (`GROUP`, `INPUT`, `AS_NEEDED`). For AArch64 the system directories include
the cross-compilation sysroot `/usr/aarch64-linux-gnu/lib`, and shared libraries for the other
machine are skipped; a library given by path must match the objects' machine.

Not yet: thread-local storage, lazy binding, `DT_RUNPATH`, symbol visibility (hidden symbols
are exported too), and version scripts.

## Static archives

`obj::read_archive` reads System V / GNU archives (GNU ar, llvm-ar, Alpine), including the
`//` long-name table and 32- and 64-bit symbol indexes, and BSD archives as macOS writes them.
When an archive has no index, it builds one from the ELF members. `obj::write_archive` writes a
GNU archive with a symbol index, fixed timestamps, owners and modes, so output is
deterministic. `alpine build --emit=lib` and `alpine archive` produce them.

## The runtime

`x86::linux_runtime(main_symbol)` (or `aarch64::linux_runtime`) is a small object that the CLI and
`codegen::link_executable` link in automatically. It provides:

- `_start`: aligns the stack, calls `main(argc, argv)` and exits with its result.
- `alpine_rt_write(i32 fd, ptr data, i64 length) -> i64`: the `write` system call.
- `alpine_rt_exit(i32 status)`: the `exit_group` system call.
- `alpine_rt_mmap(i64 address, i64 length, i32 protection, i32 flags) -> i64`: an anonymous
  `mmap`.
- `alpine_rt_madvise(i64 address, i64 length, i32 advice) -> i32`: the `madvise` system call.

### The float runtime

Some float operations have no instruction. `codegen::lower_float_operations` (which `compile`
runs) turns them into calls, and `codegen::link_executable` links the float runtime
(`src/codegen/float_runtime.lil`, compiled at -O1) when objects call it:

- `alpine_rt_fmod(f64, f64) -> f64` for `frem` of every format (f32, f16 and bf16 widen to f64
  and narrow back, which is exact, as the remainder is). It divides the significands bit by
  bit, as musl's `fmod` does.
- `f128` arithmetic, compares and conversions, on the bits as `i128`, between bitcasts, so
  that `f128` values still move, load, store and cross calls as `f128` (AAPCS64 passes them in
  q registers, like C's `long double`). `alpine_rt_f128_add`, `_sub`, `_mul`, `_div` and `_rem`
  take and return the bits; `_cmp` returns 0 (equal), 1 (less), 2 (greater) or 3 (unordered),
  which a predicate tests as a 4-bit mask; `_extend(x, fraction bits, exponent bits)` and
  `_truncate` convert from and to the other binary formats; `_from_int(x, signed)` and
  `_to_int(x, signed)` convert from and to `i128` (saturating; narrower integers are extended
  or truncated around them). Results round to nearest even, honor subnormals, and give the
  default NaN `0x7fff8000...0` for an invalid operation, as AArch64 does; a NaN operand comes
  back quieted. Vector `f128` operations go lane by lane. The interpreter runs this same
  runtime in a nested interpreter, so it agrees with compiled code bit for bit, and it agrees
  with GCC's `__float128` (checked on hundreds of thousands of random operands).
- Conversions between floats and integers of 65 to 128 bits: `_from_int` or `_to_int` and
  `_extend` or `_truncate`. f128 holds more than twice the precision of f64 plus two bits, so
  rounding to f128 first and then to the narrower format gives the correctly rounded result.
- On x86-64, `f16` and `bf16`: `f32` arithmetic and compares (exact for the operands, and
  rounded once more without error, as on AArch64), and conversions by `_extend` and
  `_truncate`, except that `bf16` widens to `f32` by a shift.
- Operations on integers wider than 128 bits that take a loop, on limbs in memory (see
  below): `alpine_rt_wide_mul(r, a, b, k)` for products of more than eight limbs,
  `alpine_rt_wide_divrem(q, r, a, b, bits, signed)` for every division and remainder (bit by
  bit; it traps on division by zero and on the signed minimum divided by -1, as LIL does),
  `alpine_rt_wide_from_int(a, k, signed, fraction bits, exponent bits)`, which rounds the top
  128 bits with a sticky bit for the rest through the same rounding as f128 results, and
  `alpine_rt_wide_to_int(r, k, bits, fraction bits, exponent bits)`.
- `alpine build --emit=lib` adds the compiled float runtime to the archive when the code calls
  it, so that a C linker can resolve the calls; `--emit=obj` leaves them to the final link.

### Integers wider than 128 bits

Both backends keep integers of up to 128 bits in one register or a pair. After
`scalarize_vectors` (so that no vector has such lanes), `codegen::lower_wide_integers` rewrites
every wider value into k = ceil(N / 64) `i64` limbs, lowest first, with the bits of the top limb
above N kept zero:

- `add` and `sub` chain the carry through `i128` additions; `and`, `or`, `xor`, `select` and
  `freeze` work limb by limb; `mul` of up to eight limbs is schoolbook multiplication with
  `i128` products, and wider ones call the runtime, as division always does.
- Shifts by a constant regroup limbs; by a variable amount they move whole limbs in log2(k)
  rounds of selects (one per bit of the limb count), then shift bits across limb pairs as
  `i128` values. `ashr` and signed compares sign-extend the top limb first.
- Compares combine the limbs from the top; `switch` on such a value becomes a switch on the
  index of the matching case, chosen by selects.
- Casts take or extend limbs; conversions to and from floats call the runtime; bitcasts go
  through a stack slot.
- Loads and stores move whole limbs, and the last partial limb in pieces of 4, 2 and 1 bytes,
  so that exactly the integer's store size is touched. Block parameters become one parameter
  per limb.
- Functions take and return them as C does `_BitInt(N)`: on x86-64 as an array of 64-bit limbs
  (`[k x i64]`, so in memory, as the psABI passes a struct of over 16 bytes), on AArch64 as an
  array of 128-bit chunks (`[ceil(N / 128) x i128]`, by reference to a copy, results through
  x8). Every definition, declaration and indirect call changes the same way, so they agree with
  each other and with GCC; a struct holding one is over 16 bytes and travels in memory.
  `tests/abi/bitints` checks this against GCC's `_BitInt` on both machines.

`run_wide_integers.lil` (generated by a script that computes each expected value itself)
checks every operation at 129, 200, 256 and 1000 bits.

### Memory checks (safety=full)

With `codegen::options::check_memory`, `codegen::compile` first runs `instrument_memory`:

- Before each load and store, unless it is at a constant offset inside a stack slot or a
  global, it reads
  the shadow byte at `(address >> 3) + 0x7fff8000`. Accesses of 1, 2, 4 and 8 bytes at their
  natural alignment are checked inline: a shadow byte of 0 lets them through, and a byte k from
  1 to 7 lets through accesses that end before byte k of the granule. Any other access calls
  `alpine_rt_check`, which tests every byte. A failure calls `alpine_rt_report`, which prints
  the kind (`heap-buffer-overflow`, `heap-use-after-free`), the access and the address to
  standard error, and traps.
- Calls to `malloc`, `calloc`, `realloc` and `free` go to `alpine_rt_malloc` and the like.
- Every stack slot becomes a block with at least 32 guard bytes on each side. The function
  calls `alpine_rt_stack_enter` for it at the start, which poisons the guards (`0xf1` before,
  `0xf3` after), and `alpine_rt_stack_leave` before each return and guaranteed tail call,
  which clears them.
- Every global defined in the module gets zero padding after it (`global_variable::padding`),
  at least 32 bytes and up to a multiple of 32, and an alignment of at least 32. The module
  defines `alpine.memory.globals.<hash>`, a table of each global's address, size and padded
  size. The linker lists the tables it finds for the runtime, which poisons the padding
  (`0xf9`) at startup.

`codegen::link_executable` sees calls to those functions and links the memory runtime
(`src/codegen/memory_runtime.lil`, compiled at -O1 when needed), and `_start` calls
`alpine_rt_memory_init` first. That reserves 16 TiB of shadow memory, enough for the whole
user address space, and 64 GiB for the heap, both with `MAP_NORESERVE`, so pages are only
backed once written, and marks both `MADV_DONTDUMP` so that a core dump after a failed check
does not try to write them out. Heap blocks are a 16-byte header (size and a live or freed magic word),
the memory returned, and at least 16 guard bytes; header and guard are poisoned as `0xfa`, and
`free` poisons the block as `0xfd` and puts it in a quarantine: a ring of the most recently
freed blocks. Once they add up to more than 256 MiB, the oldest go to free lists by size
(blocks up to 1 MiB; bigger ones are not reused), which `malloc` takes from first. `calloc`
clears the memory itself, since reused blocks are not zero.

## Testing

- Unit tests check the encoder byte for byte against encodings from the GNU assembler, round-trip
  ELF objects, and link and run small hand-made objects.
- Every LIL file test that runs code is also compiled natively on Linux x86-64; the program's
  output must match the interpreter's exactly, including where an error stops it. Each such test
  runs again after the `-O1`, `-O2`, `-O3`, `-Os` and `-Oz` pipelines, compiled with the backend
  of the same level. `run_outlined.lil` makes the outliner share both a called run and a tail.
  `run_register_pressure.lil` keeps 20 values live across calls, divisions and a loop, so the
  allocator spills and uses callee-saved registers.
- `abi/structs_O1` repeats the C ABI checks with Alpine at `-O1` and the C driver at GCC `-O2`,
  which keeps values in callee-saved registers across calls into Alpine code.
- CLI tests build and run `examples/hello.lil`, stripped and unstripped, and the HIL version
  at `-O1` and `-O3 -march=native`.
- HIL file tests (`tests/hil/run_*.hil`) run the same way as the LIL ones, natively and in the
  interpreter at every level, and the `memory_*` tests check that `safety=full` reports each
  kind of bad access.
- The API examples (`examples/api/`) are built and run as tests (`api/*`), and the
  executables two of them write are run on Linux x86-64.
- Where AArch64 code can run (an AArch64 Linux host, or qemu-aarch64, which CMake looks for),
  every test that runs code is also compiled with `--target=aarch64-linux` at each level and
  with the memory checks, and must print what the interpreter prints. The encoder's unit tests
  compare against GNU as, the C ABI tests (`abi/aarch64_*`) link against an AArch64 cross GCC
  (statically) and run under qemu, `cli/hello_aarch64_*` builds the hello example, and
  `cli/shared_library_aarch64` repeats the dynamic linking checks with the cross GCC and the
  sysroot's dynamic linker (`qemu-aarch64 -L /usr/aarch64-linux-gnu`).
