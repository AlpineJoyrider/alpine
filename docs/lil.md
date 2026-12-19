# LIL reference

LIL (the low-level intermediate language) is Alpine's target-independent SSA form. Frontends
usually produce HIL, which lowers to LIL, but LIL can also be built directly with
`alpine::lil::builder` (see the [API guide](api.md#route-3-build-lil-directly)) or written as
text. Every optimization runs on LIL, and both backends, x86-64 and AArch64, compile every
type and instruction on this page.

```sh
alpine lil fmt file.lil          # parse, verify and print in canonical form
alpine lil run file.lil @main 5  # interpret, reporting undefined behavior
alpine lil opt file.lil -O2      # optimize and print
alpine build file.lil -o prog    # compile and link
```

## Lexical rules

- Comments start with `;` and run to the end of the line.
- Each declaration, block label and instruction starts on its own line.
- Local values are written `%name`, globals and functions `@name`. Names use letters, digits,
  `_`, `.` and `$`. Any other name is quoted: `%"my value"`, with `\XX` hex escapes.
- Unnamed values print as `%0`, `%1`, … and unnamed blocks as `bb0`, `bb1`, ….

## Types

| Syntax | Meaning |
| --- | --- |
| `i1` … `i65535` | Sign-less integers of any width. Signedness belongs to operations. |
| `f16`, `bf16`, `f32`, `f64`, `f128` | IEEE binary floats and bfloat16. |
| `ptr` | An opaque pointer. |
| `<N x T>` | A SIMD vector of integers, floats or pointers. |
| `[N x T]` | An array. |
| `{T, U}` / `<{T, U}>` | A struct, laid out with padding / packed. |
| `union {T, U}` | A union: every member at offset 0; as large as the largest, aligned like the most aligned. |
| `void` | No value, only as a return type. |

Structs, unions and arrays can also be values, but only to move between memory, calls and returns:
`load`, `store`, function parameters and results, call arguments and results, and `ret` accept
them, and nothing else does. Each backend passes them as its target's C ABI says, so
`func @f({i32, f32} %s) -> {f64, f64}` is the C function `struct B f(struct A s)`.

Arithmetic, compares, casts, `select` and `freeze` work lane by lane on vectors; comparing
vectors gives a vector of `i1`, and `select` takes either one `i1` (choosing a whole vector) or a
vector of `i1` (choosing lane by lane). In memory, a vector's lanes follow each other from lane 0,
each taking its element's store size.

Integers take their width rounded up to whole bytes in memory, aligned to the next power of two
of that byte count (at most 16): `i5` is 1 byte, `i24` is 4 bytes, `i80` is 16 bytes. Integers
wider than 128 bits are aligned as C aligns `_BitInt(N)`: to 8 bytes on x86-64 (`i200` takes 32
bytes, `i129` 24) and to 16 on AArch64 (`i129` takes 32).

## Module structure

```
module "name"
target "x86_64-linux-gnu"
cpu "x86-64-v3"                              ; optional: the CPU level code is made for

global @counter : i32 = 0                    ; internal, mutable
export const @msg : [3 x i8] = c"hi\00"      ; exported, read-only
global @table : [4 x i64] = zeroinit, align 16
global @self : ptr = @counter                ; a global's address
extern global @errno : i32                   ; defined elsewhere

extern func @puts(ptr) -> i32                ; declaration
export func @main() -> i32 { ... }           ; exported definition
func @helper(i32 %x) { ... }                 ; internal, returns void
noinline func @slow(i64 %n) -> i64 { ... }   ; never inlined
```

`target` is a triple, `arch-os[-environment]`; the backends handle `x86_64-linux` and
`aarch64-linux` (with or without `-gnu`). A module without one is for the host. `cpu` names an
x86-64 microarchitecture level: `"x86-64"` (the default, SSE2), `"x86-64-v2"`, `"x86-64-v3"`
(AVX2) or `"x86-64-v4"`. From `"x86-64-v3"` up, the vectorizers make 256-bit vectors and the
backend keeps them in ymm registers; the program then needs a CPU with AVX2. It has no effect
on AArch64 modules.

A byte string `c"..."` can initialize a global of any type whose size (padding included) is the
string's length, such as a struct laid out in memory: `const @p : {i8, i32} = c"\01\00\00\00\02\00\00\00"`.
Pointers inside it follow `with`, each as `offset: @global` or `offset: @global + addend`, in
order of offset. The bytes under each pointer must be zero; the linker writes the address
there: `const @names : [2 x ptr] = c"\00..." with [0: @hello, 8: @table + 16]`. Each
pointer must be aligned to the pointer size.

## Functions and blocks

A function body is a list of blocks. The first block is the entry block; it takes no
parameters and nothing may branch to it. Every other block may declare parameters, which take
the place of phi nodes:

```
loop(i64 %i, i64 %acc):
```

Branches pass one argument per parameter, as a parallel copy: `jmp loop(%acc, %i)` swaps the
two values. Every value must be defined before it is used along every path (it dominates its
uses), and every block ends with exactly one terminator.

A function whose signature ends with `...` is variadic: calls to it give a call-site signature
listing every argument. In its body, `call void @alpine.va_start(ptr %list)` (declared as
`extern func @alpine.va_start(ptr)`) fills the target's C `va_list` at `%list` so that it
reaches the first variadic argument; on x86-64 SysV that is the 24-byte
`{i32 gp_offset, i32 fp_offset, ptr overflow_arg_area, ptr reg_save_area}`, and on AArch64
(AAPCS64) the 32-byte `{ptr stack, ptr gr_top, ptr vr_top, i32 gr_offs, i32 vr_offs}`. Reading the
arguments is ordinary code on that structure, as the C ABI describes. Passes treat the call like
any call to an unknown function; the backend expands it in place and emits no symbol for it.

Three more built-ins read the CPU, and passes may remove them when their result is unused:
`i32 @alpine.cpuid(i32 leaf, i32 subleaf, i32 register)` (register a constant, 0 to 3 for eax,
ebx, ecx, edx), `i64 @alpine.xgetbv(i32 index)` (only valid when cpuid reports OSXSAVE), and
`i1 @alpine.cpu_at_least(i32 level)`, true when the module's `cpu` is at least that x86-64
level; it folds to a constant. On AArch64, `i64 @alpine.aarch64_id_reg(i32 which)` reads an ID
register: 0 for `ID_AA64ISAR0_EL1`, 1 for `ID_AA64ISAR1_EL1`, 2 for `ID_AA64PFR0_EL1` (which
a constant). The interpreter reads the host's on AArch64 Linux, and elsewhere returns 0, a
CPU with floating point and Advanced SIMD and nothing optional.

## Constants

Integer literals are decimal or `0x` hex and may be negative; they take the type the operand
position requires. `true` and `false` are `i1`. Floats are written in decimal (`1.5`, `-0.0`,
`1e-9`, `inf`, `nan`) or as raw bits in hex (`0x3c00` for an `f16` 1.0). `null` is the null
pointer and `poison` is a poison value of any type. A vector constant lists one constant per lane
in angle brackets, `<1, 2, poison, 4>`, each of the element type.

## Instructions

Flags and predicates are written as dotted suffixes on the opcode, for example `add.nsw.nuw`,
`icmp.slt` or `load.volatile`.

| Instruction | Form | Notes |
| --- | --- | --- |
| `add sub mul` | `%r = add T %a, %b` | Wrap on overflow. `nsw`/`nuw`: overflow is poison. |
| `udiv sdiv urem srem` | `%r = sdiv T %a, %b` | Division by zero, and `sdiv` of the minimum by -1, trap. `exact`: a remainder is poison. |
| `shl lshr ashr` | `%r = shl T %a, %b` | Shifting by the width or more is poison. |
| `and or xor` | `%r = and T %a, %b` | |
| `fadd fsub fmul fdiv frem` | `%r = fadd T %a, %b` | Fast-math flags: `reassoc nnan ninf nsz arcp contract`. |
| `fneg` | `%r = fneg T %a` | |
| `icmp.P` | `%r = icmp.slt T %a, %b` | `eq ne ult ule ugt uge slt sle sgt sge`; works on pointers too. Result `i1`. |
| `fcmp.P` | `%r = fcmp.olt T %a, %b` | `oeq one olt ole ogt oge ord ueq une ult ule ugt uge uno`. |
| casts | `%r = zext T %a to U` | `trunc zext sext fptrunc fpext fptoui fptosi uitofp sitofp ptrtoint inttoptr bitcast`. Out-of-range float-to-int is poison. On vectors, casts work lane by lane and keep the lane count, except `bitcast`, which only keeps the total size (`<16 x i8>` to `<2 x i64>`; lane 0 holds the lowest bits). |
| `select` | `%r = select i1 %c, T %a, %b` | |
| `freeze` | `%r = freeze T %a` | Turns poison into an arbitrary fixed value. |
| `extractelement` | `%x = extractelement <4 x i32> %v, i64 %i` | Lane `%i` of `%v`. An index past the end gives poison. |
| `insertelement` | `%w = insertelement <4 x i32> %v, i32 %x, i64 %i` | `%v` with lane `%i` replaced. An index past the end gives poison. |
| `shufflevector` | `%s = shufflevector <4 x i32> %a, %b, <2 x i32> <7, 0>` | Picks lanes of `%a` (0 to N-1) and `%b` (N to 2N-1) by a constant `i32` mask; a poison mask lane gives a poison lane. The result has one lane per mask lane. |
| `alloca` | `%p = alloca T, align N` | Stack memory, freed when the function returns. |
| `load` | `%v = load T, %p, align N` | `volatile` flag. |
| `store` | `store T %v, %p, align N` | `volatile` flag. |
| `ptradd` | `%q = ptradd %p, i64 %offset` | Byte offset. `inbounds`: leaving the allocation is poison. |
| `call` | `%r = call T @f(A %a, B %b)` | Direct or through a pointer. `tail` marks a call that must be a tail call: the verifier requires a `ret` of its result right after it and the same return type. The backends do not make it a jump yet. |
| `ret` | `ret %v` / `ret` | |
| `jmp` | `jmp block(%args)` | |
| `br` | `br %cond, then(%a), else` | |
| `switch` | `switch T %v, default [1: one, 2: two(%x)]` | |
| `unreachable` | `unreachable` | Reaching it is undefined behavior. |
| `trap` | `trap` | Stops the program. |

## Undefined behavior

LIL has no `undef`. Operations whose flags are violated produce **poison**, which spreads through
arithmetic. Branching on poison, using it as an address or dividing by it is undefined behavior.
Without flags, every operation is fully defined, so code that does not opt in never has hidden
undefined behavior. The interpreter (`alpine lil run`) reports each of these as an error, along
with out-of-bounds, misaligned and use-after-free memory accesses, and reaching `unreachable`.

## Built-in and runtime functions

Names that start with `alpine.` are built-ins the backends expand in place (see
[Functions and blocks](#functions-and-blocks)): `@alpine.va_start`, `@alpine.cpuid`,
`@alpine.xgetbv`, `@alpine.cpu_at_least` and `@alpine.aarch64_id_reg`. Declare them like any
external function.

Names that start with `alpine_rt_` belong to Alpine's runtime, which the linker adds to
executables. Programs may call the system call wrappers `alpine_rt_write`, `alpine_rt_exit`,
`alpine_rt_mmap` and `alpine_rt_madvise` (see [the runtime](codegen.md#the-runtime)); the
other `alpine_rt_` functions are calls the code generator itself makes (the float and memory
runtimes) and should not be defined or called by programs.
