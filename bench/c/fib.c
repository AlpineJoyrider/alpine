#include "support.h"

static long fib(long n) {
    if (n < 2) {
        return n;
    }
    return fib(n - 1) + fib(n - 2);
}

int main(void) {
    print_i64(fib(40));
    return 0;
}
