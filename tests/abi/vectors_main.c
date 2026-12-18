// The C side of vectors.hil: calls its exported functions and implements its extern ones.
#include <stdint.h>
#include <stdio.h>

typedef int32_t v4i32 __attribute__((vector_size(16)));
typedef float v4f32 __attribute__((vector_size(16)));
typedef uint8_t v16u8 __attribute__((vector_size(16)));
typedef int64_t v2i64 __attribute__((vector_size(16)));
typedef double v2f64 __attribute__((vector_size(16)));

v4i32 add4(v4i32 a, v4i32 b);
v4f32 mix(float s, v4f32 v, double d);
v16u8 bytes(v16u8 a, int32_t n);
v2i64 ten(v2i64 a, v2i64 b, v2i64 c, v2i64 d, v2i64 e, v2i64 f, v2i64 g, v2i64 h, v2i64 i,
          int32_t k, v2i64 j);
int32_t call_c(void);

v4i32 c_scale(v4i32 v, int32_t k) { return v * k; }
v2f64 c_last(v4i32 a, v4i32 b, v4i32 c, v4i32 d, v4i32 e, v4i32 f, v4i32 g, v4i32 h, int64_t n,
             v2f64 x, v2f64 y) {
    v4i32 s = a + b + c + d + e + f + g + h; // every lane 8
    return x + y + (double)(s[0] - 8 + n) - 5.0 + (v2f64){0.0, 0.0};
}

static int failures = 0;
#define CHECK(n, condition)                                                                    \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            printf("check %d failed\n", n);                                                    \
            ++failures;                                                                        \
        }                                                                                      \
    } while (0)

int main(void) {
    v4i32 a = add4((v4i32){1, 2, 3, 4}, (v4i32){10, 20, 30, -40});
    CHECK(1, a[0] == 11 && a[1] == 22 && a[2] == 33 && a[3] == -36);
    v4f32 m = mix(2.0f, (v4f32){1.0f, 2.0f, -3.0f, 0.5f}, 0.25);
    CHECK(2, m[0] == 2.25f && m[1] == 4.25f && m[2] == -5.75f && m[3] == 1.25f);
    v16u8 b = bytes((v16u8){0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 255}, 2);
    CHECK(3, b[0] == 2 && b[7] == 9 && b[15] == 1);
    v2i64 one = {1, -1};
    v2i64 t = ten(one, one, one, one, one, one, one, one, (v2i64){5, 6}, 3, (v2i64){100, 200});
    CHECK(4, t[0] == 8 + 15 - 100 && t[1] == -8 + 18 - 200);
    int32_t r = call_c();
    CHECK(5, r == 0);
    if (failures == 0) {
        printf("ok\n");
    }
    return failures;
}
