#include "alpine/support/float_format.hpp"

#include <bit>
#include <cmath>

namespace alpine {

namespace {

u64 shift_right_rounded(u64 value, u32 shift) {
    if (shift == 0) {
        return value;
    }
    if (shift > 64) {
        return 0;
    }
    u64 quotient = shift == 64 ? 0 : value >> shift;
    u64 remainder = shift == 64 ? value : value & ((u64{1} << shift) - 1);
    u64 half = u64{1} << (shift - 1);
    if (remainder > half || (remainder == half && (quotient & 1) != 0)) {
        ++quotient;
    }
    return quotient;
}

} // namespace

float_format_info info(float_format format) {
    switch (format) {
    case float_format::f16:
        return {5, 10};
    case float_format::bf16:
        return {8, 7};
    case float_format::f32:
        return {8, 23};
    case float_format::f64:
        return {11, 52};
    case float_format::f128:
        return {15, 112};
    }
    ALPINE_UNREACHABLE("bad float format");
}

u32 bit_width(float_format format) {
    float_format_info i = info(format);
    return 1 + i.exponent_bits + i.mantissa_bits;
}

apint encode_float(float_format format, double value) {
    if (format == float_format::f64) {
        return {64, std::bit_cast<u64>(value)};
    }
    if (format == float_format::f32) {
        return {32, std::bit_cast<u32>(static_cast<float>(value))};
    }

    float_format_info fi = info(format);
    u32 width = bit_width(format);
    i64 max_exponent = (i64{1} << fi.exponent_bits) - 1;
    i64 bias = (i64{1} << (fi.exponent_bits - 1)) - 1;
    apint sign_bit = apint(width, std::signbit(value) ? 1 : 0).shl(width - 1);
    apint exponent_all_ones = apint(width, static_cast<u64>(max_exponent)).shl(fi.mantissa_bits);

    if (std::isnan(value)) {
        apint quiet = apint(width, 1).shl(fi.mantissa_bits - 1);
        return sign_bit.bit_or(exponent_all_ones).bit_or(quiet);
    }
    if (std::isinf(value)) {
        return sign_bit.bit_or(exponent_all_ones);
    }
    if (value == 0.0) {
        return sign_bit;
    }

    // Normalize to significand * 2^(exponent - 52) with bit 52 of the significand set.
    u64 raw = std::bit_cast<u64>(value);
    i64 exponent = static_cast<i64>((raw >> 52) & 0x7ff);
    u64 significand = raw & ((u64{1} << 52) - 1);
    if (exponent == 0) {
        exponent = 1;
        while ((significand & (u64{1} << 52)) == 0) {
            significand <<= 1;
            --exponent;
        }
    } else {
        significand |= u64{1} << 52;
    }
    exponent -= 1023;
    i64 target_exponent = exponent + bias;

    if (fi.mantissa_bits >= 52) {
        // Widening: every double is a normal number in the target format.
        apint fraction =
            apint(width, significand & ((u64{1} << 52) - 1)).shl(fi.mantissa_bits - 52);
        apint biased = apint(width, static_cast<u64>(target_exponent)).shl(fi.mantissa_bits);
        return sign_bit.bit_or(biased).bit_or(fraction);
    }

    u32 shift = 52 - fi.mantissa_bits;
    if (target_exponent >= 1) {
        u64 mantissa = shift_right_rounded(significand, shift);
        if (mantissa >> (fi.mantissa_bits + 1) != 0) {
            mantissa >>= 1;
            ++target_exponent;
        }
        if (target_exponent >= max_exponent) {
            return sign_bit.bit_or(exponent_all_ones);
        }
        u64 fraction = mantissa & ((u64{1} << fi.mantissa_bits) - 1);
        u64 bits = (static_cast<u64>(target_exponent) << fi.mantissa_bits) | fraction;
        return sign_bit.bit_or(apint(width, bits));
    }
    // Subnormal result. Rounding may carry into the smallest normal, which encodes correctly.
    i64 total_shift = static_cast<i64>(shift) + (1 - target_exponent);
    u64 mantissa =
        total_shift > 64 ? 0 : shift_right_rounded(significand, static_cast<u32>(total_shift));
    return sign_bit.bit_or(apint(width, mantissa));
}

double decode_float(float_format format, const apint& bits) {
    if (format == float_format::f64) {
        return std::bit_cast<double>(bits.low_u64());
    }
    if (format == float_format::f32) {
        return std::bit_cast<float>(static_cast<u32>(bits.low_u64()));
    }

    float_format_info fi = info(format);
    u32 width = bit_width(format);
    bool negative = bits.bit(width - 1);
    i64 bias = (i64{1} << (fi.exponent_bits - 1)) - 1;
    i64 max_exponent = (i64{1} << fi.exponent_bits) - 1;
    i64 exponent =
        static_cast<i64>(bits.lshr(fi.mantissa_bits).low_u64() & static_cast<u64>(max_exponent));
    apint fraction = bits.trunc(fi.mantissa_bits);

    double result = 0.0;
    if (exponent == max_exponent) {
        result = fraction.is_zero() ? INFINITY : NAN;
    } else {
        // Take the top 64 bits of the fraction; for f128 this rounds once more, which is accepted.
        u32 drop = fi.mantissa_bits > 64 ? fi.mantissa_bits - 64 : 0;
        double mantissa = static_cast<double>(fraction.lshr(drop).low_u64());
        int scale = static_cast<int>(drop) - static_cast<int>(fi.mantissa_bits);
        if (exponent == 0) {
            result = std::ldexp(mantissa, scale + static_cast<int>(1 - bias));
        } else {
            double one =
                std::ldexp(1.0, static_cast<int>(fi.mantissa_bits) - static_cast<int>(drop));
            result = std::ldexp(one + mantissa, scale + static_cast<int>(exponent - bias));
        }
    }
    return negative ? -result : result;
}

} // namespace alpine
