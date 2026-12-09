#pragma once

#include "alpine/support/apint.hpp"
#include "alpine/support/common.hpp"

namespace alpine {

/// The IEEE 754 binary interchange formats Alpine supports, plus bfloat16.
enum class float_format : u8 { f16, bf16, f32, f64, f128 };

struct float_format_info {
    u32 exponent_bits;
    u32 mantissa_bits; ///< Stored fraction bits, without the implicit leading one.
};

[[nodiscard]] float_format_info info(float_format format);
[[nodiscard]] u32 bit_width(float_format format);

/// Encodes a double in the given format, rounding to nearest, ties to even.
/// Conversions to wider formats are exact.
[[nodiscard]] apint encode_float(float_format format, double value);

/// Decodes the bits of a float to the nearest double.
[[nodiscard]] double decode_float(float_format format, const apint& bits);

} // namespace alpine
