# Code generation

This page describes the native code path as of milestone 2: LIL to x86-64 machine code, ELF
objects and statically linked Linux executables. Only the O0 strategy exists so far; every
optimization level uses it until the optimizing pipeline lands.

## Pipeline

```
lil::module
  └─ x86::select_instructions     LIL → MIR with virtual registers
       └─ allocate_registers_fast  every virtual register gets a stack slot
            └─ lower_frame         frame objects get offsets; prologue and epilogues
                 └─ encode         MIR → bytes and relocations
                      └─ emit_object     obj::object_file (ELF writer: obj::write_elf_relocatable)
                           └─ link::link_executable   static ELF executable
```

`codegen::compile(module, options)` runs the whole chain up to an object file, and
`codegen::link_executable(objects, link_options, main_symbol)` adds the Alpine runtime and links.

## MIR

MIR (`include/alpine/mir/mir.hpp`) is target independent in shape and target specific in content.

- A `mir::function` is a list of blocks; a block is a list of `mir::instr`.
- An instruction has a target opcode, an optional condition code, operands, and lists of
  implicitly used and defined physical registers (for example the argument registers of a call).
- Operands are registers, immediates, memory references, blocks or symbols. Each operand carries
  its access size in bytes and whether it is read, written or both.
- Registers below 1024 are physical (their meaning belongs to the target); registers from 1024 up
  are virtual and are created with `function::new_vreg(size)`.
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
  `tests/abi` checks all of this against the system C compiler.
- Supported today: integers up to 128 bits, structs and arrays by value, `i1`, pointers, `f32` and `f64`, globals, `alloca`,
  loads and stores, calls (direct and indirect), `select`, `switch`, all integer arithmetic and
  all float operations except `frem`. `f16`, `bf16`, `f128`, `frem`, vectors, integers wider
  than 128 bits, and conversions between floats and integers wider than 64 bits are rejected with
  a clear "does not support" error.

## Alpine assembly (provisional)

`alpine build --emit=asm` prints MIR after frame lowering. The syntax is provisional and will be
formalized, with a parser, in a later milestone. It reads like Intel syntax with explicit sizes:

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

`obj::write_elf_relocatable` and `obj::read_elf_relocatable` convert between this model and ELF64
relocatable files, so objects from GCC and Clang can be linked too.

## The linker

`link::link_executable` produces a static, non-PIE ELF executable for x86-64 Linux.

- Symbol resolution: one strong definition per name; weak definitions yield to strong ones; an
  undefined weak symbol resolves to 0; common symbols are merged and placed in bss unless a real
  definition exists.
- Layout: three `PT_LOAD` segments from `0x400000` (headers and text, read-only data, and data
  plus bss) and a `PT_GNU_STACK` header for a non-executable stack.
- References through the GOT get a small GOT in the data segment.
- `strip` drops the symbol table and section headers.
- Static archives: members are taken only when they define a symbol that is still undefined
  (and not weak). Members can pull in more members from any archive until nothing changes, so
  archive order does not matter, as with GNU ld's `--start-group`. `link::select_archive_members`
  exposes this step on its own.

Dynamic linking, shared libraries, other formats (Mach-O, COFF) and LTO come in later
milestones.

## Static archives

`obj::read_archive` reads System V / GNU archives (GNU ar, llvm-ar, Alpine), including the
`//` long-name table and 32- and 64-bit symbol indexes, and BSD archives as macOS writes them.
When an archive has no index, it builds one from the ELF members. `obj::write_archive` writes a
GNU archive with a symbol index, fixed timestamps, owners and modes, so output is
deterministic. `alpine build --emit=lib` and `alpine archive` produce them.

## The runtime

`x86::linux_runtime(main_symbol)` is a small object that the CLI and
`codegen::link_executable` link in automatically. It provides:

- `_start`: aligns the stack, calls `main(argc, argv)` and exits with its result.
- `alpine_rt_write(i32 fd, ptr data, i64 length) -> i64`: the `write` system call.
- `alpine_rt_exit(i32 status)`: the `exit_group` system call.

## Testing

- Unit tests check the encoder byte for byte against encodings from the GNU assembler, round-trip
  ELF objects, and link and run small hand-made objects.
- Every LIL file test that runs code is also compiled natively on Linux x86-64; the program's
  output must match the interpreter's exactly, including where an error stops it.
- CLI tests build and run `examples/hello.lil`, stripped and unstripped.
