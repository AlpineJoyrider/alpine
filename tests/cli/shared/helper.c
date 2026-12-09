// Linked into an Alpine program: stdout by direct reference (a copy relocation), libc calling
// back into the program (qsort), and constructors and a destructor.
#include <stdio.h>
#include <stdlib.h>

int get_ready(void);

static int compare(const void* a, const void* b) {
    return *(const int*)a - *(const int*)b;
}

int c_helper(int x) {
    fputs("helper ", stdout);
    int v[4] = {x, 3, 9, 1};
    qsort(v, 4, sizeof(int), compare);
    return v[0] * 100 + v[3] * 10 + get_ready() % 10; /* 1 * 100 + 9 * 10 + 3 */
}
