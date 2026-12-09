#include <stdio.h>
int ready = 0;
__attribute__((constructor(200))) static void second(void) { ready = ready * 10 + 2; }
__attribute__((constructor(101))) static void first(void) { ready = ready * 10 + 1; }
__attribute__((constructor)) static void last(void) { ready = ready * 10 + 3; }
__attribute__((destructor)) static void bye(void) { puts("destructor ran"); }
int get_ready(void) { return ready; }
