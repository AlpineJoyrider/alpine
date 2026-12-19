// The C side of bitints.hil: calls its exported functions and implements its extern ones,
// with GCC's _BitInt(N).
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef _BitInt(200) i200;
typedef unsigned _BitInt(256) u256;
typedef unsigned _BitInt(129) u129;
typedef _BitInt(300) i300;
typedef _BitInt(256) i256;
typedef struct {
    i200 a;
    int64_t b;
} W;

i200 add200(i200 a, i200 b);
u256 mul256(u256 a, u256 b);
u256 div256(u256 a, u256 b);
i300 neg300(i300 x);
int64_t low129(u129 x);
u129 make129(uint64_t hi, uint64_t lo);
i200 many(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, int64_t g, int64_t h,
          i200 x, int64_t i);
bool less(i200 a, i200 b);
W twice(int32_t n, W w, int64_t m);
i256 get_constant(void);
int32_t call_c(void);

i200 c_mix(i200 a, int64_t n, u256 b) {
    return a * n - (i200)(b >> 60);
}
u129 c_square(u129 x) {
    return x * x;
}
W c_w(W w) {
    return (W){w.a - 1, w.b + 1};
}

static int failures = 0;
#define CHECK(n, condition)                                                                        \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            printf("check %d failed\n", n);                                                        \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

int main(void) {
    volatile int64_t seed = 0x123456789abcdefLL;
    i200 a = ((i200)seed << 130) - 987654321;
    i200 b = -((i200)seed << 70) + 5;
    CHECK(1, add200(a, b) == a + b);
    u256 x = ((u256)(uint64_t)seed << 190) + ((u256)(uint64_t)seed << 3) + 11;
    u256 y = ((u256)(uint64_t)seed << 64) + 99;
    CHECK(2, mul256(x, y) == x * y);
    CHECK(3, div256(x, y) == x / y);
    i300 z = ((i300)seed << 280) + ((i300)seed << 20);
    CHECK(4, neg300(z) == -z);
    u129 w = ((u129)1 << 128) + ((u129)(uint64_t)seed << 40) + 1;
    CHECK(5, low129(w) == (int64_t)(uint64_t)w);
    CHECK(6, make129(0xfedcba9876543210ULL, 77) == (((u129)0xfedcba9876543210ULL << 64) | 77));
    CHECK(7, many(1, 2, 3, 4, 5, 6, 7, 8, a, 9) == a + 45);
    CHECK(8, less(b, a) && !less(a, b));
    W t = twice(3, (W){a, 40}, 2);
    CHECK(10, t.a == a * 2 + 3 && t.b == 42);
    i256 k = ((i256)0x123456789abcdef0ULL << 192) | ((i256)0xfedcba9876543210ULL << 128) |
             ((i256)0x0112233445566778ULL << 64) | (i256)0x8899aabbccddeeffULL;
    CHECK(11, get_constant() == k);
    int32_t c = call_c();
    CHECK(9, c == 0);
    if (c != 0) {
        printf("call_c: %d\n", c);
    }
    if (failures == 0) {
        printf("ok\n");
    }
    return failures;
}
