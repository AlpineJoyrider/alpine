#pragma once

#include "alpine/support/common.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace alpine {

/// A fixed-width two's complement integer of 1 to 65535 bits.
///
/// Values are sign-less: operations that care about sign come in signed and unsigned
/// variants. Bits above the width are always kept zero.
class apint {
public:
    static constexpr u32 max_width = 65535;

    /// A one-bit zero.
    apint() : apint(1, 0) {}
    /// Creates a value of the given width from the low bits of value.
    apint(u32 width, u64 value);

    static apint zero(u32 width) { return {width, 0}; }
    static apint one(u32 width) { return {width, 1}; }
    static apint all_ones(u32 width);
    static apint signed_min(u32 width);
    static apint signed_max(u32 width);
    /// Creates a value from a signed 64-bit integer, sign-extending or truncating as needed.
    static apint from_i64(u32 width, i64 value);
    /// Creates a value from little-endian 64-bit words; extra bits are dropped.
    static apint from_words(u32 width, std::span<const u64> words);

    /// Parses digits in the given radix (2, 8, 10 or 16) with an optional leading '-'.
    /// Returns nothing if the text is malformed or the value does not fit in width bits
    /// as either a signed or an unsigned number.
    static std::optional<apint> parse(std::string_view text, u32 width, unsigned radix = 10);

    [[nodiscard]] u32 width() const { return width_; }
    [[nodiscard]] usize word_count() const { return words_for(width_); }
    [[nodiscard]] std::span<const u64> words() const { return {data(), word_count()}; }

    [[nodiscard]] bool bit(u32 index) const;
    void set_bit(u32 index, bool value);
    [[nodiscard]] bool is_zero() const;
    [[nodiscard]] bool is_one() const;
    [[nodiscard]] bool is_all_ones() const;
    [[nodiscard]] bool is_negative() const { return bit(width_ - 1); }
    [[nodiscard]] bool is_signed_min() const;
    [[nodiscard]] bool is_signed_max() const;
    [[nodiscard]] bool is_power_of_two() const;

    /// Number of bits needed to represent the value as an unsigned number.
    [[nodiscard]] u32 active_bits() const { return width_ - count_leading_zeros(); }
    [[nodiscard]] u32 count_leading_zeros() const;
    [[nodiscard]] u32 count_trailing_zeros() const;
    [[nodiscard]] u32 popcount() const;

    /// The low 64 bits, zero-extended.
    [[nodiscard]] u64 low_u64() const { return data()[0]; }
    /// The value sign-extended to 64 bits. Only exact when the value fits.
    [[nodiscard]] i64 low_i64() const;
    [[nodiscard]] bool fits_u64() const { return active_bits() <= 64; }
    [[nodiscard]] bool fits_i64() const;

    [[nodiscard]] apint add(const apint& rhs) const;
    [[nodiscard]] apint sub(const apint& rhs) const;
    [[nodiscard]] apint mul(const apint& rhs) const;
    /// Division and remainder; the divisor must not be zero.
    [[nodiscard]] apint udiv(const apint& rhs) const;
    [[nodiscard]] apint urem(const apint& rhs) const;
    [[nodiscard]] apint sdiv(const apint& rhs) const;
    [[nodiscard]] apint srem(const apint& rhs) const;
    [[nodiscard]] apint neg() const;
    [[nodiscard]] apint bit_not() const;
    [[nodiscard]] apint bit_and(const apint& rhs) const;
    [[nodiscard]] apint bit_or(const apint& rhs) const;
    [[nodiscard]] apint bit_xor(const apint& rhs) const;
    /// Shifts by amount bits; amounts at or above the width yield zero (or all sign bits).
    [[nodiscard]] apint shl(u32 amount) const;
    [[nodiscard]] apint lshr(u32 amount) const;
    [[nodiscard]] apint ashr(u32 amount) const;

    [[nodiscard]] bool add_overflows_unsigned(const apint& rhs) const;
    [[nodiscard]] bool add_overflows_signed(const apint& rhs) const;
    [[nodiscard]] bool sub_overflows_unsigned(const apint& rhs) const;
    [[nodiscard]] bool sub_overflows_signed(const apint& rhs) const;
    [[nodiscard]] bool mul_overflows_unsigned(const apint& rhs) const;
    [[nodiscard]] bool mul_overflows_signed(const apint& rhs) const;
    /// True when shifting left by amount loses set bits (unsigned) or changes the sign (signed).
    [[nodiscard]] bool shl_overflows_unsigned(u32 amount) const;
    [[nodiscard]] bool shl_overflows_signed(u32 amount) const;

    [[nodiscard]] apint trunc(u32 width) const;
    [[nodiscard]] apint zext(u32 width) const;
    [[nodiscard]] apint sext(u32 width) const;
    /// Truncates or zero-extends to width.
    [[nodiscard]] apint zext_or_trunc(u32 width) const;
    [[nodiscard]] apint sext_or_trunc(u32 width) const;

    [[nodiscard]] bool eq(const apint& rhs) const;
    [[nodiscard]] bool ult(const apint& rhs) const;
    [[nodiscard]] bool slt(const apint& rhs) const;
    [[nodiscard]] bool ule(const apint& rhs) const { return !rhs.ult(*this); }
    [[nodiscard]] bool sle(const apint& rhs) const { return !rhs.slt(*this); }
    [[nodiscard]] bool ugt(const apint& rhs) const { return rhs.ult(*this); }
    [[nodiscard]] bool sgt(const apint& rhs) const { return rhs.slt(*this); }
    [[nodiscard]] bool uge(const apint& rhs) const { return !ult(rhs); }
    [[nodiscard]] bool sge(const apint& rhs) const { return !slt(rhs); }

    bool operator==(const apint& rhs) const { return width_ == rhs.width_ && eq(rhs); }

    [[nodiscard]] std::string to_string(unsigned radix = 10, bool is_signed = false) const;
    [[nodiscard]] u64 hash() const;

private:
    static usize words_for(u32 width) { return (static_cast<usize>(width) + 63) / 64; }
    [[nodiscard]] bool is_inline() const { return width_ <= 64; }
    [[nodiscard]] const u64* data() const { return is_inline() ? &inline_ : heap_.data(); }
    u64* data() { return is_inline() ? &inline_ : heap_.data(); }
    void clear_unused_bits();
    /// Divides in place by a small divisor and returns the remainder.
    u32 divide_small(u32 divisor);
    void multiply_add_small(u32 factor, u32 addend);

    u32 width_ = 1;
    u64 inline_ = 0;
    std::vector<u64> heap_;
};

} // namespace alpine
