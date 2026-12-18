// The C side of wide_vectors.hil: calls its exported functions and implements its extern ones.
#include <stdint.h>
#include <stdio.h>

typedef int32_t v8si __attribute__((vector_size(32)));
typedef int32_t v16si __attribute__((vector_size(64)));
typedef int32_t v2si __attribute__((vector_size(8)));
typedef float v2sf __attribute__((vector_size(8)));
typedef int16_t v4hi __attribute__((vector_size(8)));
typedef _Float16 v8hf __attribute__((vector_size(16)));

v8si add8(v8si a, v8si b);
v16si twice16(int64_t n, v16si a);
v2sf swap2(v2sf v);
v4hi neg4(v4hi v);
v8hf halve8(v8hf v);
v8si many8(v8si a, v8si b, v8si c, v8si d, v8si e, v8si f, v8si g, v8si h, int32_t k, v8si i);
int32_t call_c(void);

v8si c_wide(v8si v, int32_t k) {
    return v * k;
}
v2si c_short(v2si a, v2si b) {
    return a + b;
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
    v8si a = {1, 2, 3, 4, 5, 6, 7, 8};
    v8si s = add8(a, a);
    CHECK(1, s[0] == 2 && s[7] == 16);
    v16si b = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    v16si t = twice16(100, b);
    CHECK(2, t[0] == 100 && t[15] == 130);
    v2sf w = swap2((v2sf){1.5f, -2.5f});
    CHECK(3, w[0] == -2.5f && w[1] == 1.5f);
    v4hi n = neg4((v4hi){1, -2, 3, -4});
    CHECK(4, n[0] == -1 && n[3] == 4);
    v8hf h = halve8((v8hf){1, 2, 3, 4, 5, 6, 7, 8});
    CHECK(5, h[0] == (_Float16)0.5 && h[7] == 4);
    v8si o = {1, 1, 1, 1, 1, 1, 1, 1};
    v8si m = many8(o, o, o, o, o, o, o, o, 3, (v8si){1, 2, 1, 1, 1, 1, 1, 0});
    CHECK(6, m[0] == 5 && m[1] == 2 && m[7] == 8);
    CHECK(7, call_c() == 0);
    if (failures == 0) {
        printf("ok\n");
    }
    return failures;
}
