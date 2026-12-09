#include "support.h"

static unsigned long collatz_total(unsigned long limit) {
    unsigned long total = 0;
    for (unsigned long start = 1; start < limit; start += 1) {
        unsigned long n = start;
        while (n != 1) {
            if (n % 2 == 0) {
                n /= 2;
            } else {
                n = 3 * n + 1;
            }
            total += 1;
        }
    }
    return total;
}

int main(void) {
    print_i64((long)collatz_total(3000000));
    return 0;
}
