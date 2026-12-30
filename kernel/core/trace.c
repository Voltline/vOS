// FILE: kernel/core/trace.c
// Kernel tracepoints (Phase 24, step 2): a ring of records per hart, filled by TRACE() and
// read through /dev/trace.
//
// A hart only writes its own ring, so writers never contend: a record claims its slot with an
// atomic increment (an interrupt on the same hart may claim the next one in between), clears
// the slot's event, fills it, and publishes the event with a release store. A reader skips slots
// whose event is 0. Rings keep the newest TRACE_RING records; `head` counts every record ever
// claimed, so head - TRACE_RING older ones were overwritten.

#include "trace.h"
#include "kernel.h"
#include "mm.h"
#include "proc_internal.h"
#include "smp.h"
#include "syscall.h"
#include "trap.h"
#include "vfs.h"

// Shared ioctl ABI (mirrors user/include/vos_trace.h)
#define VOSTRACE_START 0x5480UL
#define VOSTRACE_STOP  0x5481UL
#define VOSTRACE_INFO  0x5482UL
#define VOSTRACE_READ  0x5483UL
#define VOSTRACE_LOCKS 0x5484UL

#define LOCK_STATS 256
struct lock_stat {
    const char *name; // Set once, by the first contended acquisition of a lock of this name
    const void *holder; // ... that the holder had taken here
    uint64_t count, ticks, max;
};
static struct lock_stat lock_stats[LOCK_STATS];

void lock_contended(const char *name, uint64_t ticks, const void *holder)
{
    static const char unnamed[] = "?";
    name = name ? name : unnamed;
    // A lock taken for the first time has no holder yet when another hart finds it held. A slot
    // whose holder is NULL would look half-claimed for ever, and the loop below would spin on it
    // with interrupts off, so an unknown holder is recorded as `unnamed`.
    holder = holder ? holder : unnamed;
    // Entries are (name, holder) pairs: which code held the lock is what to fix. A slot is
    // claimed by its name; its holder is written right after, so a reader may briefly see none.
    uint32_t start = (uint32_t)((((uintptr_t)name ^ (uintptr_t)holder) * 2654435761UL) >> 24) & (LOCK_STATS - 1);
    for (int i = 0; i < LOCK_STATS; i++) {
        struct lock_stat *st = &lock_stats[(start + (uint32_t)i) & (LOCK_STATS - 1)];
        const char *have = __atomic_load_n(&st->name, __ATOMIC_ACQUIRE);
        if (!have) {
            const char *none = NULL;
            if (__atomic_compare_exchange_n(&st->name, &none, name, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&st->holder, holder, __ATOMIC_RELEASE);
                have = name;
            } else {
                have = none;
            }
        } else if (have == name) {
            const void *h = __atomic_load_n(&st->holder, __ATOMIC_ACQUIRE);
            while (!h) { // Claimed a moment ago: wait for its holder
                h = __atomic_load_n(&st->holder, __ATOMIC_ACQUIRE);
            }
            if (h != holder) {
                continue;
            }
        }
        if (have != name || __atomic_load_n(&st->holder, __ATOMIC_ACQUIRE) != holder) {
            continue;
        }
        __atomic_fetch_add(&st->count, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&st->ticks, ticks, __ATOMIC_RELAXED);
        uint64_t max = __atomic_load_n(&st->max, __ATOMIC_RELAXED);
        while (ticks > max) {
            if (__atomic_compare_exchange_n(&st->max, &max, ticks, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                break;
            }
        }
        return;
    }
}

// Copy the statistics out as struct vos_trace_lock entries; returns how many
static long lock_stats_out(vaddr_t buf, uint64_t max)
{
    struct {
        char name[24];
        uint64_t count, wait_ns, max_ns, max_holder;
    } out;
    long n = 0;
    for (int i = 0; i < LOCK_STATS && (uint64_t)n < max; i++) {
        const char *name = __atomic_load_n(&lock_stats[i].name, __ATOMIC_ACQUIRE);
        if (!name) {
            continue;
        }
        memset(&out, 0, sizeof(out));
        for (int k = 0; k < 23 && name[k]; k++) {
            out.name[k] = name[k];
        }
        out.count = __atomic_load_n(&lock_stats[i].count, __ATOMIC_RELAXED);
        out.wait_ns = arch_ticks_to_ns(__atomic_load_n(&lock_stats[i].ticks, __ATOMIC_RELAXED));
        out.max_ns = arch_ticks_to_ns(__atomic_load_n(&lock_stats[i].max, __ATOMIC_RELAXED));
        out.max_holder = (uint64_t)(uintptr_t)__atomic_load_n(&lock_stats[i].holder, __ATOMIC_ACQUIRE);
        if (!copy_to_user(proc_current()->root_pt, buf + (uint64_t)n * sizeof(out), &out, sizeof(out))) {
            return -EFAULT;
        }
        n++;
    }
    return n;
}

struct trace_info {
    uint32_t version, harts, ring, on;
    uint64_t now;
    uint64_t records[SMP_MAX_HARTS];
    uint64_t lost[SMP_MAX_HARTS];
};

struct trace_read {
    uint64_t buf, max;
};

_Static_assert(sizeof(struct trace_record) == 40, "trace_record is part of the ABI");
_Static_assert((TRACE_RING & (TRACE_RING - 1)) == 0, "TRACE_RING must be a power of two");

#define RING_PAGES ((TRACE_RING * sizeof(struct trace_record) + PAGE_SIZE - 1) / PAGE_SIZE)

struct ring {
    struct trace_record *rec; // allocated at the first start, never freed
    uint64_t head;
};

uint32_t trace_mask;
static struct ring rings[SMP_MAX_HARTS];
static struct spinlock trace_ctl = SPINLOCK_INIT("trace"); // start, stop, and read

// Writes one record into this hart's ring. `tid` < 0 means the running thread.
static void emit(int event, int64_t tid, uint64_t a, uint64_t b, uint64_t c)
{
    uint64_t hart = smp_hartid();
    struct ring *r = &rings[hart];
    struct trace_record *base = __atomic_load_n(&r->rec, __ATOMIC_ACQUIRE);
    if (!base) {
        return;
    }
    if (tid < 0) {
        struct cpu *cpu = smp_cpu();
        struct process *cur = cpu->current;
        tid = cur && cur != cpu->idle ? cur->pid : 0;
    }
    uint64_t index = __atomic_fetch_add(&r->head, 1, __ATOMIC_RELAXED);
    struct trace_record *slot = &base[index & (TRACE_RING - 1)];
    __atomic_store_n(&slot->event, 0, __ATOMIC_RELAXED);
    slot->ts = monotonic_ns();
    slot->hart = (uint16_t)hart;
    slot->tid = (uint32_t)tid;
    slot->a = a;
    slot->b = b;
    slot->c = c;
    __atomic_store_n(&slot->event, (uint16_t)event, __ATOMIC_RELEASE);
}

void trace_emit(int event, uint64_t a, uint64_t b, uint64_t c)
{
    emit(event, -1, a, b, c);
}

void trace_name(const struct process *p)
{
    if (!(__atomic_load_n(&trace_mask, __ATOMIC_RELAXED) & (1U << TRACE_NAME)) || !p->group) {
        return;
    }
    // The record is about p, which need not be the running thread
    uint64_t name[2] = {0, 0};
    memcpy(name, p->group->comm, sizeof(name));
    emit(TRACE_NAME, p->pid, (uint64_t)p->tgid, name[0], name[1]);
}

// A NAME record for every live thread
static void name_all(void)
{
    spin_lock(&proc_lock);
    for_each_proc(p) {
        if (p->state != PROC_UNUSED && p->state != PROC_EXITED && p->state != PROC_ZOMBIE_THREAD) {
            trace_name(p);
        }
    }
    spin_unlock(&proc_lock);
}

static int trace_start(uint32_t mask)
{
    if (mask == 0) {
        mask = ((1U << TRACE_EVENTS) - 1) & ~1U;
    }
    mask &= ((1U << TRACE_EVENTS) - 1) & ~1U;
    spin_lock(&trace_ctl);
    for (int h = 0; h < SMP_MAX_HARTS; h++) {
        if (!rings[h].rec && smp_cpu_by_id((uint64_t)h)->online) {
            paddr_t mem = alloc_pages_try(RING_PAGES);
            if (!mem) {
                spin_unlock(&trace_ctl);
                return -ENOMEM;
            }
            __atomic_store_n(&rings[h].rec, (struct trace_record *)(uintptr_t)mem, __ATOMIC_RELEASE);
        }
    }
    __atomic_store_n(&trace_mask, 0, __ATOMIC_RELAXED);
    for (int h = 0; h < SMP_MAX_HARTS; h++) {
        if (rings[h].rec) {
            memset(rings[h].rec, 0, RING_PAGES * PAGE_SIZE);
            __atomic_store_n(&rings[h].head, 0, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&trace_mask, mask | (1U << TRACE_NAME), __ATOMIC_RELEASE);
    spin_unlock(&trace_ctl);
    name_all();
    if (!(mask & (1U << TRACE_NAME))) {
        __atomic_store_n(&trace_mask, mask, __ATOMIC_RELEASE);
    }
    return 0;
}

// Ends recording. Every live thread is named once more first: when the rings wrap, the names
// written at the start are the first records to go, and the newest records survive.
static void trace_stop(void)
{
    uint32_t mask = __atomic_load_n(&trace_mask, __ATOMIC_RELAXED);
    if (mask == 0) {
        return;
    }
    __atomic_store_n(&trace_mask, mask | (1U << TRACE_NAME), __ATOMIC_RELEASE);
    name_all();
    __atomic_store_n(&trace_mask, 0, __ATOMIC_RELEASE);
}

static uint64_t ring_count(const struct ring *r)
{
    uint64_t head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
    return head < TRACE_RING ? head : TRACE_RING;
}

static long trace_copy_out(vaddr_t dst, uint64_t max)
{
    struct process *p = proc_current();
    struct trace_record chunk[32];
    uint64_t copied = 0;
    spin_lock(&trace_ctl);
    for (int h = 0; h < SMP_MAX_HARTS && copied < max; h++) {
        struct ring *r = &rings[h];
        if (!r->rec) {
            continue;
        }
        uint64_t head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
        uint64_t first = head > TRACE_RING ? head - TRACE_RING : 0;
        int n = 0;
        for (uint64_t i = first; i < head && copied + (uint64_t)n < max; i++) {
            struct trace_record *slot = &r->rec[i & (TRACE_RING - 1)];
            uint16_t ev = __atomic_load_n(&slot->event, __ATOMIC_ACQUIRE);
            if (ev == 0) {
                continue;
            }
            chunk[n] = *slot;
            chunk[n].event = ev;
            if (++n == (int)(sizeof(chunk) / sizeof(chunk[0]))) {
                // copy_to_user may fault pages in, which must not happen under a spinlock
                spin_unlock(&trace_ctl);
                bool ok = copy_to_user(p->root_pt, dst + copied * sizeof(chunk[0]), chunk, (size_t)n * sizeof(chunk[0]));
                if (!ok) {
                    return -EFAULT;
                }
                copied += (uint64_t)n;
                n = 0;
                spin_lock(&trace_ctl);
            }
        }
        if (n > 0) {
            spin_unlock(&trace_ctl);
            bool ok = copy_to_user(p->root_pt, dst + copied * sizeof(chunk[0]), chunk, (size_t)n * sizeof(chunk[0]));
            if (!ok) {
                return -EFAULT;
            }
            copied += (uint64_t)n;
            spin_lock(&trace_ctl);
        }
    }
    spin_unlock(&trace_ctl);
    return (long)copied;
}

static int trace_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg)
{
    (void)vn;
    struct process *p = proc_current();
    switch (req) {
    case VOSTRACE_START:
        return trace_start((uint32_t)arg);
    case VOSTRACE_STOP:
        trace_stop();
        return 0;
    case VOSTRACE_INFO: {
        struct trace_info info;
        memset(&info, 0, sizeof(info));
        info.version = 1;
        info.harts = (uint32_t)smp_online_count();
        info.ring = TRACE_RING;
        info.on = __atomic_load_n(&trace_mask, __ATOMIC_RELAXED) != 0;
        info.now = monotonic_ns();
        for (int h = 0; h < SMP_MAX_HARTS; h++) {
            if (rings[h].rec) {
                uint64_t head = __atomic_load_n(&rings[h].head, __ATOMIC_ACQUIRE);
                info.records[h] = ring_count(&rings[h]);
                info.lost[h] = head > TRACE_RING ? head - TRACE_RING : 0;
            }
        }
        return copy_to_user(p->root_pt, arg, &info, sizeof(info)) ? 0 : -EFAULT;
    }
    case VOSTRACE_READ: {
        struct trace_read rd;
        if (!copy_from_user(p->root_pt, &rd, arg, sizeof(rd))) {
            return -EFAULT;
        }
        return (int)trace_copy_out((vaddr_t)rd.buf, rd.max);
    }
    case VOSTRACE_LOCKS: {
        struct trace_read rd;
        if (!copy_from_user(p->root_pt, &rd, arg, sizeof(rd))) {
            return -EFAULT;
        }
        return (int)lock_stats_out((vaddr_t)rd.buf, rd.max);
    }
    default:
        return -ENOTTY;
    }
}

static const struct vnode_ops trace_ops = {.ioctl = trace_ioctl};

const struct vnode_ops *trace_dev_ops(void)
{
    return &trace_ops;
}
