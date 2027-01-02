// FILE: kernel/arch/aarch64/arch_impl.h
// AArch64 (ARMv8-A, EL1, 4 KiB pages, 39-bit addresses) definitions behind kernel/include/arch.h

#pragma once

#include "common.h"

#define ARCH_NAME        "aarch64"
#define ARCH_VERSION     "AArch64 VA39" // In uname(2)
#define ARCH_ELF_MACHINE 183            // EM_AARCH64
#define ARCH_SYSCALL_INSN_SIZE 4        // svc #0
#define ARCH_SA_RESTORER 1              // struct sigaction has sa_restorer (unused: see USER_SIGTRAMP_VA)
#define ARCH_O_DIRECTORY 00040000      // AArch64's own open(2) flag values; O_DIRECT and
#define ARCH_O_NOFOLLOW  00100000      // O_LARGEFILE (always set by musl) also move, and are ignored

uint64_t arch_hwcap(void);
#define ARCH_HWCAP arch_hwcap()

#define READ_SYSREG(reg)                                                      \
    ({                                                                        \
        uint64_t __tmp;                                                       \
        __asm__ __volatile__("mrs %0, " #reg : "=r"(__tmp));                  \
        __tmp;                                                                \
    })

#define WRITE_SYSREG(reg, value)                                              \
    do {                                                                      \
        uint64_t __tmp = (uint64_t)(value);                                   \
        __asm__ __volatile__("msr " #reg ", %0" ::"r"(__tmp) : "memory");     \
    } while (0)

static inline void arch_isb(void) { __asm__ __volatile__("isb" ::: "memory"); }

// PSTATE / SPSR_EL1 bits
#define PSTATE_MODE_MASK 0xfUL      // M[3:0]; 0 is EL0t
#define PSTATE_MODE_EL1H 0x5UL
#define PSTATE_SS        (1UL << 21) // Software step
#define PSTATE_I         (1UL << 7)
#define PSTATE_NZCV      0xf0000000UL

// ===== Trap frame and kernel context =====

struct trap_frame {
    uint64_t x[31];  // 0: x0..x30
    uint64_t sp;     // 248: SP_EL0 for traps from user mode
    uint64_t pc;     // 256: ELR_EL1
    uint64_t pstate; // 264: SPSR_EL1
    uint64_t tls;    // 272: TPIDR_EL0
    uint64_t pad;    // 280
};
_Static_assert(sizeof(struct trap_frame) == 288, "trap_frame layout is used by entry.c");

// Callee-saved registers of a kernel thread that is switched out
struct cpu_context {
    uint64_t x19_x28[10];
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
};

// q0..q31, then FPSR | FPCR << 32, then a reserved word: struct user_fpsimd_state
#define ARCH_FP_WORDS 66
// Largest ptrace register set, in 8-byte words: NT_ARM_SVE at the 512-bit vector length
#define ARCH_REGSET_WORDS 277

// SVE (cpu.c): vector length in bytes (0 without SVE), and the size of a saved register set
extern size_t sve_vl;
size_t sve_regs_size(void);
struct process;
bool arch_sve_trap(struct process *p);

static inline void arch_context_init(struct cpu_context *c, void (*entry)(void), uintptr_t stack)
{
    c->lr = (uint64_t)(uintptr_t)entry;
    c->sp = stack;
    c->fp = 0;
}

// ===== System call ABI: number in x8, arguments in x0..x5, result in x0 =====

static inline long arch_syscall_nr(const struct trap_frame *f) { return (long)f->x[8]; }
static inline uint64_t arch_syscall_arg(const struct trap_frame *f, int n) { return f->x[n]; }
static inline void arch_syscall_set_arg0(struct trap_frame *f, uint64_t v) { f->x[0] = v; }
static inline void arch_syscall_set_arg(struct trap_frame *f, int n, uint64_t v) { f->x[n] = v; }
static inline uint64_t arch_syscall_ret(const struct trap_frame *f) { return f->x[0]; }
static inline void arch_syscall_set_ret(struct trap_frame *f, uint64_t v) { f->x[0] = v; }

static inline vaddr_t arch_user_pc(const struct trap_frame *f) { return f->pc; }
static inline void arch_set_user_pc(struct trap_frame *f, vaddr_t pc) { f->pc = pc; }
static inline vaddr_t arch_user_sp(const struct trap_frame *f) { return f->sp; }
static inline void arch_set_user_sp(struct trap_frame *f, vaddr_t sp) { f->sp = sp; }
static inline void arch_set_user_tls(struct trap_frame *f, uint64_t tls) { f->tls = tls; }

// A new user thread starts at `pc` with stack `sp`, in EL0 with interrupts unmasked.
static inline void arch_user_entry(struct trap_frame *f, vaddr_t pc, vaddr_t sp)
{
    f->sp = sp;
    f->pc = pc;
    f->pstate = 0;
}

// ===== This CPU =====

static inline uint64_t arch_cpu_id(void) { return READ_SYSREG(tpidr_el1); }
static inline void arch_set_cpu_id(uint64_t id) { WRITE_SYSREG(tpidr_el1, id); }

static inline bool arch_irq_enabled(void) { return (READ_SYSREG(daif) & PSTATE_I) == 0; }
static inline void arch_irq_disable(void) { __asm__ __volatile__("msr daifset, #2" ::: "memory"); }
static inline void arch_irq_enable(void) { __asm__ __volatile__("msr daifclr, #2" ::: "memory"); }

static inline void arch_wait_for_interrupt(void) { __asm__ __volatile__("wfi" ::: "memory"); }
static inline void arch_nop(void) { __asm__ __volatile__("nop"); }

static inline void arch_mb(void) { __asm__ __volatile__("dmb ish" ::: "memory"); }
static inline void arch_io_mb(void) { __asm__ __volatile__("dsb sy" ::: "memory"); }
// Instruction caches are invalidated in the whole inner-shareable domain, so other CPUs need
// nothing more than the context synchronization of their next exception return.
static inline void arch_icache_sync_local(void)
{
    __asm__ __volatile__("dsb ish\n\tic ialluis\n\tdsb ish\n\tisb" ::: "memory");
}
// The kernel wrote code through its own mapping: push it out of the data cache.
void arch_code_written(paddr_t pa, size_t len);

// ===== Time: the virtual counter, at CNTFRQ_EL0 =====

extern uint64_t arch_timebase_hz;
extern uint64_t arch_tick_interval;
extern uint64_t arch_ns_mult;   // ns = ticks * arch_ns_mult >> 32
extern uint64_t arch_tick_mult; // ticks = ns * arch_tick_mult >> 32
#define ARCH_TIMEBASE_HZ arch_timebase_hz
#define ARCH_TICK_INTERVAL arch_tick_interval // One scheduler tick, 10 ms

static inline uint64_t arch_time(void)
{
    uint64_t t;
    __asm__ __volatile__("isb\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory");
    return t;
}
static inline uint64_t arch_ticks_to_ns(uint64_t t)
{
    return (uint64_t)(((unsigned __int128)t * arch_ns_mult) >> 32);
}
static inline uint64_t arch_ns_to_ticks(uint64_t ns)
{
    return (uint64_t)(((unsigned __int128)ns * arch_tick_mult) >> 32);
}

// ===== Page tables: 4 KiB granule, three levels (T0SZ = 25) =====
// The kernel speaks in the neutral flags below. pte_make() turns them into descriptor bits,
// and pte_flags() reads them back. Entries without PTE_V are invalid to the MMU, which ignores
// their other bits, so the kernel can keep a page's address and flags there (PROT_NONE).

#define PTE_V (1UL << 0) // Valid
#define PTE_R (1UL << 1) // Readable
#define PTE_W (1UL << 2) // Writable
#define PTE_X (1UL << 3) // Executable
#define PTE_U (1UL << 4) // User-mode accessible
#define PTE_G (1UL << 5) // Global mapping
#define PTE_A (1UL << 6) // Accessed
#define PTE_D (1UL << 7) // Dirty
#define PTE_DEVICE (1UL << 8) // Device memory (nGnRE)

#define ARCH_PT_LEVELS 3

#define DESC_VALID    (1UL << 0)
#define DESC_PAGE     (1UL << 1) // Page (level 3) or table (levels 1 and 2)
#define DESC_ATTR_DEV (1UL << 2) // AttrIndx 1: MAIR_EL1 attribute 1, device memory
#define DESC_AP_USER  (1UL << 6) // AP[1]: EL0 access
#define DESC_AP_RO    (1UL << 7) // AP[2]: read-only
#define DESC_SH_INNER (3UL << 8)
#define DESC_AF       (1UL << 10)
#define DESC_NG       (1UL << 11)
#define DESC_PXN      (1UL << 53)
#define DESC_UXN      (1UL << 54)
#define DESC_SW_LEAF  (1UL << 55) // Software bits, ignored by the MMU
#define DESC_SW_R     (1UL << 56)
#define DESC_SW_D     (1UL << 57)
#define DESC_ADDR     0x0000fffffffff000UL

static inline uint64_t pte_make(paddr_t pa, uint64_t flags)
{
    uint64_t d = (pa & DESC_ADDR) | DESC_PAGE | DESC_SW_LEAF;
    d |= (flags & PTE_V) ? DESC_VALID : 0;
    d |= (flags & PTE_R) ? DESC_SW_R : 0;
    d |= (flags & PTE_W) ? 0 : DESC_AP_RO;
    d |= (flags & PTE_U) ? DESC_AP_USER | DESC_NG : 0;
    d |= (flags & PTE_G) ? 0 : DESC_NG;
    d |= (flags & PTE_A) ? DESC_AF : 0;
    d |= (flags & PTE_D) ? DESC_SW_D : 0;
    d |= (flags & PTE_DEVICE) ? DESC_ATTR_DEV : DESC_SH_INNER;
    if (flags & PTE_U) {
        d |= DESC_PXN | ((flags & PTE_X) ? 0 : DESC_UXN);
    } else {
        d |= DESC_UXN | ((flags & PTE_X) ? 0 : DESC_PXN);
    }
    return d;
}

static inline uint64_t pte_make_huge(paddr_t pa, uint64_t flags)
{
    return pte_make(pa, flags) & ~DESC_PAGE;
}

static inline uint64_t pte_flags(uint64_t d)
{
    uint64_t f = 0;
    f |= (d & DESC_VALID) ? PTE_V : 0;
    f |= (d & DESC_SW_R) ? PTE_R : 0;
    f |= (d & DESC_AP_RO) ? 0 : PTE_W;
    f |= (d & DESC_AP_USER) ? PTE_U : 0;
    f |= (d & DESC_NG) ? 0 : PTE_G;
    f |= (d & DESC_AF) ? PTE_A : 0;
    f |= (d & DESC_SW_D) ? PTE_D : 0;
    f |= (d & DESC_ATTR_DEV) ? PTE_DEVICE : 0;
    f |= (d & ((d & DESC_AP_USER) ? DESC_UXN : DESC_PXN)) ? 0 : PTE_X;
    return f;
}

static inline uint64_t pte_table(paddr_t pa) { return (pa & DESC_ADDR) | DESC_PAGE | DESC_VALID; }
static inline paddr_t pte_pa(uint64_t d) { return d & DESC_ADDR; }
static inline bool pte_valid(uint64_t d) { return (d & DESC_VALID) != 0; }
static inline bool pte_is_leaf(uint64_t d) { return (d & DESC_SW_LEAF) != 0; }

#define TTBR_ASID_SHIFT 48

static inline unsigned arch_asid_bits(void)
{
    // TCR_EL1.AS=0 selects 8-bit ASIDs in TTBR0_EL1[55:48].
    return 8;
}

static inline void arch_tlb_flush_all(void)
{
    __asm__ __volatile__("dsb ishst\n\ttlbi vmalle1\n\tdsb nsh\n\tisb" ::: "memory");
}
static inline void arch_tlb_flush_page(vaddr_t va)
{
    __asm__ __volatile__("dsb ishst\n\ttlbi vaae1, %0\n\tdsb nsh\n\tisb" ::"r"(va >> 12) : "memory");
}
static inline void arch_tlb_flush_asid(uint16_t asid)
{
    uint64_t arg = (uint64_t)asid << TTBR_ASID_SHIFT;
    __asm__ __volatile__("dsb ishst\n\ttlbi aside1, %0\n\tdsb nsh\n\tisb" ::"r"(arg) : "memory");
}

static inline void arch_mmu_switch_asid(paddr_t root_pt, uint16_t asid)
{
    uint64_t ttbr = ((uint64_t)asid << TTBR_ASID_SHIFT) | root_pt;
    __asm__ __volatile__("dsb ishst\n\tmsr ttbr0_el1, %0\n\tisb" ::"r"(ttbr) : "memory");
}

static inline void arch_mmu_switch(paddr_t root_pt)
{
    __asm__ __volatile__("dsb ishst\n\tmsr ttbr0_el1, %0\n\tisb\n\ttlbi vmalle1\n\tdsb nsh\n\tisb"
                         ::"r"(root_pt) : "memory");
}

static inline uint64_t arch_mmu_root_reg(void) { return READ_SYSREG(ttbr0_el1); }
