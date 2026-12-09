#include "support.h"

#include <stddef.h>

static double a[40000];
static double b[40000];
static double c[40000];

int main(void) {
    size_t n = 200;
    for (size_t i = 0; i < n; i += 1) {
        for (size_t j = 0; j < n; j += 1) {
            a[i * n + j] = (double)((i * 7 + j * 3) % 17) * 0.25;
            b[i * n + j] = (double)((i * 5 + j * 11) % 13) * 0.5;
        }
    }
    double checksum = 0.0;
    for (size_t round = 0; round < 40; round += 1) {
        for (size_t i = 0; i < n; i += 1) {
            for (size_t j = 0; j < n; j += 1) {
                double sum = 0.0;
                for (size_t k = 0; k < n; k += 1) {
                    sum += a[i * n + k] * b[k * n + j];
                }
                c[i * n + j] = sum;
            }
        }
        checksum += c[(round * 37) % 40000];
    }
    print_i64((long)(checksum * 1000.0));
    return 0;
}
