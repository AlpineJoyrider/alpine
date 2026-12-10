// The C side of structs.hil: calls its exported functions and implements its extern ones.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { int32_t a, b; } I2;
typedef struct { double x, y; } D2;
typedef struct { int64_t n; double d; } Mixed;
typedef struct { float a, b, c; } F3;
typedef struct { float f; int32_t i; } FI;
typedef struct { uint8_t a, b, c; } B3;
typedef struct { int64_t a, b, c; } Big;
typedef struct { double d; int32_t i; float f; } DIF;
typedef struct { int16_t v[3]; } Arr;
typedef struct { __int128 v; } Wide;
typedef struct { bool on; int32_t n; } Flag;
typedef union { float a; double b; } UF;
typedef union { double d; int64_t n; } UI;
typedef union { float v[3]; int64_t n; } U3;
typedef struct { int32_t tag; UF u; } SU;
typedef union { int32_t v[5]; int64_t n; } UBig;
typedef uint8_t Mode;
typedef uint16_t PK;
typedef struct { const int64_t* ptr; size_t len; } Slice;

I2 swap_i2(I2 s);
D2 scale_d2(D2 s, double k);
Mixed mixed(int32_t pad, Mixed m);
F3 rotate(F3 s);
FI bump(FI s);
B3 reverse(B3 s);
Big add_big(Big s, int64_t k);
DIF dif(DIF s);
Arr shift(Arr s);
Wide negate(Wide s);
Flag toggle(Flag s);
UF uf(UF u);
UI ui(UI u);
U3 rev_u3(U3 u);
SU su(SU s);
UBig ubig(UBig u);
Mode flip(Mode m);
PK pk(PK p, int32_t k);
int64_t slice_sum(Slice s);
Slice tail(Slice s);
int64_t many(I2 a, I2 b, I2 c, I2 d, I2 e, I2 f, I2 g, Mixed h);
double many_d(D2 a, D2 b, D2 c, D2 d, D2 e, double x);
int32_t call_c(void);

I2 c_swap_i2(I2 s) { return (I2){s.b, s.a}; }
D2 c_scale_d2(D2 s, double k) { return (D2){s.x * k, s.y * k}; }
Mixed c_mixed(I2 a, I2 b, I2 c, I2 d, I2 e, Mixed m) {
    return (Mixed){m.n + a.a + b.a + c.a + d.a + e.a, m.d * 2};
}
F3 c_rotate(F3 s) { return (F3){s.c, s.a, s.b}; }
Big c_add_big(Big s, int64_t k) { return (Big){s.a + k, s.b + k, s.c + k}; }
DIF c_dif(DIF s) { return (DIF){s.d + 0.5, s.i * 2, s.f * 2}; }
Wide c_negate(Wide s) { return (Wide){-s.v}; }
U3 c_u3(U3 u) { return (U3){.v = {u.v[2], u.v[1], u.v[0]}}; }
UI c_ui(UI u) { return (UI){.n = u.n + 1}; }
int64_t c_many(I2 a, I2 b, I2 c, I2 d, I2 e, I2 f, I2 g, Mixed h) {
    return (int64_t)(a.a + b.a + c.a + d.a + e.a + f.a + g.a) * 1000 + h.n + (int64_t)h.d;
}

static int failures = 0;
#define CHECK(n, condition)                                                                       \
    do {                                                                                          \
        if (!(condition)) {                                                                       \
            printf("check %d failed\n", n);                                                       \
            ++failures;                                                                           \
        }                                                                                         \
    } while (0)

int main(void) {
    I2 i = swap_i2((I2){1, 2});
    CHECK(1, i.a == 2 && i.b == 1);
    D2 d = scale_d2((D2){1.5, -2}, 2);
    CHECK(2, d.x == 3 && d.y == -4);
    Mixed m = mixed(5, (Mixed){40, 1.25});
    CHECK(3, m.n == 45 && m.d == 2.5);
    F3 f = rotate((F3){1, 2, 3});
    CHECK(4, f.a == 3 && f.b == 1 && f.c == 2);
    FI fi = bump((FI){1.5f, 41});
    CHECK(5, fi.f == 2.5f && fi.i == 42);
    B3 b3 = reverse((B3){1, 2, 3});
    CHECK(6, b3.a == 3 && b3.b == 2 && b3.c == 1);
    Big big = add_big((Big){1, 2, 3}, 100);
    CHECK(7, big.a == 101 && big.b == 102 && big.c == 103);
    DIF x = dif((DIF){1, 7, 0.25f});
    CHECK(8, x.d == 1.5 && x.i == 14 && x.f == 0.5f);
    Arr arr = shift((Arr){{1, 2, 3}});
    CHECK(9, arr.v[0] == 2 && arr.v[1] == 3 && arr.v[2] == 1);
    Wide w = negate((Wide){((__int128)1 << 100) + 7});
    CHECK(10, w.v == -(((__int128)1 << 100) + 7));
    Flag t = toggle((Flag){true, 9});
    CHECK(11, !t.on && t.n == 9);
    UF uf_r = uf((UF){.b = 1.25});
    CHECK(15, uf_r.b == 2.5);
    UI ui_r = ui((UI){.n = 41});
    CHECK(16, ui_r.n == 42);
    U3 u3_r = rev_u3((U3){.v = {1, 2, 3}});
    CHECK(17, u3_r.v[0] == 3 && u3_r.v[1] == 2 && u3_r.v[2] == 1);
    SU su_r = su((SU){4, {.a = 0.5f}});
    CHECK(18, su_r.tag == 5 && su_r.u.a == 1.5f);
    UBig ub = ubig((UBig){.v = {1, 2, 3, 4, 5}});
    CHECK(19, ub.v[0] == 5 && ub.v[2] == 3 && ub.v[4] == 1);
    CHECK(20, flip(7) == 0 && flip(0) == 7);
    int64_t values[] = {1, 2, 3, 40};
    CHECK(22, slice_sum((Slice){values, 4}) == 46);
    Slice t2 = tail((Slice){values, 4});
    CHECK(23, t2.ptr == values + 1 && t2.len == 3);
    CHECK(21, pk(0x1232, 5) == 0x1283);
    I2 z = {0, 0};
    CHECK(12, many(z, z, z, z, z, z, (I2){3, 0}, (Mixed){100, 2.5}) == 3102);
    D2 one = {1, 0};
    CHECK(13, many_d(one, one, one, one, (D2){10, 20}, 100) == 134);
    int32_t r = call_c();
    CHECK(14, r == 0);
    if (r != 0) {
        printf("call_c failed check %d\n", r);
    }
    if (failures == 0) {
        printf("ok\n");
    }
    return failures;
}
