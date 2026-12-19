# HIL reference

HIL (the high-level intermediate language) is the language frontends hand to Alpine, and a
small, C-like language people can write directly. It is typed, has no preprocessor, no generics
and no implicit conversions, and every operation has defined behavior. HIL lowers to
[LIL](lil.md), and compiles for x86-64 and AArch64 Linux. Frontends can hand it to Alpine as
text or as a syntax tree built in C++; see the [API guide](api.md).

```
extern i64 alpine_rt_write(i32 fd, ^const u8 data, i64 length);

struct Point {
    i32 x;
    i32 y;
}

Point add(Point a, Point b) {
    return Point{a.x + b.x, a.y + b.y};
}

export i32 main() {
    Point p = add(Point{1, 2}, Point{y: 10});
    alpine_rt_write(1, "hello\n", 6);
    return p.x + p.y;
}
```

## Lexical rules

- Comments are `// to the end of the line` and `/* blocks */`.
- Names use letters, digits and `_`, and do not start with a digit.
- Integer literals are decimal, `0x` hex, `0b` binary or `0o` octal, with optional `_`
  separators: `1_000_000`, `0xff`.
- Float literals have a `.` or an exponent: `1.5`, `2.0e-3`, `1e9`.
- Character literals are one byte: `'a'`, `'\n'`, `'\x7f'`. They are integers.
- String literals use the same escapes: `\n \t \r \0 \\ \' \" \xHH`.
- Keywords: `struct union enum extern export const if else while for break continue return as
  true false null fun`. Type names such as `i32` and `bool` cannot be used as names either.
  `packed` is a keyword only before `struct`.

## Types

| Syntax | Meaning |
| --- | --- |
| `i1` … `i65535`, `u1` … `u65535` | Signed and unsigned integers of any width. |
| `usize`, `isize` | Pointer-sized integers; distinct from `u64` and `i64`. |
| `f16`, `bf16`, `f32`, `f64`, `f128` | Floats. |
| `bool` | `true` or `false`; one byte in memory. |
| `va_list` | The C `va_list` of the target, for reading the arguments of a variadic function. |
| `void` | No value; only as a return type or a pointee (`^void`). |
| `never` | The return type of functions that never return. |
| `^T` | A pointer that is never null. |
| `?^T` | A pointer that may be null. |
| `^const T`, `?^const T` | Pointers that cannot be used to write. |
| `[N]T` | An array of N elements. |
| `[]T`, `[]const T` | A slice: a pointer to elements and their count, `.ptr` and `.len`. |
| `<N>T` | A SIMD vector of N lanes (1 to 65535) of an integer, float or `bool` type. |
| `^fun(A, B) -> R` | A pointer to a function. `-> R` is left out for void. |
| `Name` | A struct, union or enum declared with that name. |

Structs are laid out like C structs: fields in order, each at its natural alignment. Packed
structs are bit fields of one integer: their fields follow each other bit by bit, the first in
the lowest bits, and the struct is stored and passed like an integer of the total width. Unions
put every field at offset 0; their size is the largest field's, rounded up to the largest
alignment. Enums are stored as their integer type. Vectors are stored with their lanes packed
one after the other, aligned to their size rounded up to a power of two, at most 16; a `bool`
lane holds 0 or 1 in an integer as wide as the backend's compare masks for that many lanes, so
`<4>bool` has 32-bit lanes and `<16>bool` 8-bit ones.

## Declarations

```
struct Node {                       // a struct
    i64 value;
    ?^Node next;
}

union Number {                      // every field at offset 0
    i64 integer;
    f64 real;
}

packed struct Header {              // 16 bits, stored like a u16
    u4 version;                     // bits 0 to 3
    Color color;                    // bits 4 to 11
    bool urgent;                    // bit 12
    u3 spare;                       // bits 13 to 15
}

enum Color : u8 {                   // stored as a u8; i32 when ': T' is left out
    red,                            // 0
    green = 5,
    blue,                           // 6: one more than the member before
}

i32 counter = 0;                    // a global; internal to the module
export const [3]u8 magic = [3]u8{'A', 'L', 'P'};  // exported, read-only
extern i32 errno;                   // defined in another object

i32 helper(i32 x) { ... }           // a function; internal to the module
export i32 main() { ... }           // exported, callable from other objects
extern i32 puts(^const u8 s);       // defined elsewhere; parameter names are optional
extern i32 printf(^const u8 f, ...); // a C variadic function
```

Declarations can appear in any order; everything at the top level is visible everywhere.
Globals without an initializer start as zero. A global's initializer must be a constant: a
literal, `null`, a string, a function, an enum member, `@sizeof(T)`, the address of a global
place, or a struct, union or array literal of these. A global place is a global, or a field
or constant-index element of one: `&table`, `&first.next`, `&numbers[2]`. A slice of a
global array with literal bounds, `numbers[1..3]`, and a string as `[]const u8` are
constants too. Pointers can sit
anywhere in a global, so linked lists and tables of strings and functions can be constants.

Every function follows the target's C calling convention, so `extern` and `export` functions
can pass and return structs and arrays by value, and a C function pointer can point to any
function.

## Statements

```
i32 x = 1;                 // a variable; without '= value' it starts as zero
const i32 limit = 10;      // cannot be assigned
x = x + 1;
x += 1;                    // also -= *= +%= -%= *%= /= %= <<= >>= &= |= ~=
if (x > 3) { ... } else if (x > 1) { ... } else { ... }
while (x < limit) { ... }
for (i32 i = 0; i < 10; i += 1) { ... }   // each part may be empty: for (;;)
break;
continue;
return x;
f(x);                      // calls and @trap() can stand alone; other expressions cannot
```

Bodies of `if`, `while` and `for` may be a single statement or a block. Variables are visible
from their declaration to the end of their block, and may shadow names from outer blocks.

A function that returns a value must not reach the end of its body; one that returns `never`
must not return at all.

## Expressions

From the loosest to the tightest binding:

| Level | Operators |
| --- | --- |
| 1 | `\|\|` |
| 2 | `&&` |
| 3 | `== != < <= > >=` (they do not chain: `a < b < c` is an error) |
| 4 | `+ - +% -% \| ~` |
| 5 | `* *% / % << >> &` |
| 6 | `e as T` |
| 7 | prefix `- ~ ! &` |
| 8 | postfix `f(args)`, `a[i]`, `a[lo..hi]`, `s.field`, `p^` |

Binary operators at the same level group left to right. Note that `&` and `|` bind tighter
than comparisons, unlike in C, so `x & mask == 0` means `(x & mask) == 0`.

- **Arithmetic** `+ - * / %` works on integers and floats. Both operands have the same type.
  Integer `+ - *` (and prefix `-`) wrap around under `safety=none` and trap on overflow under
  `safety=checks` (see [Safety](#safety)). `+% -% *%` always wrap and work on integers only.
  `/` and `%` trap on division by zero and on the overflow of the most negative value divided
  by -1. Signed types divide and compare as signed, unsigned types as unsigned.
- **Bitwise** `& | ~` (`~` between two operands is xor) and prefix `~` (not) work on integers.
- **Shifts** `<< >>` take any integer type on the right. `>>` is arithmetic for signed types and
  logical for unsigned ones. Shifting by the width of the type or more traps.
- **Comparisons** work on numbers, pointers and enums (by their values); `==` and `!=` also on
  `bool`.
- **Logic** `&& || !` work on `bool`; `&&` and `||` evaluate the right side only when needed.
- **`&x`** takes the address of a variable, field, element or `p^`: `^T`, or `^const T` when
  the place cannot be written.
- **`p^`** is the value `p` points to. **`p.field`** reaches through a pointer to a struct, so
  `p.x` means `p^.x`. **`p[i]`** is the i-th element after `p`; **`a[i]`** indexes an array.
- **Calls** work on functions and on function pointers.
- **Variadic functions** end their parameters with `...`, in declarations, definitions and
  function types (`^fun(^const u8, ...) -> i32`). A call passes the named parameters, then
  any number of arguments, which must be integers up to 64 bits, `bool`s, enums, `f32`,
  `f64` or pointers. These follow C's default argument promotions: integers narrower than
  32 bits and `bool`s become `i32` (keeping their value), and `f32` becomes `f64`. Literals
  passed to `...` have their default types, `i32` and `f64`. A variadic function reads its
  extra arguments through a `va_list` variable, the C type of the target:

  ```
  i64 sum(i32 count, ...) {
      va_list args;
      @va_start(args);              // args reaches the first argument after count
      i64 total = 0;
      for (i32 i = 0; i < count; i += 1) {
          total += @va_arg(i64, args); // the next argument, as an i64
      }
      @va_end(args);
      return total;
  }
  ```

  `@va_arg(T, list)` takes the same types that can be passed, and undoes the promotions (an
  `i8` reads the `i32` it was passed as). Reading more arguments than were passed, or with a
  different type, has no defined result, as in C. Copying a `va_list` (`va_list b = a;`) makes
  a second cursor that reads on independently; `&list` is a `^va_list`, which C functions
  such as `vprintf` take as their `va_list` parameter.
- **Literals** have no type of their own: they take the type their context needs, so in
  `u8 b = x + 1` the `1` is a `u8`. A literal that does not fit is an error. Without context, an
  integer literal is an `i32` and a float literal an `f64`. Integer literals can also be used
  where a float is expected.
- **`null`** needs a nullable pointer type from its context.
- **Struct literals** are `Point{x: 1, y: 2}` (named) or `Point{1, 2}` (in order). **Array
  literals** are `[3]i32{1, 2, 3}`. Missing fields and elements are zero. **Union literals** set
  at most one field, `Number{real: 1.5}`; the other bytes are zero.
- **Unions** are untagged: `u.real = 1.5` writes that field's bytes, and reading another field
  reads the bytes that are there, as with a bit cast. Copying a union copies all of its bytes.
- **Packed structs** use the same literals and field syntax as structs. Their fields are
  integers, `bool`s, enums or packed structs. Fields can be read and assigned, but their
  address cannot be taken. Assigning a field reads the whole integer, replaces the field's bits
  and writes it back. `==` and `!=` compare all the bits, and `as` converts to and from an
  integer of exactly the struct's width.
- **Enum members** are written `Color.red`. An enum is its own type: it is not an integer, and
  integers are not enums, without `as`.
- **Strings** are `^const u8` pointers to the bytes followed by a zero byte. Where a
  `[]const u8` is expected, a string is a slice of its bytes, without the zero byte. Equal
  strings share their storage.
- **Slices** `[]T` are a pointer and a length, laid out like the C struct
  `{ T *ptr; size_t len; }`. `s[i]` is an element, which can be assigned unless the slice is
  `[]const T`. `s.ptr` (a `?^T`) and `s.len` (a `usize`) can be read but not assigned. A
  zero slice has a null pointer and length 0.
- **Slicing** `x[low..high]` makes a slice of the elements from `low` up to, not including,
  `high`. It works on an array place (a variable, field or element, giving `[]const T` when
  the place is read-only), on a slice, and on a pointer. `low` defaults to 0 and `high` to the
  length; a pointer needs `high`. Slicing an array that is not stored anywhere, such as a
  function's result, is an error.
- **Vectors** `<N>T` work lane by lane. Literals are `<4>i32{1, 2, 3, 4}` (missing lanes are
  zero). Arithmetic, bitwise operators, prefix `-` and `~`, and `!`, `&`, `|`, `~` on `bool`
  lanes take two vectors of the same type; a shift takes a vector and one integer amount,
  which traps when it is the lane width or more. Integer `+ - *` on vectors always wrap, at
  every safety level. Comparisons give an `<N>bool`. `v[i]` reads or assigns one lane
  (`i` is checked under `safety=checks`, and a literal `i` past the end is an error); the
  address of a lane cannot be taken. `as` converts lane by lane between vectors with the same
  number of lanes, by the rules for scalars.
- **Intrinsics**: `@sizeof(T)` and `@alignof(T)` are `usize` constants; `@trap()` stops the
  program and has type `never`. `@cpu_has(feature)` is a `bool`: whether the CPU running the
  program has the feature, one of `sse2 sse3 ssse3 sse4_1 sse4_2 popcnt cx16 avx avx2 fma
  f16c bmi1 bmi2 lzcnt movbe avx512f avx512bw avx512cd avx512dq avx512vl aes pclmul rdrand
  sha`. A feature the target CPU level guarantees (`-march=x86-64-v3` has everything up to
  `movbe`) is `true` at compile time, so the code that tests it folds away; otherwise the
  first test reads cpuid, and XCR0 for features that need the OS to save AVX or AVX-512
  state, and caches the answer. `if (@cpu_has(avx2)) { ... }` dispatches at run time.
  For AArch64 the features are `fp asimd fp16 sve aes pmull sha1 sha2 sha512 crc32 lse rdm
  sha3 sm4 dotprod fhm rng jscvt fcma lrcpc bfloat16 i8mm`. `fp` and `asimd` are on every
  AArch64 Linux system and fold to `true`; the first test of another reads the ID registers
  (`ID_AA64ISAR0_EL1`, `ID_AA64ISAR1_EL1` and `ID_AA64PFR0_EL1`, which Linux lets programs
  read) and caches the answer. Naming a feature of the other machine is an error.
  The vector intrinsics are:

  | Intrinsic | Result |
  | --- | --- |
  | `@splat(<N>T, x)` | x in every lane. |
  | `@select(mask, a, b)` | Lane by lane, a's lane where the `<N>bool` mask is true, else b's. |
  | `@shuffle(a, b, i, ...)` | A vector of one lane per literal index, picked from a's lanes (0 to N-1) and b's (N to 2N-1). |
  | `@reduce_add(v)`, `@reduce_mul(v)` | The sum or product of the lanes; integers wrap. |
  | `@reduce_min(v)`, `@reduce_max(v)` | The smallest or largest lane. |
  | `@reduce_and(v)`, `@reduce_or(v)`, `@reduce_xor(v)` | The lanes of an integer vector combined bit by bit. |
  | `@any(m)`, `@all(m)` | Whether any or all lanes of an `<N>bool` are true. |

  Reductions of a power-of-two lane count fold the upper half of the lanes onto the lower half
  until one is left, so a float sum adds in that tree order; other counts combine the lanes
  from first to last.

  Every shape compiles natively. The x86-64 backend keeps vectors of 128 bits (and 256 bits
  with AVX2, `-march=x86-64-v3`) in one register and splits other shapes into their lanes. A
  function other modules can call (`export` or `extern`) may take or return a vector of 8, 16,
  32 or 64 bytes, passed as C passes a GCC `__attribute__((vector_size(N)))` vector of the same
  lane type (on x86-64, 32-byte ones go in ymm registers only with AVX2; compile the C side to
  match). Other shapes, and vectors of `bool`, have no C rule and are an error there; pass a
  pointer instead. The AArch64 backend keeps 128-bit vectors in one q register, passes 8- and
  16-byte vectors in d and q registers, and bigger ones by reference as AAPCS64 does.

### Conversions

The only implicit conversions make a pointer or slice more restrictive: `^T` to `?^T`, `^T`
to `^const T`, both together, and `[]T` to `[]const T`. A value of type `never` (like `@trap()`) fits anywhere.
Everything else needs `as`:

| From | To | Result |
| --- | --- | --- |
| integer | integer | Truncates, or extends by the source's signedness. |
| `bool` | integer | 0 or 1. |
| integer | float | The nearest float. |
| float | integer | Truncates toward zero and saturates: NaN is 0, values out of range become the smallest or largest value. |
| float | float | Rounds to the nearest representable value. |
| pointer | pointer | The same address, with any pointee and qualifiers. |
| enum | integer | The member's value, converted like an integer of the enum's type. |
| integer | enum | Converted to the enum's integer type. Any value is allowed, not only members. |
| packed struct | integer, integer | packed struct | The same bits; the integer must have the struct's width. |
| pointer | integer, integer | pointer | The address as a number, and back. |

## Safety

Every HIL operation is defined, at every safety level. The level, chosen when the module is
lowered (`--safety=none|checks|full`, or `hil::lower_options`), decides what is checked at
run time; a failed check runs a trap instruction.

| Check | `none` | `checks` | `full` |
| --- | --- | --- | --- |
| Division by zero, `MIN / -1`, shifts by the width or more | trap | trap | trap |
| Overflow of integer `+ - *` and prefix `-` | wraps | traps | traps |
| `a[i]` on an array or slice with `i` outside `0 .. len - 1` (negative included) | not checked | traps | traps |
| Slicing with `low > high`, or `high` past the length of an array or slice | not checked | traps | traps |
| Using a null `?^T`: `p^`, `p.f`, `p[i]`, slicing, calling a `?^fun` | not checked | traps | traps |
| Reading or writing past a block from `malloc`, `calloc` or `realloc` | not checked | not checked | reports, traps |
| Using a heap block after `free`, freeing it twice, freeing memory `malloc` did not give | not checked | not checked | reports, traps |
| Reading or writing past a local variable or a global through a pointer | not checked | not checked | reports, traps |

`+% -% *%` wrap at every level. Indexing a pointer (`p[i]`) and slicing a pointer are not
bounds-checked, because a pointer has no length. Unchecked accesses outside an object, and
dereferencing null, have no defined result. Checks the optimizer can prove redundant cost
nothing at run time.

`safety=full` adds memory checks in the style of AddressSanitizer, through a runtime of
Alpine's own that every executable built with it carries (no sanitizer library is needed, and
it works with or without the C library). Every load and store through a pointer checks *shadow
memory*, one byte for every 8 bytes of memory that says how many of them may be used.
`malloc`, `calloc`, `realloc` and `free` go to the runtime's heap, which puts guard bytes around
each block and keeps freed blocks poisoned in a quarantine of the last 256 MiB freed before
reusing their memory. Local variables in memory and globals get guard bytes too. A failed check prints what
happened to standard error, such as `alpine: safety=full: heap-use-after-free: read of 8 bytes
at 0x00007f2937200014`, and traps. For now:

- A use after free is caught while the block is in quarantine, that is until another
  256 MiB has been freed after it.
- Only executables get the runtime; a shared library cannot be built with `safety=full`.
- Memory the C library allocates for itself (from `strdup`, say) is not checked, and a block
  from Alpine's `malloc` must not be freed by C code.
- The interpreter (`alpine hil run`) checks memory in its own way and runs `full` like
  `checks`.

## Values in memory

Structs, unions and arrays are values: assignment and passing copy them. They lower to LIL
aggregate values, and every function passes and returns them as the target's C ABI says (in
registers when small enough, otherwise in memory), so HIL and C functions can call each
other with structs by value. Locals live in stack slots in LIL, which the optimizer turns into
SSA values.

## Tools

```sh
alpine hil fmt program.hil              # print in canonical form
alpine hil check program.hil            # report errors only
alpine hil lower program.hil            # print the LIL it lowers to
alpine hil run program.hil main 5       # interpret a function with integer arguments
alpine build program.hil -o program     # compile and link an executable
alpine build program.hil -O2 -o program # optimized (-O1, -O2, -O3, -Os, -Oz)
alpine build program.hil -o program --safety=checks   # with run-time safety checks
alpine build program.hil -o program --safety=full     # and memory checks
alpine build program.hil --target=aarch64-linux -o program   # for AArch64 Linux
```
