# Optimization

LIL optimizations run in a pass pipeline between the frontend (or the LIL parser) and code
generation. This page describes the pass manager, the analyses, every pass, and the pipelines
of the optimization levels `-O0` to `-O3`, `-Os` and `-Oz`. The plan for each level is in
[the design](design.md), decisions 17 to 22, and what of it is still missing is in its
[implementation status](design.md#implementation-status).

## Using it

From the command line:

```
alpine build program.hil -O1 -o program        # optimize, then compile and link
alpine build program.lil --passes=dce -o prog  # any pipeline
alpine lil opt file.lil                        # print the module after -O1
alpine lil opt file.lil --passes=simplify-cfg,dce
```

From C++ (see the [API guide](api.md#optimizing), which also shows how to write a pass):

```cpp
#include "alpine/opt/pass.hpp"

auto passes = alpine::opt::parse_pipeline("O2");      // or default_pipeline(level::o2)
passes->set_verify_each(true);                         // optional: verify after every pass
if (auto r = passes->run(module); !r) { /* r.error() names the pass */ }
```

The pipeline only optimizes LIL. The backend's level is a separate option
(`codegen::options::opt`); the `alpine` tool sets both from one `-O` flag, while
`--passes=...` leaves the backend at O0.

## Pipelines

A pipeline is a comma-separated list of pass names and level names. A level name expands to
that level's passes, so `O1,dce` runs the O1 pipeline and then one more `dce`.

| Level | Passes |
| --- | --- |
| `O0` | none |
| `O1` | simplification, `inline`, simplification |
| `O2` | simplification, `ipsccp`, `globalopt`, `deadargelim`, `inline-cost`, simplification, then the loop passes |
| `O3` | the O2 pipeline with function specialization after `ipsccp`, partial inlining before the inliner, loop distribution and fusion before rotation, a larger inlining threshold and unrolling budget, and partial unrolling |
| `Os`, `Oz` | the O2 pipeline without `loop-unswitch`, `loop-vectorize`, `loop-unroll` and `slp-vectorize`, and with a lower inlining threshold. `Oz` differs from `Os` only in the backend: dropping jump threading or strength reduction, or lowering the inlining threshold further, made the test programs larger |

Simplification is `simplify-cfg`, `mem2reg`, `sccp`, `simplify-cfg`, `instcombine`, `cse`, `dce`,
`simplify-cfg`. From `O2` it also has `sroa` in front of `mem2reg`, `tailcallelim` after
`instcombine`, and `gvn`, `dse` in place of `cse`. It runs before inlining, so callees are
measured after they are simplified, and again after, so inlined code is simplified in its new
context.

From `O2` the interprocedural passes run between the two: `ipsccp` propagates constants into
and out of functions, at `O3` `function-specialize` copies functions for constants that only
some calls pass, `globalopt` folds loads of globals that are never written and deletes
globals that are never read, and `deadargelim` removes the parameters and results that this
leaves unused. At `O3`, `partial-inline` then splits the early-return test off functions too big
to inline. The inliner then measures callees that are already smaller.

The loop passes are (at `O3`, `loop-distribute` and `loop-fusion`, then) `loop-rotate`, `licm`, `loop-unswitch`, `indvars`, `loop-vectorize`,
`loop-unroll`, then a
cleanup: `sccp`, `simplify-cfg`, `instcombine`, `jump-threading`, `simplify-cfg`, `gvn`, `dse`,
then `slp-vectorize`, and finally `loop-strength-reduce`, `dce`, `simplify-cfg`. Rotation comes first so that the
first block of each loop runs whenever the loop does, which lets LICM move its loads out;
unswitching comes after LICM, which may have made a condition invariant. `indvars` runs before
unrolling so that loops it deletes are not unrolled, and the cleanup folds the unrolled copies.
The loop vectorizer comes before unrolling, which would otherwise copy the body it needs to
see as one trip; the vector loop it makes can then be unrolled. The SLP vectorizer comes after
the cleanup, when unrolled copies and inlined code have been simplified and stores that are
overwritten have been removed.
Strength reduction comes last, because the multiplications it replaces are what GVN and
instcombine simplify best.

From `-O1` up, the backend also uses its optimizing strategy: linear-scan register allocation,
peephole rewrites and block placement, plus the machine scheduler at `-O2` and `-O3` (x86-64)
and the machine outliner at `-Os` and `-Oz` (see [code generation](codegen.md)).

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

## Analyses

Besides `opt::dominators`, passes can ask the analysis manager for:

- **`opt::loops`** (`opt::loop_info`, in `alpine/opt/loops.hpp`): the natural loops of a
  function and how they nest. A loop has a header, its blocks (header first), its latches (the
  blocks that branch back to the header), its exit blocks, a depth, and a preheader when the
  header has exactly one predecessor outside the loop and that block only branches to the
  header. Back edges come from the dominator tree, so loops in unreachable code, and cycles
  without a dominating header (irreducible control flow), are not loops. It depends only on
  the CFG.
- **`opt::aliases`** (`opt::alias_analysis`, in `alpine/opt/alias.hpp`): basic alias analysis.
  It answers whether two memory locations (a pointer and a size) can overlap with no, may or
  must, from the pointers alone:
  - a pointer is split into a base object and an offset by walking back through `ptradd`; two
    pointers into the same object alias when their constant ranges overlap;
  - different allocas, globals and functions are different objects;
  - an alloca never aliases an argument, because arguments exist before the alloca does;
  - an alloca whose address does not escape (it is only loaded from, stored to, offset and
    compared) aliases nothing that is not derived from it, and no call can access it.

  `gvn` and `dse` use it.
- **`opt::memory_ssa_analysis`** (`opt::memory_ssa`, in `alpine/opt/memory_ssa.hpp`): memory
  SSA. It treats memory as one SSA variable with versions:
  - the entry version is memory as the function finds it;
  - a *def* is an instruction that may change memory (a store, a call, or a volatile load) and
    makes a new version;
  - a *use* reads a version without changing it. That is a load, or a `ret`, which hands
    memory back to the caller;
  - a *phi* merges the versions that arrive at a block.

  Phis go at the iterated dominance frontier of the blocks with defs. A walk over the
  dominator tree then links each access to the version before it, and each version to its
  users. `clobbering(version, location)` walks up from a version to the nearest def that may
  write the location. It passes a phi only when every incoming path leads to the same def,
  ignoring paths that only come back around to the phi. It also passes a phi only when the
  location's pointer is defined in a block that strictly dominates the phi's block. Otherwise
  the walk could cross a back edge and compare the address with the stores of an earlier
  trip, where the same SSA pointer names other bytes. `print()` writes the function with each
  version noted, as `; 3 = def(1)`, `; use(3)` and `; 1 = phi(entry: 2, loop: 3)`. It does not
  follow changes to the function, so a pass that changes memory instructions rebuilds it. `dse`
  and `licm` use it.

Loop passes also use **`opt::scalar_evolution`** (in `alpine/opt/scev.hpp`), built for one
loop with a preheader and a single latch rather than through the analysis manager:

- **Induction variables** are integer header parameters whose value on the back edge is the
  parameter plus or minus constants, directly or through a chain of `add`s and `sub`s (as
  unrolling leaves). Each has a start (the preheader's argument) and a constant step; all
  arithmetic wraps at the variable's width.
- **`evaluate(v, iv)`** expresses a value as an affine function of one variable:
  `scale * iv + constant + sum of coefficient * invariant`, through `add`, `sub`, and `mul` and
  `shl` by constants.
- **`trip_count(limit)`** finds how many times the body runs when the latch is the only block
  that leaves the loop and the exit test depends only on variables with constant starts: it
  steps the variables through the test with constant folding, up to `limit` trips. Stepping
  instead of solving keeps it exact for any predicate and for counters that wrap.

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

### `gvn`: global value numbering

Replaces an instruction whose value is already available. Instructions are visited in reverse
post-order, and a value is available at a point when an instruction that runs before it on
every path (one that dominates it) computes it:

- a **pure** instruction (arithmetic, compares, casts, selects, `ptradd`, and divisions, since a
  dominating identical division has already run without trapping) with the same opcode, flags,
  types and operands, commutative operands in either order;
- a **load** of the same type from the same address (the same pointer, or the same object and
  constant offset), when an earlier load read those bytes or a store wrote them, and nothing
  that may write them runs in between. "In between" covers every block on a path from the
  earlier instruction to the load; alias analysis decides what may write (stores that may
  overlap, calls that may access the bytes). The search gives up beyond 256 blocks.

When no single instruction dominates, GVN looks at the end of each predecessor of the block:

- if every predecessor has the value, it becomes a new block parameter, and each edge passes
  its value;
- if all but one have it, and that predecessor only jumps to this block, the instruction is
  copied to the end of that predecessor first: **partial redundancy elimination**. A load is
  copied only when it runs whenever its block runs (nothing before it in the block can trap or
  call), and only when nothing before it in the block may write its bytes. Divisions that may
  trap are never copied.

The values at the ends of predecessors include values from later in the function, so a
loop header's predecessors are its preheader and its latches. A load or expression in the
header that the loop does not change moves to the preheader and is carried around the loop;
a load of a cell the loop updates becomes a loop-carried value, and only the store remains in
the loop. Operands must be available in the predecessors, so an instruction that uses one of
its block's own parameters is not merged (that would need translating the operands into each
predecessor).

At O2 and above, `gvn` replaces `cse`.

### `dse`: dead store elimination

Deletes a non-volatile store when nothing can read what it wrote. Both rules work on memory
SSA, so they reach across blocks:

1. **On every path from the store, its bytes are overwritten or die before anything may read
   them.** The pass follows the store's memory SSA users, and through defs and phis their
   users in turn:
   - a path ends at a store that writes every byte;
   - a path also ends at the store itself, reached again around a loop;
   - a return ends a path when the bytes are in one of the function's allocas, which die on
     return. Otherwise a return reads them;
   - a load that may overlap, a call that may access the bytes, or a volatile load keeps the
     store;
   - the walk crosses a phi only when the store's pointer is defined above it. Inside a loop,
     the next trip's store through the same SSA pointer may write other bytes.

   This covers a store overwritten later in its block, one overwritten on both sides of a
   branch or after a loop that does not touch it, and a stack slot that is never read again.
2. **It stores a value loaded from the same address, with no write to it in between.** The
   nearest write to those bytes above the load and above the store is the same.

LIL has no `memcpy` instruction: a copy of a struct is an aggregate load and store, so GVN and
DSE together do the work of a memcpy optimizer. A load from a temporary that a struct was
copied into is forwarded from the copy's load, and the stores to the temporary, now unread,
are deleted.

### `inline` and `inline-cost`: the inliner

A module pass. A call can be inlined when the callee is a definition in the module, the call
site's signature matches it exactly, and it is not the calling function itself. Whether it is
inlined depends on its cost:

- **Without the cost model** (`O1`, and the `inline` pass): the callee must return `void` or a
  first-class value and have at most 30 instructions.
- **With the cost model** (`O2` and up, and the `inline-cost` pass): the cost of a call is the
  callee's size, with allocas and jumps free and calls counting three, minus what inlining
  saves at that call. That is 3 for the call, 1 for each argument, and, for each argument that
  is a constant, the number of its uses in the callee, plus 4 when it decides a compare or
  branch (which then folds). The call is inlined when the cost is at most the threshold. An
  internal callee whose only use is this call is deleted afterwards, so it also passes when
  its cost is at most the larger single-call threshold. A caller does not grow past 4,000
  instructions.

  | Level | Threshold | Single call |
  | --- | ---: | ---: |
  | `O2` | 60 | 600 |
  | `O3` | 120 | 1000 |
  | `Os`, `Oz` | 10 | 600 |

How it works:

- Functions are visited callees first (a post-order of the call graph), so a callee's own
  calls are already inlined when it is measured. Call sites that inlining creates are not
  inlined again in the same run, so recursion is inlined at most one level and the pass ends.
- The calling block is split at the call. The callee's blocks are copied in (named
  `callee.block`), each `ret v` becomes `jmp callee.ret(v)`, and the continuation block's
  parameter replaces the call's result.
- A callee that returns an aggregate (which a block parameter cannot hold) returns through a
  new `callee.result` alloca in the caller's entry block: each `ret v` stores `v` there, and
  the continuation loads it. SROA then splits the slot, so a struct returned by value ends up
  in registers.
- Allocas in the callee's entry block move to the caller's entry block, so they are allocated
  once, even when the call is in a loop, and `mem2reg` can promote them.
- Internal functions left with no uses (calls, address uses, or global initializers) are
  deleted. Exported functions are kept for other modules.
- Calls to a function marked `noinline` are never inlined.

### `partial-inline`: partial inlining

A module pass, at `O3` only, right before the inliner. It looks for functions that the inliner
would not take whole (more instructions than its threshold, or its single-call threshold for an
internal function called once, or any function that calls itself) and that start with a quick
test:

- the entry block has no side effects (no stores, calls, allocas or volatile loads) and ends
  in a two-way `br`;
- one target returns, has no side effects either, and is reached only from the entry block;
- together the two blocks have at most 12 instructions.

The function keeps the entry block and the early return. The other side becomes a block that
calls `f.outlined`, an internal `noinline` copy of the whole function, with the same arguments
and returns its result. The blocks no longer reached are deleted. The function is now small, so
the inliner copies the test into every caller, and the call runs only on the slow path:

```
func @count(i64 %n) -> i64 {         func @count(i64 %n) -> i64 {
entry:                               entry:
    %done = icmp.ult i64 %n, 2           %done = icmp.ult i64 %n, 2
    br %done, base, more                 br %done, base, more.call
base:                                base:
    ret %n                               ret %n
more:                                more.call:
    ...                                  %0 = call i64 @count.outlined(i64 %n)
    %r = call i64 @count(i64 %m)         ret %0
    ...                              }
}
```

The copy repeats the test, which is why the entry block must be free of side effects. Its
recursive calls still call `f`, and the inliner inlines `f` there too, so for a recursive
function the base case is tested before each call rather than after. The copy is `noinline` so
that the inliner does not put it back into `f`, its only caller.

### Interprocedural passes

These work on functions **whose calls are all known**: internal definitions whose every use
is the callee of a direct call with the exact signature. Their address is never taken, so no
call can come from elsewhere.

- **`ipsccp`** runs the SCCP solver over the whole module. For a function whose calls are all
  known, a parameter is the meet of the arguments of the calls that run, and a call's result
  is the meet of the values its callee's returns that run return. It starts optimistic
  (nothing reached) and solves every function in rounds until no parameter or result changes.
  Cells only move down the lattice, so this ends. Arguments of calls in blocks that never run
  do not count, so a constant can flow in past a call that some branch rules out.
- **`globalopt`** looks at each global's uses, through `ptradd` chains:
  - a `const` global, or an internal one whose address never escapes and that nothing stores
    to (which then becomes `const`): loads at constant offsets are replaced by the
    initializer's bytes (integers and floats of any width, null pointers from zeroed memory,
    and a scalar initializer when read whole);
  - an internal global whose address never escapes and that nothing loads from: its stores
    are deleted;
  - an internal global left without uses is deleted.

  A volatile access, or any other use of the address (passing it to a call, storing it,
  comparing it), counts as escaping.
- **`function-specialize`** (`O3` only) copies a function for the constants that some of its
  calls pass to parameters that decide something: an operand of a compare, the value a
  `switch`, `br` or `select` tests, a shift or division amount, or a callee. The calls that
  pass those constants call the copy, in which the parameters are replaced by them, and the
  later simplification folds what they decide. Calls are grouped by the constants they pass;
  the most common groups get copies, at most three per function of at most 300
  instructions, and not when every call passes the same constants (`ipsccp` already handles
  that). A recursive call in a copy that passes the copy's constants on calls the copy. The
  parameters are then unused in the copies, and `deadargelim`, which runs next, removes them.
- **`deadargelim`** removes parameters that the body never uses, from the function and from
  every call. When no call uses the result, the function returns `void` instead. A parameter
  that is only passed on to a recursive call still counts as used.
- **`tailcallelim`** (a function pass): a call of the function to itself that is followed
  directly by a return of its result (or, for a `void` function, by `ret`) becomes a jump back
  to the start. The body moves to a `tailrecurse` block whose parameters replace the
  arguments, and the entry block jumps to it. Functions with allocas are left alone, because a
  recursive call might receive the address of its caller's slot. Calls whose result is used
  for more work, such as `n * fact(n - 1)`, are not changed.

### `sroa`: scalar replacement of aggregates

Splits a stack slot holding a struct or array into one slot per field, so that `mem2reg` can
then promote each field. HIL puts every local variable in a slot and reaches fields with
`ptradd`, so without SROA a struct local stays in memory.

1. A slot qualifies when it is an alloca in the entry block, and every use of its address,
   directly or through `ptradd` by a constant, is a non-volatile load or store inside the slot.
   A slot whose address escapes, or that is indexed with a variable, is left alone.
2. Each access is laid out at its byte offset. An access of a struct or array counts as one
   access per scalar or vector field (at most 32). Accesses at the same offset must have the
   same type and must not partly overlap; otherwise the slot is left alone. Each field that is
   accessed gets its own alloca.
3. Accesses of one field are pointed at the new alloca. Aggregate accesses are rewritten
   field by field:
   - a copy (an aggregate load whose every use stores it) becomes a load of each field where
     the aggregate was loaded and a store of each field where it was stored;
   - an aggregate that comes from a call or argument, or is passed to a call or returned,
     goes through a temporary slot, which is where the backend keeps aggregates anyway.

Bytes that no field covers (padding) are not copied: padding is poison in LIL.

### Loop canonical form (`loop-simplify`)

The loop passes first bring every loop into a canonical form, which `loop-simplify` also does
on its own:

- **Preheader:** a block outside the loop whose only successor is the header and which is the
  header's only predecessor outside the loop. Where there is none, a new block is put in front
  of the header, with the header's parameters, and the outside edges go to it.
- **Dedicated exits:** every block a loop exits to is entered only from inside the loop. An
  exit block that is also entered from outside gets a new block in front of it for the loop's
  edges.

Unswitching also needs **loop-closed SSA**: every value the loop defines and code after the
loop uses goes through a parameter of the exit block on the way out, so that a copy of the
loop can pass its own value.

### `licm`: loop-invariant code motion

Moves instructions whose operands are all defined outside the loop to the end of its
preheader, innermost loops first, so an instruction can leave several loops in one run:

- pure instructions that cannot trap (divisions by a value that may be zero or -1 stay);
- loads that nothing in the loop may write, when running them in the preheader is safe. On
  memory SSA, the nearest write to their bytes above the load (`clobbering`) is outside the
  loop. Running in the preheader is safe when the load is in the header before anything that
  may trap or call, so it runs whenever the preheader does, or when it reads inside a global
  or alloca at a constant offset, which always exists.

A load inside a branch of the loop body may only run on some iterations, possibly none, and
could fault where the original never did: it stays (but see `loop-rotate`).

**Scalar promotion.** Then, for each loop with dedicated exits, LICM tries each invariant
address the loop stores to. That works when every access to the address in the loop is a
plain load or store of it, all of one type, and no other access or call in the loop may touch
its bytes. The value is then loaded in the preheader and stored back at the start of every
exit block. In between, the loop works on a new stack slot, which `mem2reg` (run right after)
turns into block parameters, so a global counter lives in a register for the whole loop. The
preheader's load and the exits' stores must be safe even on paths where the loop did not
access the address. That holds when:

- the address is inside a global (not `const`) or alloca at a constant offset; or
- the loop makes no calls, the first instruction of the header that may trap is an access to
  the address, and the header stores to it. Then entering the loop always reads the address,
  and leaving it always comes after a store.

Each loop promotes up to 8 addresses.

### `loop-rotate`: loop rotation

Turns a loop that tests at the top (header `br c, body, exit`) into one that tests at the
bottom: the header's code is copied to the end of the preheader, as a guard that skips the
loop, and to the end of the latch, in place of the jump back. The body becomes the header.
Each iteration then runs one branch instead of two, and the new header runs whenever the
loop is entered. It applies when the loop has a preheader and a single latch ending in a jump,
the body is entered only from the header, and the header has at most 16 instructions, none
with side effects (loads are fine: each copy runs where the original would). Values the header
defines and later code uses become parameters of the body and of the exit.

### `loop-unswitch`: loop unswitching

When a loop branches on a condition that is defined outside it, the loop is copied and the
preheader branches on the condition to pick the original or the copy. Inside the original the
condition is replaced by `true`, inside the copy by `false`, so SCCP and CFG simplification
then delete the branch and the code it skips from each. Only loops of up to 64 instructions are
copied, at most four per function, and not at `Os` or `Oz`.

### `jump-threading`: jump threading

When a block's branch is decided by the arguments of one of its incoming edges, that edge gets
its own copy of the block, which jumps straight to the successor the branch would take. The
block's instructions are evaluated with constant folding on each edge's arguments. The
typical case is the join of a short-circuit `&&` or `||`, where one path passes a constant
flag. The block must have at most six instructions besides the branch, none with side effects
or loads, and none of its values may be used outside it (the copies would not dominate those
uses). Blocks that are no longer reached are removed by CFG simplification.

### `indvars`: exit values and loop deletion

For a loop with a constant trip count, a value that code after the loop uses and that is an
affine function of an induction variable is replaced there by its closed form: the variable's
last value is `start + (trips - 1) * step`, computed at compile time, plus the invariant terms,
computed after the loop. A loop then left without effects (no stores, calls, or other
instructions that may have side effects or trap) and with no value used after it is deleted:
its preheader jumps straight to the exit. Loops are stepped through at most 65,536 trips.

### `loop-unroll`: loop unrolling

Copies the body of a loop with a constant trip count:

- **Fully**, when it runs at most 64 times and trips times its size is within the budget (160
  instructions, 400 at `O3`): the copies run one after the other, and the last one leaves the
  loop. The exit tests of the others become constant and are folded by the cleanup.
- **Partially**, at `O3` only, when full unrolling does not fit: by 8, 4 or 2 copies, the
  largest that divides the trip count and fits the budget. Only the last copy keeps the exit
  test, since the trip count is a multiple of the factor.

Innermost loops go first, so an inner loop unrolled fully can make its outer loop small enough
to unroll. The loop is put in loop-closed SSA form first so that each copy passes its own
values to the exit.

### `loop-distribute` and `loop-fusion`: loop distribution and fusion

Two function passes, at `O3` only, that run before rotation, while loops still test at the
top. They work on innermost loops of this shape: a header whose only parameter is an induction
variable `i` and whose only instructions are `icmp.<p> i, %n` against a loop-invariant bound and
a `br` to the body or out of the loop; one latch that jumps back with the next value; memory
accessed only by non-volatile loads and stores (no calls); and no value used after the loop.

Both change the order of memory accesses across trips. Running all of loop A before loop B,
instead of one trip of each in turn, moves A's accesses in later trips ahead of B's in earlier
trips. That is allowed for each pair of accesses, one of them a store, when:

- alias analysis says they never overlap; or
- both addresses are `base + stride * i + offset` with the same base, stride and invariant
  terms, and the offsets keep A's later trips clear of B's bytes. With a positive stride that
  means `offset_A + stride >= offset_B + size_B`, which allows the same element in the same
  trip and anything behind it.

Two arguments may point into the same array, so accesses through different pointer arguments
never pass. Accesses to different globals or allocas, or to the same pointer at different
offsets, can.

**`loop-distribute`** splits a loop whose body is one block. Each store starts a partition
with the instructions it needs. Pure instructions may end up in several partitions, while
stores that use the same load share one. Partitions are ordered by their first access. Any
two that may not run in that order are merged; in the same trip this includes a load of the
later partition that comes before a store of the earlier one. A partition is *recurrent* when
one of its stores may touch bytes that another of its accesses touches in a different trip,
like `a[i + 1] = a[i] + b[i]`. Neighboring partitions of the same kind are merged. If more
than one partition is left, each partition after the first gets a copy of the loop, from which
everything else is deleted, chained after the previous one on the exit. That way the
vectorizer can take the partitions without a recurrence:

```
for i: a[i+1] = a[i] + b[i]        for i: a[i+1] = a[i] + b[i]
       c[i] = d[i] * 3              for i: c[i] = d[i] * 3     (vectorizes)
```

**`loop-fusion`** merges two such loops when the first one's exit leads straight to the
second one's header, through blocks that only jump. The loops must have the same start value,
step, compare and bound, and either both are recurrent or neither is. Distribution has just
separated loops of different kinds, and fusing them would undo it. The second body runs after
the first in each trip. Its induction variable is replaced by the first one's, the first latch
jumps to the second body, and the second latch jumps back to the first header.

### `loop-vectorize`: loop vectorization

Runs innermost loops VF trips at a time in 128-bit vectors, or 256-bit ones when the module's
CPU has AVX2 (`cpu "x86-64-v3"`, or `-march=x86-64-v3` or later). A candidate has one block that
tests at the bottom (as `loop-rotate` leaves it), a preheader, an induction variable that steps
by one and is compared after the step against an invariant bound (`slt`, `ult` or `ne`, either
way round), and only that variable and reductions as header parameters. Every vector value has
the same lane width W of 8, 16, 32 or 64 bits (integers, `f32` or `f64`), so VF is 128 / W, or
256 / W with AVX2; compares give masks of W-bit lanes. The backend keeps masks 128 bits wide, so
a loop with compares stays at 128 / W lanes even with AVX2.

- **Addresses** stay scalar: the integer arithmetic on the induction variable that leads to
  them is copied into the vector loop for the first lane of each vector trip.
- **Loads and stores** must be consecutive: the address, walked back through `ptradd`s to an
  invariant base, must grow by the access's own size each trip. They become vector loads and
  stores with the scalar access's alignment.
- **Arithmetic** becomes the same operation on vectors: `add`, `sub`, `and`, `or`, `xor`,
  `mul` (16 and 32 bits), shifts by a constant, float arithmetic, compares, `select` on a mask
  from a compare, `zext` and `sext` of a mask, bitcasts and `i32`/`f32` conversions. These are
  what SSE2 does in a few instructions; anything else (64-bit multiplies, shifts by varying
  amounts, divisions, calls, volatile accesses) leaves the loop alone. Invariant operands are
  splatted in front of the loop, and the induction variable used as a value is carried as a
  vector `<i, i+1, ...>`.
- **Reductions**: a header parameter updated only by `add`, `mul`, `and`, `or` or `xor` with
  another value (or `fadd` and `fmul` with the `reassoc` flag) accumulates VF partial results
  in a vector that starts as `<init, identity, ...>`. After the loop, shuffles that move the
  upper half of the lanes still in use down (leaving the rest poison) combine them in log2(VF)
  steps: with AVX2 the first is one `vextracti128`, and the others are `pshufd`.

Memory dependences between trips must be absent: a store and another access through the same
base must touch the same element in each trip (`a[i] = a[i] + 1`, not `a[i + 1] = a[i]`).
Accesses through different bases that alias analysis cannot separate are checked at run time,
up to eight pairs: their address ranges over the whole loop must not overlap.

The vector loop goes in front of the original, which runs the remaining trips:

```
preheader:      count = n - start; vector loop if start < n, count >= VF and no overlap
vector.ph:      end = start + count rounded down to VF; splats; initial accumulators
vector(j, ...): one vector trip; j += VF until j == end
middle(...):    reduce; leave if count is a multiple of VF, else scalar.ph(end, reduced...)
scalar.ph(...): the original loop from there
```

Values the loop passes out (the induction variable before or after its step, reductions and
invariants) are computed in `middle` for the exit. The pass runs at `O2` and `O3`, not when
optimizing for size.

### `slp-vectorize`: straight-line vectorization

Turns groups of scalar operations in one block that do the same thing to neighboring memory
into vector operations. Seeds are VF stores (VF = 128 / W for W-bit integers, `f32` or `f64`)
to consecutive addresses: the same base and non-constant offsets, with constant offsets one
element apart. Each store of a block starts a seed with the nearest stores to the next
elements. With AVX2, seeds of 256 / W stores are tried first, then seeds of 128 / W.

From the stored values a tree of bundles grows through the operands, one value per lane:

- Instructions of the same block with the same opcode, type and flags, each used only by its
  own lane of the bundle above, become one vector instruction. The operations are those of
  `loop-vectorize` without compares, selects and casts. For commutative operations, the
  operands of each lane are swapped if that lines them up better with the previous lane's (a
  load of the next element counts most).
- Loads from consecutive addresses become one vector load.
- Constants become a vector constant, one value in every lane is splatted, and anything else
  is gathered with `insertelement`, one per lane (three instructions per lane in a 256-bit
  vector, which the backend inserts through memory). Bundles deeper than 12 are gathered.

The tree is vectorized when it has fewer instructions than the scalar code it replaces.
Each vector instruction goes where the last scalar of its bundle was, and the vector store
where the last store of the seed was. That moves loads down to the last load of their bundle
and the seed's stores down to the last of them, so the pass checks with alias analysis that
no store in between overlaps a moved load, no access in between overlaps a moved store, and
every load of the tree that came after one of the seed's stores does not overlap it. It also
refuses a seed with a call anywhere among them. The scalar code left unused is deleted.

### `loop-strength-reduce`: strength reduction

Values that grow by a constant each trip become induction variables of their own, so the loop
adds instead of multiplying:

- `ptradd base, offset`, with an invariant base and an offset that is an affine function of an
  induction variable, becomes a pointer that starts at `base + offset(start)` in the preheader
  and moves by `scale * step` each trip.
- A `mul` or `shl` that is an affine function of an induction variable becomes an integer
  variable that grows by `scale * step`.

Values whose functions differ only by a constant (`p + 8i` and `p + 8i + 8`, as an unrolled
loop has) share one variable plus a constant offset, which the backend folds into the address.
Only innermost loops are reduced, with at most four new variables each, to bound register
pressure. The update goes just before the exit test's compare, so the backend can still fuse
the compare with the branch.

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
- Every `RUN: run` test runs six times: unoptimized, and after `-O1`, `-O2`, `-O3`, `-Os` and
  `-Oz`. Each run is interpreted and, on x86-64 Linux, also compiled and run natively (with the
  backend of the same level), and again for AArch64 where it can run (natively or under
  qemu-aarch64); all outputs must match. A test whose unoptimized run fails (a trap or
  undefined behavior) is not compared after optimization, since the optimizer may assume
  undefined behavior does not happen. The function a test calls is made external first, as an
  entry point, so the inliner keeps it.
- Unit tests in `tests/unit/opt_test.cpp` cover pipeline parsing, analysis caching and
  invalidation, verify-each, loop nests, alias queries, scalar evolution, and the inliner's
  cost model (with small thresholds, so each saving decides a call).
- `tests/lil/run_loops.lil` runs loops whose loads must not run when the loop does not (with a
  null pointer), loops with several exits, values used after loops, invariant conditions read
  from memory, aliasing stores, and short-circuit flags, before and after optimization.
- `tests/lil/run_induction.lil` runs loops with induction variables: an `i8` counter that wraps,
  downward loops over memory, unrolled loops that also leave early, exit values, deleted
  loops, nested loops, loops long enough to be unrolled partially at `-O3`, and addresses that
  share a strength-reduced pointer. Its counts are arguments of `@main`, so that inlining
  cannot turn them into constants.
- `tests/lil/run_interprocedural.lil` runs a struct returned from two returns, constants
  across calls (including a call that never runs), loads from a read-only table at unaligned
  offsets, a write-only global, unused parameters and results, tail and non-tail recursion,
  mutual recursion, a function that calls itself through its own address, and a call
  followed by a return of something else.
- `tests/unit/opt_exhaustive_test.cpp` uses the interpreter as the reference:
  - `opt::fold` must agree with the interpreter for every integer binary operation and flag
    combination and every compare predicate, on every pair of `i4` inputs, poison included.
  - Thousands of small functions (`op x, c`, `op c, x`, `op x, x`, chains `(x op c1) op c2`,
    compares, cast pairs, selects) are optimized with `instcombine` and with `O1`, and the
    result must refine the original on every input: wherever the original returns a value that
    is not poison, the optimized function returns the same value. At `i4` every constant is
    covered; at `i8` every input is covered for the constants where rules change behavior
    (small values, powers of two and their neighbors, and the signed and unsigned extremes).

## Benchmarks

`bench/run.sh <alpine executable> [C compiler] [runs]` builds each benchmark in `bench/` with
Alpine at `-O0` to `-O3`, and its C version in `bench/c/` with the C compiler at `-O0`,
`-O1` and `-O2`, runs every build, and prints a Markdown table of the best run times. It fails
if any build prints a different result. The benchmarks are small programs, each stressing one
thing: recursive calls (`fib`), integer loops (`collatz`), byte arrays in memory (`sieve`),
floating point in nested loops (`matmul`), structs passed by value (`particles`) and
element-wise loops over integer arrays that the loop vectorizer handles (`arrays`).

CI runs it on every push in the `benchmarks` job, against GCC 14, and shows the table in the
job summary. Timings are informative only; the job fails only on a wrong result.
