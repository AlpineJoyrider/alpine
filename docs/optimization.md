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
| `O1` | `simplify-cfg`, `mem2reg`, `dce`, `simplify-cfg` |
| `O2`, `O3`, `Os`, `Oz` | the O1 pipeline, until their own passes land |

The O1 pipeline grows over milestone 5: SCCP, light instcombine, local CSE and a small inliner
come next.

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

Removes instructions whose results are unused and that have no side effects, then follows their
operands, so whole dead chains go in one pass. These always stay: stores, calls, volatile loads,
terminators, and divisions or remainders that might trap (a divisor that is not a nonzero
constant, or a signed division by -1, which can overflow). `opt::has_side_effects` is the
shared definition.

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
  optimizer may assume undefined behavior does not happen.
- Unit tests in `tests/unit/opt_test.cpp` cover pipeline parsing, analysis caching and
  invalidation, and verify-each.
