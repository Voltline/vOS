// FILE: kernel/mm/asid.c
// Generation-based hardware ASID allocator for RISC-V satp and AArch64 TTBR0_EL1.
// ASID 0 is reserved for kernel_root_pt. User address spaces receive ASIDs 1..asid_count-1.

#include "kernel.h"
#include "mm.h"
#include "smp.h"
#include "syscall.h"

#define ASID_MAX_CAP  1024UL
#define ASID_MAP_SIZE 4096UL
#define ASID_MAP_MASK (ASID_MAP_SIZE - 1UL)

#define MAP_EMPTY     0
#define MAP_USED      1
#define MAP_TOMBSTONE 2

struct asid_entry {
    paddr_t root_pt;
    uint64_t gen;
    uint32_t switch_seq;
    uint16_t asid;
    uint8_t ran_mask;
    uint8_t state;
};

static struct spinlock asid_lock = SPINLOCK_INIT("asid");
static bool asid_enabled = false;
static unsigned asid_bits = 0;
static uint16_t asid_count = 1; // Total ASIDs including reserved ASID 0

static uint64_t cur_gen = 1;
static uint16_t next_asid = 1;

static struct asid_entry asid_map[ASID_MAP_SIZE];
static struct asid_entry asid_map_tmp[ASID_MAP_SIZE]; // Protected by asid_lock (too large for kstack)
static size_t map_tombstones = 0;

static uint64_t reserved_bm[ASID_MAX_CAP / 64UL];

static paddr_t active_pt[SMP_MAX_HARTS];
static uint16_t active_asid[SMP_MAX_HARTS];
static bool cpu_flush_pending[SMP_MAX_HARTS];

static uint64_t stat_switches = 0;
static uint64_t stat_flushes_avoided = 0;
static uint64_t stat_rollovers = 0;
static uint64_t stat_asid_flushes = 0;
static uint64_t stat_shootdowns_sent = 0;
static uint64_t stat_shootdowns_avoided = 0;

static inline size_t pt_hash(paddr_t root_pt)
{
    uint64_t x = root_pt >> PAGE_SHIFT;
    x ^= x >> 17;
    x *= 0xbf58476d1ce4e5b9UL;
    x ^= x >> 31;
    return (size_t)x & ASID_MAP_MASK;
}

static inline bool is_reserved(uint16_t asid)
{
    return (reserved_bm[asid >> 6] & (1UL << (asid & 63U))) != 0;
}

static inline void set_reserved(uint16_t asid)
{
    reserved_bm[asid >> 6] |= (1UL << (asid & 63U));
}

static struct asid_entry *map_find_locked(paddr_t root_pt)
{
    size_t idx = pt_hash(root_pt);
    for (size_t i = 0; i < ASID_MAP_SIZE; i++) {
        struct asid_entry *e = &asid_map[(idx + i) & ASID_MAP_MASK];
        if (e->state == MAP_EMPTY) {
            return NULL;
        }
        if (e->state == MAP_USED && e->root_pt == root_pt) {
            return e;
        }
    }
    return NULL;
}

static void map_compact_locked(void)
{
    memset(asid_map_tmp, 0, sizeof(asid_map_tmp));
    for (size_t i = 0; i < ASID_MAP_SIZE; i++) {
        struct asid_entry *e = &asid_map[i];
        if (e->state == MAP_USED && e->gen == cur_gen) {
            size_t idx = pt_hash(e->root_pt);
            for (size_t j = 0; j < ASID_MAP_SIZE; j++) {
                struct asid_entry *dst = &asid_map_tmp[(idx + j) & ASID_MAP_MASK];
                if (dst->state == MAP_EMPTY) {
                    *dst = *e;
                    break;
                }
            }
        }
    }
    memcpy(asid_map, asid_map_tmp, sizeof(asid_map));
    map_tombstones = 0;
}

static void map_put_locked(paddr_t root_pt, uint16_t asid, uint64_t gen, uint8_t ran_mask)
{
    size_t idx = pt_hash(root_pt);
    struct asid_entry *first_tomb = NULL;
    for (size_t i = 0; i < ASID_MAP_SIZE; i++) {
        struct asid_entry *e = &asid_map[(idx + i) & ASID_MAP_MASK];
        if (e->state == MAP_USED && e->root_pt == root_pt) {
            if (e->gen == gen) {
                e->ran_mask |= ran_mask;
                e->switch_seq++;
            } else {
                e->ran_mask = ran_mask;
                e->switch_seq = 1;
            }
            e->asid = asid;
            e->gen = gen;
            return;
        }
        if (e->state == MAP_TOMBSTONE && !first_tomb) {
            first_tomb = e;
        } else if (e->state == MAP_EMPTY) {
            struct asid_entry *dst = first_tomb ? first_tomb : e;
            if (dst->state == MAP_TOMBSTONE) {
                map_tombstones--;
            }
            dst->root_pt = root_pt;
            dst->asid = asid;
            dst->gen = gen;
            dst->switch_seq = 1;
            dst->ran_mask = ran_mask;
            dst->state = MAP_USED;
            return;
        }
    }
    map_compact_locked();
    idx = pt_hash(root_pt);
    for (size_t i = 0; i < ASID_MAP_SIZE; i++) {
        struct asid_entry *e = &asid_map[(idx + i) & ASID_MAP_MASK];
        if (e->state == MAP_EMPTY) {
            e->root_pt = root_pt;
            e->asid = asid;
            e->gen = gen;
            e->switch_seq = 1;
            e->ran_mask = ran_mask;
            e->state = MAP_USED;
            return;
        }
    }
    PANIC("vmm_asid: map full");
}

static uint16_t alloc_asid_locked(uint64_t this_hart)
{
    while (next_asid < asid_count && is_reserved(next_asid)) {
        next_asid++;
    }
    if (next_asid < asid_count) {
        return next_asid++;
    }

    // Rollover: advance generation, keep other harts' active ASIDs reserved.
    cur_gen++;
    stat_rollovers++;
    memset(reserved_bm, 0, sizeof(reserved_bm));
    next_asid = 1;

    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        __atomic_store_n(&cpu_flush_pending[h], true, __ATOMIC_RELEASE);
        if (h != this_hart && active_asid[h] != 0 && active_pt[h] != 0) {
            set_reserved(active_asid[h]);
            map_put_locked(active_pt[h], active_asid[h], cur_gen, (uint8_t)(1U << h));
        }
    }

    while (next_asid < asid_count && is_reserved(next_asid)) {
        next_asid++;
    }
    if (next_asid >= asid_count) {
        PANIC("vmm_asid: exhausted ASIDs on rollover");
    }
    return next_asid++;
}

void vmm_asid_init(void)
{
    memset(asid_map, 0, sizeof(asid_map));
    memset(reserved_bm, 0, sizeof(reserved_bm));
    memset(active_pt, 0, sizeof(active_pt));
    memset(active_asid, 0, sizeof(active_asid));
    memset(cpu_flush_pending, 0, sizeof(cpu_flush_pending));
    map_tombstones = 0;
    cur_gen = 1;
    next_asid = 1;

    asid_bits = arch_asid_bits();
    if (asid_bits == 0) {
        asid_count = 1;
        asid_enabled = false;
    } else {
        uint64_t total = 1UL << asid_bits;
        asid_count = (uint16_t)(total > ASID_MAX_CAP ? ASID_MAX_CAP : total);
        asid_enabled = asid_count > 1;
    }
    printf("[INIT] ASIDs ready: %s (hw_bits=%u, usable=%u)\n",
           asid_enabled ? "enabled" : "disabled", asid_bits,
           asid_enabled ? (unsigned)(asid_count - 1) : 0U);
}

void vmm_asid_switch(paddr_t root_pt)
{
    push_off();
    uint64_t h = smp_hartid();
    if (!asid_enabled) {
        active_pt[h] = root_pt;
        active_asid[h] = 0;
        arch_mmu_switch(root_pt);
        pop_off();
        return;
    }

    if (active_pt[h] == root_pt && !__atomic_load_n(&cpu_flush_pending[h], __ATOMIC_ACQUIRE)) {
        pop_off();
        return;
    }

    if (root_pt == vmm_kernel_root()) {
        spin_lock(&asid_lock);
        active_pt[h] = root_pt;
        active_asid[h] = 0;
        bool need_flush = __atomic_load_n(&cpu_flush_pending[h], __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_flush_pending[h], false, __ATOMIC_RELEASE);
        spin_unlock(&asid_lock);
        arch_mmu_switch_asid(root_pt, 0);
        if (need_flush) {
            arch_tlb_flush_all();
        }
        pop_off();
        return;
    }

    spin_lock(&asid_lock);
    stat_switches++;
    struct asid_entry *e = map_find_locked(root_pt);
    uint16_t asid;
    uint8_t hart_bit = (uint8_t)(1U << h);
    if (e && e->gen == cur_gen) {
        asid = e->asid;
        e->ran_mask |= hart_bit;
        e->switch_seq++;
    } else {
        asid = alloc_asid_locked(h);
        map_put_locked(root_pt, asid, cur_gen, hart_bit);
    }
    active_pt[h] = root_pt;
    active_asid[h] = asid;
    bool need_flush = __atomic_load_n(&cpu_flush_pending[h], __ATOMIC_RELAXED);
    __atomic_store_n(&cpu_flush_pending[h], false, __ATOMIC_RELEASE);
    if (!need_flush) {
        stat_flushes_avoided++;
    }
    spin_unlock(&asid_lock);

    arch_mmu_switch_asid(root_pt, asid);
    if (need_flush) {
        arch_tlb_flush_all();
    }
    pop_off();
}

void vmm_asid_flush(paddr_t root_pt)
{
    if (!asid_enabled) {
#ifdef __aarch64__
        if (smp_online_count() > 1) {
            smp_tlb_shootdown();
            return;
        }
#endif
        arch_tlb_flush_all();
        if (smp_online_count() > 1) {
            smp_tlb_shootdown();
        }
        return;
    }

    uint16_t asid = 0;
    uint8_t mask = 0;
    uint32_t seq = 0;
    uint64_t gen = 0;
    push_off();
    spin_lock(&asid_lock);
    struct asid_entry *e = map_find_locked(root_pt);
    if (!e || e->gen != cur_gen) {
        spin_unlock(&asid_lock);
        pop_off();
        return;
    }
    asid = e->asid;
    mask = e->ran_mask;
    seq = e->switch_seq;
    gen = cur_gen;
    stat_asid_flushes++;
    uint64_t self_bit = 1UL << smp_hartid();
    uint64_t remote_mask = (uint64_t)mask & smp_other_harts_mask();
    if (remote_mask == 0) {
        stat_shootdowns_avoided++;
        spin_unlock(&asid_lock);
        if (mask & self_bit) {
            arch_tlb_flush_asid(asid);
        }
        pop_off();
        return;
    }
    stat_shootdowns_sent++;
    spin_unlock(&asid_lock);

#ifdef __aarch64__
    pop_off();
    smp_tlb_shootdown_asid_mask(remote_mask, asid);
#else
    if (mask & self_bit) {
        arch_tlb_flush_asid(asid);
    }
    pop_off();
    smp_tlb_shootdown_asid_mask(remote_mask, asid);
#endif

    // Safe post-flush pruning: drop remote harts that are no longer running this root_pt
    // if no new switch touched this entry while we flushed.
    spin_lock(&asid_lock);
    e = map_find_locked(root_pt);
    if (e && e->gen == gen && e->asid == asid && e->switch_seq == seq) {
        for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
            if ((remote_mask & (1UL << h)) && active_pt[h] != root_pt) {
                e->ran_mask &= (uint8_t)~(1U << h);
            }
        }
    }
    spin_unlock(&asid_lock);
}

void vmm_asid_flush_local(paddr_t root_pt)
{
    if (!asid_enabled) {
        arch_tlb_flush_all();
        return;
    }

    push_off();
    uint64_t h = smp_hartid();
    if (active_pt[h] == root_pt && active_asid[h] != 0) {
        uint16_t asid = active_asid[h];
        pop_off();
        arch_tlb_flush_asid(asid);
        return;
    }
    pop_off();

    uint16_t asid = 0;
    spin_lock(&asid_lock);
    struct asid_entry *e = map_find_locked(root_pt);
    if (e && e->gen == cur_gen) {
        asid = e->asid;
        stat_asid_flushes++;
    }
    spin_unlock(&asid_lock);

    if (asid != 0) {
        arch_tlb_flush_asid(asid);
    }
}

void vmm_asid_free(paddr_t root_pt)
{
    if (!asid_enabled) {
        return;
    }
    spin_lock(&asid_lock);
    struct asid_entry *e = map_find_locked(root_pt);
    if (e) {
        e->root_pt = 0;
        e->gen = 0;
        e->switch_seq = 0;
        e->asid = 0;
        e->ran_mask = 0;
        e->state = MAP_TOMBSTONE;
        map_tombstones++;
        if (map_tombstones > 1024UL) {
            map_compact_locked();
        }
    }
    spin_unlock(&asid_lock);
}

static size_t append_str(char *buf, size_t pos, size_t cap, const char *s)
{
    while (*s && pos + 1 < cap) {
        buf[pos++] = *s++;
    }
    if (cap > 0) {
        buf[pos] = '\0';
    }
    return pos;
}

static size_t append_kv(char *buf, size_t pos, size_t cap, const char *key, uint64_t val)
{
    pos = append_str(buf, pos, cap, key);
    pos = append_str(buf, pos, cap, "=");
    char tmp[24];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (val % 10));
        val /= 10;
    } while (val && n < sizeof(tmp));
    while (n > 0 && pos + 1 < cap) {
        buf[pos++] = tmp[--n];
    }
    return append_str(buf, pos, cap, "\n");
}

size_t vmm_asid_proc_status(char *buf, size_t cap)
{
    spin_lock(&asid_lock);
    unsigned bits = asid_bits;
    uint16_t max_asid = asid_count;
    uint64_t gen = cur_gen;
    uint64_t sw = stat_switches;
    uint64_t av = stat_flushes_avoided;
    uint64_t ro = stat_rollovers;
    uint64_t fl = stat_asid_flushes;
    uint64_t ss = stat_shootdowns_sent;
    uint64_t sa = stat_shootdowns_avoided;
    spin_unlock(&asid_lock);

    size_t pos = 0;
    pos = append_str(buf, pos, cap, asid_enabled ? "enabled=1\n" : "enabled=0\n");
    pos = append_kv(buf, pos, cap, "asid_bits", bits);
    pos = append_kv(buf, pos, cap, "asid_max", max_asid);
    pos = append_kv(buf, pos, cap, "generation", gen);
    pos = append_kv(buf, pos, cap, "switches", sw);
    pos = append_kv(buf, pos, cap, "flushes_avoided", av);
    pos = append_kv(buf, pos, cap, "rollovers", ro);
    pos = append_kv(buf, pos, cap, "asid_flushes", fl);
    pos = append_kv(buf, pos, cap, "shootdowns_sent", ss);
    pos = append_kv(buf, pos, cap, "shootdowns_avoided", sa);
    return pos;
}

ssize_t vmm_asid_proc_command(const char *cmd, size_t len)
{
    while (len > 0 && (cmd[len - 1] == '\n' || cmd[len - 1] == '\r' || cmd[len - 1] == ' ')) {
        len--;
    }
    const char target[] = "rollover";
    bool match = (len == sizeof(target) - 1);
    for (size_t i = 0; match && i < len; i++) {
        match = (cmd[i] == target[i]);
    }
    if (match) {
        spin_lock(&asid_lock);
        next_asid = asid_count;
        spin_unlock(&asid_lock);
        return (ssize_t)len;
    }
    return -EINVAL;
}
