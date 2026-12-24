// FILE: user/apps/dyn_lib.c
// A small shared library for dyn_test: libdyntest.so.

static int counter = 40;

int dyn_add(int a, int b)
{
    return a + b;
}

// State in a writable segment of the library, so copy-on-write of file pages is exercised.
int dyn_next(void)
{
    return ++counter;
}
