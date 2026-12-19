#pragma once

#include "alpine/lil/dominators.hpp"
#include "alpine/opt/alias.hpp"
#include "alpine/opt/loops.hpp"
#include "alpine/opt/memory_ssa.hpp"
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

/// Memory SSA, built over the cached dominator tree.
struct memory_ssa_analysis {
    using result = memory_ssa;
    static constexpr bool cfg_only = false;
    static result run(lil::function& f, analysis_manager& am) {
        return memory_ssa(f, am.get<dominators>(f));
    }
};

// Transformations. Each is also registered under its name for textual pipelines.

/// "cse": reuses the result of an identical pure instruction that dominates.
[[nodiscard]] std::unique_ptr<function_pass> create_cse();
/// "dse": on memory SSA, deletes stores whose bytes are overwritten (or die, for allocas) on
/// every path before anything may read them, and stores of a value just loaded from the same
/// address.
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
/// to the loop's preheader (creating preheaders where needed), and keeps addresses only the
/// loop accesses in registers through the loop (scalar promotion).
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
/// "loop-distribute": splits a loop into loops over the same range, separating stores that
/// depend on earlier trips from those that do not, so the loop vectorizer can take the latter.
[[nodiscard]] std::unique_ptr<function_pass> create_loop_distribute();
/// "loop-fusion": merges two loops over the same range that run one after the other into one,
/// when the order of their memory accesses allows it.
[[nodiscard]] std::unique_ptr<function_pass> create_loop_fusion();
/// "loop-vectorize": runs single-block innermost loops with a step-by-one induction variable
/// VF trips at a time in 128-bit vectors (256-bit with AVX2, from the module's CPU), with
/// reductions, behind run-time checks of the trip count and of overlapping memory; the
/// original loop finishes the remaining trips.
[[nodiscard]] std::unique_ptr<function_pass> create_loop_vectorize();
/// "slp-vectorize": turns runs of stores to consecutive addresses in one block, and the
/// isomorphic computations of their values, into vector instructions when that costs less.
[[nodiscard]] std::unique_ptr<function_pass> create_slp_vectorize();
/// "mem2reg": promotes entry-block allocas that are only loaded and stored to SSA values.
[[nodiscard]] std::unique_ptr<function_pass> create_mem2reg();

/// How the inliner decides.
struct inline_params {
    /// Cost up to which a call is inlined (without the cost model: the callee's instruction
    /// count).
    usize threshold = 30;
    /// Cost up to which a call to an internal function with no other use is inlined.
    usize single_call_threshold = 30;
    /// Callers are not grown past this many instructions.
    usize max_caller_size = 4000;
    /// Weigh what inlining saves at each call (constant arguments, the call itself), and inline
    /// callees that return aggregates.
    bool cost_model = false;
};

/// The inliner's parameters at O1 (and for "inline"), at O2 (and for "inline-cost"), at O3,
/// and at Os and Oz.
inline constexpr inline_params inline_o1{};
inline constexpr inline_params inline_o2{
    .threshold = 60, .single_call_threshold = 600, .cost_model = true};
inline constexpr inline_params inline_o3{
    .threshold = 120, .single_call_threshold = 1000, .cost_model = true};
inline constexpr inline_params inline_small{
    .threshold = 10, .single_call_threshold = 600, .cost_model = true};

/// "inline", "inline-cost": replaces calls with a copy of the callee's body when it is cheap
/// enough, callees first, and deletes internal functions left unused.
[[nodiscard]] std::unique_ptr<module_pass> create_inliner(inline_params params = inline_o1);

/// "ipsccp": interprocedural sparse conditional constant propagation. Also propagates
/// constants into the parameters and out of the results of functions whose calls are all
/// visible.
[[nodiscard]] std::unique_ptr<module_pass> create_ipsccp();
/// "function-specialize": copies internal functions for the constants some of their calls pass
/// to parameters that decide branches, compares, shifts, divisions or callees, up to three
/// copies of functions of at most 300 instructions.
[[nodiscard]] std::unique_ptr<module_pass> create_function_specialization();
/// "partial-inline": for functions too big to inline (or recursive) that start with a test
/// returning early on one side, keeps the test and the early return and turns the rest into a
/// call to a copy of the function, so the inliner can take the test into the callers.
[[nodiscard]] std::unique_ptr<module_pass> create_partial_inliner(inline_params params = inline_o3);

/// "globalopt": for internal globals whose address does not escape, makes those never stored
/// to constant and folds their loads, deletes the stores to those never loaded, and deletes
/// unused ones. Also folds loads from any `const` global.
[[nodiscard]] std::unique_ptr<module_pass> create_globalopt();

/// "deadargelim": removes the unused parameters, and the result no call uses, of functions
/// whose calls are all visible.
[[nodiscard]] std::unique_ptr<module_pass> create_deadargelim();

/// "tailcallelim": turns a function's calls to itself that are followed by a return of their
/// result into jumps back to its start.
[[nodiscard]] std::unique_ptr<function_pass> create_tailcallelim();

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
