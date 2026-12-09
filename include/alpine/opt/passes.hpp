#pragma once

#include "alpine/lil/dominators.hpp"
#include "alpine/opt/pass.hpp"

namespace alpine::opt {

// Analyses.

/// The dominator tree of a function.
struct dominators {
    using result = lil::dominator_tree;
    static constexpr bool cfg_only = true;
    static result run(lil::function& f, analysis_manager&) { return lil::dominator_tree(f); }
};

// Transformations. Each is also registered under its name for textual pipelines.

/// "cse": reuses the result of an identical pure instruction that dominates.
[[nodiscard]] std::unique_ptr<function_pass> create_cse();
/// "dce": deletes instructions whose results are unused and that have no other effect, and
/// block parameters whose values are never used.
[[nodiscard]] std::unique_ptr<function_pass> create_dce();
/// "mem2reg": promotes entry-block allocas that are only loaded and stored to SSA values.
[[nodiscard]] std::unique_ptr<function_pass> create_mem2reg();

/// Instruction counts up to which a callee is inlined: at O1 to O3, and at Os and Oz.
inline constexpr usize inline_threshold = 30;
inline constexpr usize inline_threshold_small = 10;

/// "inline": replaces calls to small function definitions (at most `threshold` instructions)
/// with a copy of the body, callees first, and deletes internal functions left unused.
[[nodiscard]] std::unique_ptr<module_pass> create_inliner(usize threshold = inline_threshold);

/// "instcombine": folds constants, applies algebraic identities, and canonicalizes
/// instructions (constants on the right, sub of a constant as add, powers of two as shifts).
[[nodiscard]] std::unique_ptr<function_pass> create_instcombine();
/// "sccp": sparse conditional constant propagation.
[[nodiscard]] std::unique_ptr<function_pass> create_sccp();

/// "simplify-cfg": folds branches on constants, deletes unreachable blocks, merges a block
/// into its only predecessor, and bypasses blocks that only jump elsewhere.
[[nodiscard]] std::unique_ptr<function_pass> create_simplify_cfg();

// Helpers shared by passes.

/// Whether deleting i, when nothing uses its result, could change what the program does:
/// stores, calls, volatile loads, terminators, and divisions that may trap.
[[nodiscard]] bool has_side_effects(const lil::instruction& i);

} // namespace alpine::opt
