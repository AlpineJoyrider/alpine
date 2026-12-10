// The C side of cpu_has.hil: the features gcc and clang report, in the same bit order.
#include <stdint.h>
#include <stdio.h>

uint64_t features(void);

int main(void) {
    __builtin_cpu_init();
    uint64_t expected = 0;
    expected |= (uint64_t)(__builtin_cpu_supports("sse2") != 0) << 0;
    expected |= (uint64_t)(__builtin_cpu_supports("sse3") != 0) << 1;
    expected |= (uint64_t)(__builtin_cpu_supports("ssse3") != 0) << 2;
    expected |= (uint64_t)(__builtin_cpu_supports("sse4.1") != 0) << 3;
    expected |= (uint64_t)(__builtin_cpu_supports("sse4.2") != 0) << 4;
    expected |= (uint64_t)(__builtin_cpu_supports("popcnt") != 0) << 5;
    expected |= (uint64_t)(__builtin_cpu_supports("avx") != 0) << 6;
    expected |= (uint64_t)(__builtin_cpu_supports("avx2") != 0) << 7;
    expected |= (uint64_t)(__builtin_cpu_supports("fma") != 0) << 8;
    expected |= (uint64_t)(__builtin_cpu_supports("bmi") != 0) << 9;
    expected |= (uint64_t)(__builtin_cpu_supports("bmi2") != 0) << 10;
    expected |= (uint64_t)(__builtin_cpu_supports("avx512f") != 0) << 11;
    expected |= (uint64_t)(__builtin_cpu_supports("avx512bw") != 0) << 12;
    expected |= (uint64_t)(__builtin_cpu_supports("avx512vl") != 0) << 13;
    expected |= (uint64_t)(__builtin_cpu_supports("aes") != 0) << 14;
    expected |= (uint64_t)(__builtin_cpu_supports("pclmul") != 0) << 15;
    uint64_t got = features();
    if (got != expected) {
        printf("@cpu_has gave %#llx, the C library %#llx\n", (unsigned long long)got,
               (unsigned long long)expected);
        return 1;
    }
    printf("ok\n");
    return 0;
}
