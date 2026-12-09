#pragma once

#include "alpine/opt/loops.hpp"
#include "alpine/support/apint.hpp"

#include <optional>
#include <unordered_map>
#include <vector>

namespace alpine::opt {

/// An induction variable: an integer parameter of a loop's header that starts at init and
/// grows by a constant step on every trip around the loop (wrapping at its width).
struct induction {
    lil::block_param* param = nullptr;
    lil::value* init = nullptr; ///< The preheader's argument.
    apint step;
};

/// An affine function of one induction variable: scale * iv + constant + sum of
/// coefficient * value over loop-invariant values. Arithmetic wraps at the variable's width.
struct affine {
    apint scale;
    apint constant;
    std::vector<std::pair<lil::value*, apint>> terms;

    /// Whether the constants and the invariant terms are the same.
    [[nodiscard]] bool same_offset(const affine& other) const;
    /// Whether the invariant terms are the same (the constants may differ).
    [[nodiscard]] bool same_terms(const affine& other) const;
};

/// Scalar evolution of a loop in canonical form (a preheader and a single latch): which
/// header parameters are induction variables, how values of the loop depend on them, and how
/// many times the loop runs when that is a constant.
class scalar_evolution {
public:
    explicit scalar_evolution(const loop& l);

    [[nodiscard]] const loop& the_loop() const { return loop_; }
    /// False when the loop has no preheader or more than one latch; nothing else is then
    /// available.
    [[nodiscard]] bool canonical() const { return canonical_; }
    [[nodiscard]] lil::basic_block* latch() const { return latch_; }
    [[nodiscard]] const std::vector<induction>& inductions() const { return inductions_; }
    [[nodiscard]] const induction* induction_of(const lil::value* v) const;

    /// v as an affine function of iv, if it is one: built from iv, constants and invariant
    /// values with add, sub, mul and shl by constants (other induction variables are not
    /// invariant).
    [[nodiscard]] std::optional<affine> evaluate(lil::value* v, const induction& iv) const;

    /// How many times the loop body runs, when the latch is the only block that leaves the
    /// loop and its exit test depends only on induction variables with constant starts:
    /// found by stepping the variables, up to limit trips.
    [[nodiscard]] std::optional<u64> trip_count(u64 limit) const;
    /// The block the latch leaves the loop to, if it leaves it.
    [[nodiscard]] lil::basic_block* exit() const { return exit_; }

private:
    const loop& loop_;
    bool canonical_ = false;
    lil::basic_block* latch_ = nullptr;
    lil::basic_block* exit_ = nullptr;
    std::vector<induction> inductions_;
};

} // namespace alpine::opt
