// The C side of quads.hil: calls its exported functions and implements its extern ones. f128
// is __float128 on x86-64 and long double (binary128) on AArch64 Linux.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#if defined(__x86_64__)
typedef __float128 quad;
#else
typedef long double quad;
#endif

typedef struct { quad v; } Q1;
typedef struct { quad a, b; } Q2;
typedef struct { quad q; int64_t n; } Mix;

quad fma_q(quad a, quad b, quad c);
Q2 swap_q2(Q2 s);
Q1 half_q1(int32_t n, Q1 s, double d);
Mix mix(Mix m);
double narrow(quad q);
quad widen(double d, float s);
int64_t to_int(quad q);
quad many(quad a, quad b, quad c, quad d, quad e, quad f, quad g, quad h, quad i, quad j);
bool less(quad a, quad b);
int32_t call_c(void);

quad c_quad(quad x, int32_t n, quad y) { return x * n + y; }
Q1 c_q1(Q1 s) { return (Q1){s.v + 1}; }

static int failures = 0;
#define CHECK(n, condition)                                                                    \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            printf("check %d failed\n", n);                                                    \
            ++failures;                                                                        \
        }                                                                                      \
    } while (0)

int main(void) {
    volatile quad one = (quad)1.0, three = (quad)3.0;
    quad third = one / three;
    quad p = third * third;
    CHECK(1, fma_q(third, third, (quad)0.25) == p + (quad)0.25);
    Q2 q = swap_q2((Q2){third, (quad)-2.0});
    CHECK(2, q.a == (quad)-2.0 && q.b == third);
    Q1 h = half_q1(3, (Q1){third}, 0.5);
    CHECK(10, h.v == third / 2 + 3 + (quad)0.5);
    Mix m = mix((Mix){third, 41});
    CHECK(3, m.q == third / 4 && m.n == 42);
    CHECK(4, narrow(third) == (double)third);
    CHECK(5, widen(0.1, 0.1f) == (quad)0.1 + (quad)0.1f);
    CHECK(6, to_int((quad)-123456789012.75) == -123456789012);
    CHECK(7, many(1, 2, 3, 4, 5, 6, 7, 8, 9, third) == 45 - third);
    CHECK(8, less(third, (quad)0.5) && !less((quad)0.5, third));
    int32_t r = call_c();
    CHECK(9, r == 0);
    if (failures == 0) {
        printf("ok\n");
    }
    return failures;
}
