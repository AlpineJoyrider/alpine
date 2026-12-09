#include "../framework/test.hpp"

#include "alpine/support/apint.hpp"

using alpine::apint;
using alpine::i64;
using alpine::u32;
using alpine::u64;

namespace {

i64 sign_extend(u64 v, u32 width) {
    u64 sign = u64{1} << (width - 1);
    v &= (sign << 1) - 1;
    return static_cast<i64>((v ^ sign) - sign);
}

} // namespace

ALPINE_TEST(apint, construction_masks_high_bits) {
    CHECK_EQ(apint(4, 0xff).low_u64(), u64{0xf});
    CHECK_EQ(apint(1, 3).low_u64(), u64{1});
    CHECK(apint::all_ones(70).is_all_ones());
    CHECK_EQ(apint::all_ones(70).popcount(), u32{70});
    CHECK_EQ(apint::signed_min(8).low_u64(), u64{0x80});
    CHECK_EQ(apint::signed_max(8).low_u64(), u64{0x7f});
}

// Every 4-bit operation is checked against native arithmetic.
ALPINE_TEST(apint, exhaustive_i4) {
    constexpr u32 w = 4;
    for (u64 x = 0; x < 16; ++x) {
        for (u64 y = 0; y < 16; ++y) {
            apint a(w, x);
            apint b(w, y);
            i64 sx = sign_extend(x, w);
            i64 sy = sign_extend(y, w);
            CHECK_EQ(a.add(b).low_u64(), (x + y) & 15);
            CHECK_EQ(a.sub(b).low_u64(), (x - y) & 15);
            CHECK_EQ(a.mul(b).low_u64(), (x * y) & 15);
            CHECK_EQ(a.bit_and(b).low_u64(), x & y);
            CHECK_EQ(a.bit_xor(b).low_u64(), x ^ y);
            CHECK_EQ(a.ult(b), x < y);
            CHECK_EQ(a.slt(b), sx < sy);
            CHECK_EQ(a.add_overflows_unsigned(b), x + y > 15);
            CHECK_EQ(a.add_overflows_signed(b), sx + sy > 7 || sx + sy < -8);
            CHECK_EQ(a.sub_overflows_signed(b), sx - sy > 7 || sx - sy < -8);
            CHECK_EQ(a.mul_overflows_unsigned(b), x * y > 15);
            CHECK_EQ(a.mul_overflows_signed(b), sx * sy > 7 || sx * sy < -8);
            if (y != 0) {
                CHECK_EQ(a.udiv(b).low_u64(), x / y);
                CHECK_EQ(a.urem(b).low_u64(), x % y);
                if (!(sx == -8 && sy == -1)) {
                    CHECK_EQ(sign_extend(a.sdiv(b).low_u64(), w), sx / sy);
                    CHECK_EQ(sign_extend(a.srem(b).low_u64(), w), sx % sy);
                }
            }
            if (y < w) {
                auto amount = static_cast<u32>(y);
                CHECK_EQ(a.shl(amount).low_u64(), (x << y) & 15);
                CHECK_EQ(a.lshr(amount).low_u64(), x >> y);
                CHECK_EQ(sign_extend(a.ashr(amount).low_u64(), w), sx >> sy);
                CHECK_EQ(a.shl_overflows_unsigned(amount), (((x << y) & 15) >> y) != x);
            }
        }
    }
}

ALPINE_TEST(apint, wide_arithmetic) {
    // (2^64 + 5) * (2^64 + 7) = 2^128 + 12 * 2^64 + 35
    apint a = apint(192, 1).shl(64).add(apint(192, 5));
    apint b = apint(192, 1).shl(64).add(apint(192, 7));
    apint product = a.mul(b);
    CHECK_EQ(product.to_string(), std::string("340282366920938463684735536316282830883"));
    CHECK(product.udiv(a) == b);
    CHECK(product.urem(a).is_zero());
    CHECK_EQ(product.lshr(128).low_u64(), u64{1});
    CHECK_EQ(product.lshr(64).trunc(64).low_u64(), u64{12});
}

ALPINE_TEST(apint, signed_wide_division) {
    apint minus_seven = apint::from_i64(130, -7);
    apint two(130, 2);
    CHECK_EQ(minus_seven.sdiv(two).to_string(10, true), std::string("-3"));
    CHECK_EQ(minus_seven.srem(two).to_string(10, true), std::string("-1"));
    CHECK(minus_seven.ashr(1) == apint::from_i64(130, -4));
}

ALPINE_TEST(apint, extension_and_truncation) {
    apint v(8, 0xf0);
    CHECK_EQ(v.zext(100).to_string(16), std::string("f0"));
    CHECK_EQ(v.sext(100).to_string(10, true), std::string("-16"));
    CHECK_EQ(v.sext(100).trunc(8).low_u64(), u64{0xf0});
    CHECK_EQ(apint(80, 0).bit_not().count_leading_zeros(), u32{0});
    CHECK_EQ(apint(80, 1).count_leading_zeros(), u32{79});
    CHECK_EQ(apint(80, 0).count_trailing_zeros(), u32{80});
}

ALPINE_TEST(apint, parse_and_print) {
    auto big = apint::parse("123456789012345678901234567890", 128);
    REQUIRE(big.has_value());
    CHECK_EQ(big->to_string(), std::string("123456789012345678901234567890"));
    CHECK_EQ(apint::parse("ff", 8, 16)->low_u64(), u64{255});
    CHECK_EQ(apint::parse("-128", 8)->low_u64(), u64{0x80});
    CHECK(!apint::parse("-129", 8).has_value());
    CHECK(!apint::parse("256", 8).has_value());
    CHECK(apint::parse("255", 8).has_value());
    CHECK(!apint::parse("12a", 32).has_value());
    CHECK_EQ(apint::parse("1_000", 16)->low_u64(), u64{1000});
    CHECK_EQ(apint::all_ones(65).to_string(10, true), std::string("-1"));
    CHECK_EQ(apint(5, 21).to_string(2), std::string("10101"));
    CHECK_EQ(apint(12, 0).to_string(), std::string("0"));
}

ALPINE_TEST(apint, maximum_width) {
    apint big = apint::all_ones(apint::max_width);
    CHECK_EQ(big.popcount(), u32{65535});
    CHECK(big.add(apint::one(apint::max_width)).is_zero());
}
