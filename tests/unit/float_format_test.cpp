#include "../framework/test.hpp"

#include "alpine/support/float_format.hpp"

#include <cmath>

using namespace alpine;

ALPINE_TEST(float_format, half_precision) {
    CHECK_EQ(encode_float(float_format::f16, 1.0).low_u64(), u64{0x3c00});
    CHECK_EQ(encode_float(float_format::f16, -2.0).low_u64(), u64{0xc000});
    CHECK_EQ(encode_float(float_format::f16, 65504.0).low_u64(), u64{0x7bff});
    CHECK_EQ(encode_float(float_format::f16, 65520.0).low_u64(), u64{0x7c00}); // rounds to infinity
    CHECK_EQ(encode_float(float_format::f16, std::ldexp(1.0, -24)).low_u64(), u64{0x0001});
    CHECK_EQ(encode_float(float_format::f16, std::ldexp(1.0, -26)).low_u64(), u64{0x0000});
    CHECK_EQ(encode_float(float_format::f16, 0.1).low_u64(), u64{0x2e66});
    CHECK_EQ(decode_float(float_format::f16, apint(16, 0x3555)), 0.333251953125);
    CHECK(std::isnan(decode_float(float_format::f16, encode_float(float_format::f16, NAN))));
}

ALPINE_TEST(float_format, bfloat16) {
    CHECK_EQ(encode_float(float_format::bf16, 1.0).low_u64(), u64{0x3f80});
    CHECK_EQ(encode_float(float_format::bf16, 3.140625).low_u64(), u64{0x4049});
    CHECK_EQ(decode_float(float_format::bf16, apint(16, 0xc0a0)), -5.0);
}

ALPINE_TEST(float_format, quad_precision) {
    apint one = encode_float(float_format::f128, 1.0);
    CHECK(one == apint(128, 0x3fff).shl(112));
    CHECK_EQ(decode_float(float_format::f128, one), 1.0);
    CHECK_EQ(decode_float(float_format::f128, encode_float(float_format::f128, 0.1)), 0.1);
    CHECK_EQ(decode_float(float_format::f128, encode_float(float_format::f128, -1e300)), -1e300);
    double tiny = std::ldexp(1.0, -1070); // a double subnormal is a normal f128
    CHECK_EQ(decode_float(float_format::f128, encode_float(float_format::f128, tiny)), tiny);
}

ALPINE_TEST(float_format, single_and_double) {
    CHECK_EQ(encode_float(float_format::f32, 1.5).low_u64(), u64{0x3fc00000});
    CHECK_EQ(encode_float(float_format::f64, 1.5).low_u64(), u64{0x3ff8000000000000});
    CHECK_EQ(bit_width(float_format::bf16), u32{16});
    CHECK_EQ(bit_width(float_format::f128), u32{128});
}
