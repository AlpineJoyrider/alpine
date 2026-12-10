#include "support.h"

#include <stddef.h>
#include <stdint.h>

static int32_t xs[4096];
static int32_t ys[4096];

int main(void) {
    size_t n = 4096;
    for (size_t i = 0; i < n; i += 1) {
        xs[i] = (int32_t)((i * 7 + 3) % 1000);
        ys[i] = (int32_t)((i * 13 + 5) % 777);
    }
    long checksum = 0;
    for (size_t round = 0; round < 40000; round += 1) {
        int32_t k = (int32_t)(round % 7) - 3;
        for (size_t i = 0; i < n; i += 1) {
            ys[i] = (int32_t)((uint32_t)ys[i] + (uint32_t)xs[i] * (uint32_t)k);
        }
        uint32_t sum = 0;
        for (size_t i = 0; i < n; i += 1) {
            sum += (uint32_t)(ys[i] ^ xs[i]);
        }
        checksum += (int32_t)sum;
    }
    print_i64(checksum);
    return 0;
}
