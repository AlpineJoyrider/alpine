#include "support.h"

#include <stdbool.h>
#include <stddef.h>

static bool composite[8000000];

static long count_primes(size_t limit) {
    long count = 0;
    for (size_t round = 0; round < 5; round += 1) {
        for (size_t i = 0; i < limit; i += 1) {
            composite[i] = false;
        }
        count = 0;
        for (size_t i = 2; i < limit; i += 1) {
            if (!composite[i]) {
                count += 1;
                for (size_t j = i * i; j < limit; j += i) {
                    composite[j] = true;
                }
            }
        }
    }
    return count;
}

int main(void) {
    print_i64(count_primes(8000000));
    return 0;
}
