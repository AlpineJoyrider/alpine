// Defines square and quad; quad needs helper_twice from twice.c.
int helper_twice(int x);
int square(int x) { return x * x; }
int quad(int x) { return helper_twice(helper_twice(x)); }
