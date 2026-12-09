// Output for the C versions of the benchmarks, in the same format as bench/support.hil.
#pragma once

#include <stdio.h>

static inline void print_i64(long v) {
    printf("print: %ld\n", v);
}
