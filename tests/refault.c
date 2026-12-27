// Deterministic checks for the per-mm hints. Build on the host with a C11 compiler.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

typedef uint64_t vaddr_t;
#define PAGE_SIZE 4096UL
#include "../kernel/mm/refault.h"

int main(void)
{
    struct refault_cache c = {0};
    const vaddr_t last = 63 * PAGE_SIZE;
    const vaddr_t other = REFAULT_BUCKETS * REFAULT_SPAN;
    assert(!refault_recent(&c, 0, 0));
    refault_record(&c, 0, 1);
    assert(!refault_recent(&c, last, 1));
    refault_record(&c, last, REFAULT_WINDOW_NS);
    assert(refault_recent(&c, 0, REFAULT_WINDOW_NS));
    assert(refault_recent(&c, last, REFAULT_WINDOW_NS));
    // A late neighbour cannot extend the protection window.
    assert(!refault_recent(&c, 0, REFAULT_WINDOW_NS + 1));
    uint64_t now = REFAULT_WINDOW_NS + 2;
    refault_record(&c, last, now);
    assert(!refault_recent(&c, 0, now));
    refault_record(&c, other, now);
    assert(!refault_recent(&c, last, now));
    assert(!refault_recent(&c, 0, now));
    assert(refault_recent(&c, other, now));
    refault_forget(&c, 0, other);
    assert(refault_recent(&c, other, now));
    refault_forget(&c, other, other + PAGE_SIZE);
    assert(!refault_recent(&c, other, now));
    return 0;
}
