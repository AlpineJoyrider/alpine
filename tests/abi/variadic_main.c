// The C side of variadic.hil: implements its variadic extern functions and checks its calls.
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

long long c_sum(int count, ...) {
    va_list ap;
    va_start(ap, count);
    long long total = 0;
    for (int i = 0; i < count; ++i) {
        total += va_arg(ap, long long);
    }
    va_end(ap);
    return total;
}

double c_mixed(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    double total = 0;
    for (const char *f = format; *f != '\0'; ++f) {
        switch (*f) {
        case 'i':
            total += va_arg(ap, int);
            break;
        case 'u':
            total += va_arg(ap, unsigned);
            break;
        case 'l':
            total += (double)va_arg(ap, long long);
            break;
        case 'd':
            total += va_arg(ap, double);
            break;
        case 'p':
            total += *va_arg(ap, int *);
            break;
        case 'b':
            total += va_arg(ap, int) == 1 ? 1 : 1000000;
            break;
        }
    }
    va_end(ap);
    return total;
}

int check_variadic(void);
const char *formatted(void);
double hil_sum(int count, ...);
int hil_format(char *buffer, size_t size, const char *format, ...);

int main(void) {
    int failed = check_variadic();
    if (failed != 0) {
        printf("check %d failed\n", failed);
        return 1;
    }
    if (strcmp(formatted(), "-7 ab 1.25 x 4000000000") != 0) {
        printf("snprintf wrote '%s'\n", formatted());
        return 1;
    }
    double sum = hil_sum(12, 1, 0.5, 2, 0.25, 3, 0.125, 4, 1.0, 5, 2.0, 6, 4.0);
    if (sum != 28.875) {
        printf("hil_sum returned %f\n", sum);
        return 1;
    }
    char buffer[64];
    int n = hil_format(buffer, sizeof buffer, "%s=%d %.1f %llx", "x", -3, 2.5, 0xabcdefULL);
    if (n != 15 || strcmp(buffer, "x=-3 2.5 abcdef") != 0) {
        printf("hil_format wrote %d '%s'\n", n, buffer);
        return 1;
    }
    printf("ok\n");
    return 0;
}
