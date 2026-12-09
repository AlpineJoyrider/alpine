// Uses libmylib.so, built by Alpine. GCC's code addresses shared_value directly, so the
// program gets a copy of it, and the library must use that copy too.
#include <stdio.h>

int bump(int);
int apply(int);
void greet(void);
extern int shared_value;

int main(void) {
    greet();
    int a = bump(5);
    int b = bump(1);
    shared_value = 1000;
    int c = apply(21);
    printf("%d %d %d\n", a, b, c);
    return a == 15 && b == 16 && c == 1042 ? 0 : 1;
}
