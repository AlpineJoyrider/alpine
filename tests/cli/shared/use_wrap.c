// Loads libwrap.so, built by Alpine from wrap.hil and ctor.o: the dynamic linker must run the
// constructors in priority order, and the destructor at exit.
int lib_ready(void);

int main(void) {
    return lib_ready() == 123 ? 0 : 1;
}
