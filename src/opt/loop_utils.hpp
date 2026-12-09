#pragma once

// Helpers for loop passes. Private to src/opt.

#include "alpine/lil/dominators.hpp"
#include "alpine/opt/loops.hpp"

#include <unordered_map>
#include <vector>

namespace alpine::opt::detail {

using predecessor_map = std::unordered_map<const lil::basic_block*, std::vector<lil::basic_block*>>;

/// Makes every edge from a block in from to old_target go to new_target instead, with the
/// same arguments.
void redirect_edges(lil::basic_block* from, lil::basic_block* old_target,
                    lil::basic_block* new_target);

/// Creates a block in front of target, with the same parameters, that only jumps to target
/// passing them on, and redirects the edges from the given predecessors to it. Places it
/// just before target. Returns it.
lil::basic_block* split_in_front(lil::basic_block* target,
                                 const std::vector<lil::basic_block*>& preds,
                                 std::string_view name);

/// Gives one loop a preheader, or makes one of its exit blocks dedicated (entered only from
/// inside the loop), for the first loop that needs it. Returns whether it changed the
/// function; the loop nest and dominator tree must then be computed again, and it called
/// again until it returns false.
bool simplify_loops(lil::function& f, const loop_info& loops);

/// Calls simplify_loops until every loop has a preheader and dedicated exits. Returns
/// whether it changed the function.
bool canonicalize_loops(lil::function& f);

/// Routes every value defined in the loop and used outside it through a parameter of the
/// exit block that dominates the use (loop-closed SSA form). Needs dedicated exits. Returns
/// false, changing nothing, when some use is not dominated by an exit block.
bool form_lcssa(const loop& l, const lil::dominator_tree& dom);

/// A copy of a loop's blocks, made by clone_loop.
struct loop_copy {
    std::unordered_map<const lil::basic_block*, lil::basic_block*> blocks;
    std::unordered_map<const lil::value*, lil::value*> values;
};

/// Copies every block of the loop, with its parameters and instructions, at the end of the
/// function. Operands and branch targets inside the loop refer to the copies; values and
/// blocks outside it are kept. The copies' names get suffix.
loop_copy clone_loop(const loop& l, std::string_view suffix);

/// Deletes a block that nothing branches to any more, with its instructions. Values it
/// defines must have no uses outside it.
void delete_block(lil::basic_block* b);

/// Whether v is defined inside the loop: an instruction or a block parameter of one of its
/// blocks.
bool defined_in(const lil::value* v, const loop& l);

} // namespace alpine::opt::detail
