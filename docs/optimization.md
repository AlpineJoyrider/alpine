# Optimization

LIL optimizations run in a pass pipeline between the frontend (or the LIL parser) and code
generation. This page describes the pass manager and the passes as of milestone 5. The plan for
each level is in [the design](design.md), decision 18.

## Using it

From the command line:

```
alpine build program.hil -O1 -o program        # optimize, then compile and link
alpine build program.lil --passes=dce -o prog  # any pipeline
alpine lil opt file.lil                        # print the module after -O1
alpine lil opt file.lil --passes=simplify-cfg,dce
```

From C++:

```cpp
#include "alpine/opt/pass.hpp"

auto passes = alpine::opt::parse_pipeline("O1");      // or default_pipeline(level::o1)
passes->set_verify_each(true);                         // optional: verify after every pass
if (auto r = passes->run(module); !r) { /* r.error() names the pass */ }
```

## Pipelines

A pipeline is a comma-separated list of pass names and level names. A level name expands to
that level's passes, so `O1,dce` runs the O1 pipeline and then one more `dce`.

| Level | Passes |
| --- | --- |
| `O0` | none |
| `O1` | simplification, `inline`, simplification |
| `O2`, `O3` | the O1 pipeline, until their own passes land |
| `Os`, `Oz` | the O1 pipeline, inlining only callees of up to 10 instructions |

Simplification is `simplify-cfg`, `mem2reg`, `sccp`, `simplify-cfg`, `instcombine`, `cse`, `dce`,
`simplify-cfg`. It runs before inlining, so callees are measured after they are simplified, and
again after, so inlined code is simplified in its new context.

From `-O1` up, the backend also uses its O1 strategy: linear-scan register allocation (see
[code generation](codegen.md)).

## The pass manager

- A **function pass** transforms one function definition; a **module pass** transforms the
  module. The pass manager runs function passes over every definition in module order.
- Each pass returns a `preserved_analyses` value saying what it left valid:
  `preserved_analyses::all()` when it changed nothing, `none()` when it changed anything, or
  `none().preserve_cfg()` when it changed instructions but not blocks or edges.
  `preserve<A>()` keeps one analysis by name.
- An **analysis** is a type with a `result`, `static constexpr bool cfg_only`, and
  `static result run(lil::function&, analysis_manager&)`. `analysis_manager::get<A>(f)` computes
  it on first use and caches it per function until a pass invalidates it. Analyses that depend
  only on the control-flow graph (`cfg_only`, such as `opt::dominators`) survive passes that
  preserve the CFG.
- With `set_verify_each(true)` the module is verified after every pass, and the first failure
  names the pass that broke it. The CLI and the test runner always verify.

## Passes

### `dce`: dead-code elimination

Mark and sweep. Instructions with side effects are live, and so is everything they use; an
edge argument is live only when the block parameter it is passed to is live. Everything else
goes: unused instructions, whole dead chains, and block parameters nothing reads (with their
arguments on every edge), including loop variables that are only passed around the loop.

These always stay: stores, calls, volatile loads, terminators, and divisions or remainders
that might trap (a divisor that is not a nonzero constant, or a signed division by -1, which
can overflow). `opt::has_side_effects` is the shared definition.

### `mem2reg`: promote stack slots to SSA values

Frontends such as HIL lowering give every local variable an `alloca` and access it with loads
and stores. `mem2reg` turns those slots into SSA values, which is what makes the rest of the
pipeline effective.

A slot is promoted when it is an `alloca` in the entry block of a first-class type (integer,
float, pointer or vector), and every use is a non-volatile `load` of exactly that type or a
non-volatile `store` of a value of that type *to* it. A slot whose address escapes (passed to a
call, stored, offset with `ptradd`), is read as another type, or holds an aggregate stays in
memory.

The algorithm is the classic SSA construction with block parameters in place of phi nodes:

1. Dominance frontiers come from the cached `dominators` analysis.
2. For each slot, block parameters go at the iterated dominance frontier of the blocks that
   store to it, but only where the slot's value is live on entry (pruned SSA), so a variable
   that is dead after a join gets no parameter. New parameters follow the block's own.
3. A walk of the dominator tree replaces each load with the slot's current value and appends
   the current value to every edge into a block with new parameters. A load before any store
   reads `poison`. Unreachable blocks are rewritten the same way, with every slot `poison`.
4. The loads, stores and slots are deleted. The CFG is unchanged, so CFG analyses stay valid.

### `sccp`: sparse conditional constant propagation

Wegman and Zadeck's algorithm. Each value is unknown, a constant, or overdefined; only blocks
reached through executable edges are evaluated, and a block parameter is the meet of the
arguments on its executable incoming edges. So a constant condition makes one side of a branch
dead, and the values from that side do not spoil the join. Poison meets any constant as that
constant (it may be refined to any value), and a branch on poison takes no edge.

Values proven constant are replaced; branches on them are left for the `simplify-cfg` that
follows, which deletes the dead blocks.

### `instcombine`: instruction combining

A worklist of local rewrites, each checked exhaustively against the interpreter (see Testing):

- Constant folding with `opt::fold` (integer arithmetic, compares, integer casts, select,
  freeze). Folding follows the interpreter exactly, including the poison rules of `nsw`, `nuw`
  and `exact`, and never folds undefined behavior such as division by zero.
- Identities: `x + 0`, `x * 1`, `x * 0`, `x & -1`, `x & 0`, `x | 0`, `x | -1`, `x ^ 0`,
  shifts by 0, `x / 1`, `x % 1`, `x - x`, `x ^ x`, `x & x`, `x | x`; compares of a value with
  itself, `x <u 0`, `x >=u 0`, and `icmp.ne i1 x, false` / `icmp.eq i1 x, true`.
- Canonical forms: constants on the right of commutative operations and compares (swapping
  the predicate), `x - c` as `x + (-c)`.
- Reassociation: `(x op c1) op c2` becomes `x op (c1 op c2)` for `add`, `mul`, `and`, `or` and
  `xor` when the inner result has no other use (wrap flags are dropped).
- Powers of two: `mul x, 2^k` becomes `shl` (keeping `nuw`, and `nsw` unless `2^k` is the sign
  bit), `udiv x, 2^k` becomes `lshr` (keeping `exact`), `urem x, 2^k` becomes `and`.
- Casts and selects: `trunc (zext/sext x)` back to `x`'s type is `x`; `zext (zext x)`,
  `sext (sext x)` and `trunc (trunc x)` are one cast; `select c, x, x`, selects on constants and
  `select c, true, false` simplify.

### `cse`: common subexpression elimination

A walk of the dominator tree with a scoped table of pure operations (arithmetic, compares,
casts, select, `ptradd`), keyed by opcode, type, flags, predicate and operands (sorted for
commutative operations). An operation that a dominating identical one already computed reuses
its result. Divisions qualify, since the dominating one already ran without trapping. Loads,
calls and `freeze` never do.

### `inline`: a small inliner

A module pass. A call is inlined when the callee is a definition in the module, the call
site's signature matches it exactly, it returns `void` or a first-class value, it is not the
calling function itself, and it has at most 30 instructions (10 at `Os` and `Oz`).

- Functions are visited callees first (a post-order of the call graph), so a callee's own small
  calls are already inlined when it is measured. Call sites that inlining creates are not
  inlined again in the same run, so recursion is inlined at most one level and the pass ends.
- The calling block is split at the call. The callee's blocks are copied in (named
  `callee.block`), each `ret v` becomes `jmp callee.ret(v)`, and the continuation block's
  parameter replaces the call's result.
- Allocas in the callee's entry block move to the caller's entry block, so they are allocated
  once, even when the call is in a loop, and `mem2reg` can promote them.
- Internal functions left with no uses (calls, address uses, or global initializers) are
  deleted. Exported functions are kept for other modules.

### `simplify-cfg`: CFG simplification

Repeats these until nothing changes:

1. A `br` on a constant, a `switch` on a constant, and a `br` or `switch` whose edges all go to
   the same block with the same arguments become a `jmp`.
2. Blocks that the entry cannot reach are removed.
3. An empty block (no parameters, only `jmp T(args)`) is skipped: edges into it go straight to
   `T` with its arguments, which dominate the empty block and so every edge into it. Chains of
   empty blocks collapse at once; a cycle of empty blocks is left alone.
4. A block whose only incoming edge is an unconditional `jmp` from another block is merged into
   it, and its parameters are replaced by the jump's arguments.

## Testing

- `RUN: opt <pipeline>` file tests run a pipeline and match the printed LIL against `CHECK`
  lines (`tests/lil/opt_*.lil`). The printed result must also parse and verify.
- Every `RUN: run` test runs twice: unoptimized, then after `-O1`. Each run is interpreted and,
  on x86-64 Linux, also compiled and run natively; all four outputs must match. A test whose
  unoptimized run fails (a trap or undefined behavior) is not compared after `-O1`, since the
  optimizer may assume undefined behavior does not happen. The function a test calls is made
  external first, as an entry point, so the inliner keeps it.
- Unit tests in `tests/unit/opt_test.cpp` cover pipeline parsing, analysis caching and
  invalidation, and verify-each.
- `tests/unit/opt_exhaustive_test.cpp` uses the interpreter as the reference:
  - `opt::fold` must agree with the interpreter for every integer binary operation and flag
    combination and every compare predicate, on every pair of `i4` inputs, poison included.
  - Thousands of small functions (`op x, c`, `op c, x`, `op x, x`, chains `(x op c1) op c2`,
    compares, cast pairs, selects) are optimized with `instcombine` and with `O1`, and the
    result must refine the original on every input: wherever the original returns a value that
    is not poison, the optimized function returns the same value. At `i4` every constant is
    covered; at `i8` every input is covered for the constants where rules change behavior
    (small values, powers of two and their neighbors, and the signed and unsigned extremes).
