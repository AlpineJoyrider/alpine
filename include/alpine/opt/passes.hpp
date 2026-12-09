#pragma once

#include "alpine/lil/dominators.hpp"
#include "alpine/opt/alias.hpp"
#include "alpine/opt/loops.hpp"
#include "alpine/opt/pass.hpp"

namespace alpine::opt {

// Analyses.

/// The dominator tree of a function.
struct dominators {
    using result = lil::dominator_tree;
    static constexpr bool cfg_only = true;
    static result run(lil::function& f, analysis_manager&) { return lil::dominator_tree(f); }
};

/// The loop nest of a function.
struct loops {
    using result = loop_info;
    static constexpr bool cfg_only = true;
    static result run(lil::function& f, analysis_manager& am) {
        return loop_info(f, am.get<dominators>(f));
    }
};

/// Basic alias analysis.
struct aliases {
    using result = alias_analysis;
    static constexpr bool cfg_only = false;
    static result run(lil::function& f, analysis_manager&) { return alias_analysis(f); }
};

// Transformations. Each is also registered under its name for textual pipelines.

/// "cse": reuses the result of an identical pure instruction that dominates.
[[nodiscard]] std::unique_ptr<function_pass> create_cse();
/// "dse": deletes stores that are overwritten before anything reads them, stores to allocas
/// that are never read again, and stores of a value just loaded from the same address.
[[nodiscard]] std::unique_ptr<function_pass> create_dse();
/// "gvn": global value numbering. Replaces pure instructions and loads whose value a
/// dominating instruction already computed, and values available in the predecessors of a
/// block (or in all but one, after copying the instruction there) with block parameters.
[[nodiscard]] std::unique_ptr<function_pass> create_gvn();
/// "dce": deletes instructions whose results are unused and that have no other effect, and
/// block parameters whose values are never used.
[[nodiscard]] std::unique_ptr<function_pass> create_dce();
/// "indvars": computes values a loop passes out from its induction variables directly after
/// the loop, when its trip count is constant, and deletes loops left with no effect.
[[nodiscard]] std::unique_ptr<function_pass> create_indvars();
/// "jump-threading": sends an edge whose arguments decide the branch at the end of a small
/// block to a copy of the block that jumps straight to the successor.
[[nodiscard]] std::unique_ptr<function_pass> create_jump_threading();
/// "licm": moves loop-invariant pure instructions, and loads nothing in the loop may change,
/// to the loop's preheader (creating preheaders where needed).
[[nodiscard]] std::unique_ptr<function_pass> create_licm();
/// "loop-rotate": turns loops that test at the top into loops that test at the bottom, behind
/// a copy of the test.
[[nodiscard]] std::unique_ptr<function_pass> create_loop_rotate();
/// "loop-simplify": gives every loop a preheader and exit blocks entered only from the loop.
[[nodiscard]] std::unique_ptr<function_pass> create_loop_simplify();
/// "loop-strength-reduce": turns addresses and multiplications that grow by a constant each
/// trip into induction variables of their own.
[[nodiscard]] std::unique_ptr<function_pass> create_lsr();
/// Instructions (trips times body size) up to which loops are unrolled: at O2, and at O3.
inline constexpr usize unroll_budget = 160;
inline constexpr usize unroll_budget_large = 400;
/// "loop-unroll": unrolls loops with a constant trip count fully when trips times size is at
/// most budget, and otherwise, if partial, by a factor of 8, 4 or 2 that divides the count.
[[nodiscard]] std::unique_ptr<function_pass> create_loop_unroll(usize budget = unroll_budget,
                                                                bool partial = false);
/// "loop-unswitch": copies small loops that branch on a loop-invariant condition, one copy for
/// each value of the condition.
[[nodiscard]] std::unique_ptr<function_pass> create_loop_unswitch();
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

/// "sroa": splits entry-block allocas that are only accessed at constant offsets into one
/// alloca per field, so that mem2reg can promote them.
[[nodiscard]] std::unique_ptr<function_pass> create_sroa();

/// "simplify-cfg": folds branches on constants, deletes unreachable blocks, merges a block
/// into its only predecessor, and bypasses blocks that only jump elsewhere.
[[nodiscard]] std::unique_ptr<function_pass> create_simplify_cfg();

// Helpers shared by passes.

/// Whether deleting i, when nothing uses its result, could change what the program does:
/// stores, calls, volatile loads, terminators, and divisions that may trap.
[[nodiscard]] bool has_side_effects(const lil::instruction& i);

} // namespace alpine::opt
