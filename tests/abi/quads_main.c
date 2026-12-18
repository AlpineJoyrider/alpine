// The C side of quads.hil: calls its exported functions and implements its extern ones.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { long double a, b; } Q2;
typedef struct { long double q; int64_t n; } Mix;

long double fma_q(long double a, long double b, long double c);
Q2 swap_q2(Q2 s);
Mix mix(Mix m);
double narrow(long double q);
long double widen(double d, float s);
int64_t to_int(long double q);
long double many(long double a, long double b, long double c, long double d, long double e,
                 long double f, long double g, long double h, long double i, long double j);
bool less(long double a, long double b);
int32_t call_c(void);

long double c_quad(long double x, int32_t n, long double y) { return x * n + y; }

static int failures = 0;
#define CHECK(n, condition)                                                                    \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            printf("check %d failed\n", n);                                                    \
            ++failures;                                                                        \
        }                                                                                      \
    } while (0)

int main(void) {
    volatile long double one = 1.0L, three = 3.0L;
    long double third = one / three;
    long double p = third * third;
    CHECK(1, fma_q(third, third, 0.25L) == p + 0.25L);
    Q2 q = swap_q2((Q2){third, -2.0L});
    CHECK(2, q.a == -2.0L && q.b == third);
    Mix m = mix((Mix){third, 41});
    CHECK(3, m.q == third / 4 && m.n == 42);
    CHECK(4, narrow(third) == (double)third);
    CHECK(5, widen(0.1, 0.1f) == (long double)0.1 + (long double)0.1f);
    CHECK(6, to_int(-123456789012.75L) == -123456789012);
    CHECK(7, many(1, 2, 3, 4, 5, 6, 7, 8, 9, third) == 45 - third);
    CHECK(8, less(third, 0.5L) && !less(0.5L, third));
    int32_t r = call_c();
    CHECK(9, r == 0);
    if (failures == 0) {
        printf("ok\n");
    }
    return failures;
}
