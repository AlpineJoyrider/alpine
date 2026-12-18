// The C side of halves.hil: calls its exported functions and implements its extern ones.
#include <stdint.h>
#include <stdio.h>

typedef struct { _Float16 a, b; } H2;
typedef struct { _Float16 h; float s; } Mix;

_Float16 fma16(_Float16 a, _Float16 b, _Float16 c);
__bf16 avg_bf16(__bf16 a, __bf16 b);
H2 swap_h2(H2 s);
Mix mix(Mix m);
double widen(_Float16 h, __bf16 b);
_Float16 many(_Float16 a, _Float16 b, _Float16 c, _Float16 d, _Float16 e, _Float16 f,
              _Float16 g, _Float16 h, _Float16 i, _Float16 j);
int32_t call_c(void);

_Float16 c_half(_Float16 x, _Float16 y) { return x + y; }
__bf16 c_brain(__bf16 x, int32_t n, __bf16 y) { return (__bf16)((float)x * (float)n + (float)y); }

static int failures = 0;
#define CHECK(n, condition)                                                                    \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            printf("check %d failed\n", n);                                                    \
            ++failures;                                                                        \
        }                                                                                      \
    } while (0)

int main(void) {
    CHECK(1, fma16(1.5f16, 2.0f16, 0.25f16) == 3.25f16);
    CHECK(2, (float)avg_bf16((__bf16)1.0f, (__bf16)2.0f) == 1.5f);
    H2 h = swap_h2((H2){1.0f16, -2.0f16});
    CHECK(3, h.a == -2.0f16 && h.b == 1.0f16);
    Mix m = mix((Mix){1.5f16, 2.5f});
    CHECK(5, m.h == 3.0f16 && m.s == 3.5f);
    CHECK(6, widen(0.5f16, (__bf16)0.25f) == 0.75);
    CHECK(7, many(1, 2, 3, 4, 5, 6, 7, 8, 9, 10) == 55.0f16);
    int32_t r = call_c();
    CHECK(8, r == 0);
    if (failures == 0) {
        printf("ok\n");
    }
    return failures;
}
