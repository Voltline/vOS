// FILE: user/apps/dyn_test.c
// Checks dynamic linking: a position-independent executable that links libdyntest.so, loads it
// again with dlopen, and reports where its parts went so the caller can check ASLR.

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

int dyn_add(int a, int b);
int dyn_next(void);

static int fails;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("dyn_test: FAIL %s\n", what);
        fails++;
    }
}

int main(int argc, char **argv)
{
    int local = 0;
    void *heap = malloc(16);
    void *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (argc > 1 && strcmp(argv[1], "layout") == 0) {
        // One line that differs between runs exactly when the layout is randomized
        printf("%lx %lx %lx %lx %lx\n", (unsigned long)(uintptr_t)&main, (unsigned long)(uintptr_t)&local,
               (unsigned long)(uintptr_t)heap, (unsigned long)(uintptr_t)map, getauxval(AT_BASE));
        return 0;
    }

    check(getauxval(AT_BASE) != 0, "AT_BASE");
    check(getauxval(AT_ENTRY) != 0 && getauxval(AT_ENTRY) != getauxval(AT_BASE), "AT_ENTRY");
    check(getauxval(AT_PHDR) != 0, "AT_PHDR");
    check(dyn_add(2, 3) == 5, "call into the shared library");
    check(dyn_next() == 41 && dyn_next() == 42, "writable data of the library");

    void *h = dlopen("libdyntest.so", RTLD_NOW);
    check(h != NULL, "dlopen");
    if (h) {
        int (*add)(int, int) = (int (*)(int, int))dlsym(h, "dyn_add");
        check(add == dyn_add, "dlsym finds the loaded library");
        check(add && add(20, 22) == 42, "call through dlsym");
        check(dlsym(h, "no_such_symbol") == NULL && dlerror() != NULL, "dlerror");
        dlclose(h);
    }
    check(dlopen("libnothere.so", RTLD_NOW) == NULL, "dlopen of a missing library");

    // The library's code is mapped from the file, shared and read-only
    FILE *maps = fopen("/proc/self/maps", "r");
    char line[256];
    int lib_lines = 0;
    int ld_lines = 0;
    while (maps && fgets(line, sizeof(line), maps)) {
        lib_lines += strstr(line, "libdyntest.so") != NULL;
        ld_lines += strstr(line, "ld-musl-riscv64.so.1") != NULL;
    }
    if (maps) {
        fclose(maps);
    }
    check(lib_lines >= 1, "library in /proc/self/maps");
    check(ld_lines >= 1, "dynamic linker in /proc/self/maps");

    printf(fails ? "dyn_test: FAILED\n" : "dyn_test: PASS\n");
    return fails ? 1 : 0;
}
