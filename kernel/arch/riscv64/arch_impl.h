// FILE: kernel/arch/riscv64/arch_impl.h
// RISC-V 64 (RV64GC, S-mode under OpenSBI, Sv39) definitions behind kernel/include/arch.h

#pragma once

#include "common.h"

#define ARCH_NAME        "riscv64"
#define ARCH_VERSION     "RV64 Sv39" // In uname(2)
#define ARCH_ELF_MACHINE 243        // EM_RISCV
uint64_t arch_hwcap(void);
#define ARCH_HWCAP       arch_hwcap()
#define ARCH_SYSCALL_INSN_SIZE 4    // ecall
#define ARCH_O_DIRECTORY 00200000   // The generic open(2) flag values
#define ARCH_O_NOFOLLOW  00400000
#define ARCH_RISCV_FLUSH_ICACHE 1   // System call 259, riscv_flush_icache

// ===== Control and status registers =====

#define READ_CSR(reg)                                                         \
    ({                                                                        \
        uint64_t __tmp;                                                       \
        __asm__ __volatile__("csrr %0, " #reg : "=r"(__tmp));                 \
        __tmp;                                                                \
    })

#define WRITE_CSR(reg, value)                                                 \
    do {                                                                      \
        uint64_t __tmp = (uint64_t)(value);                                   \
        __asm__ __volatile__("csrw " #reg ", %0" ::"r"(__tmp));               \
    } while (0)

// sstatus bitmasks
#define SSTATUS_SIE        (1UL << 1)
#define SSTATUS_SPIE       (1UL << 5)
#define SSTATUS_SPP        (1UL << 8)
#define SSTATUS_VS_MASK    (3UL << 9)  // Vector extension state (RVV)
#define SSTATUS_VS_INITIAL (1UL << 9)
#define SSTATUS_VS_CLEAN   (2UL << 9)
#define SSTATUS_VS_DIRTY   (3UL << 9)
#define SSTATUS_FS_INITIAL (1UL << 13) // Enable user-mode FPU (rv64gc / lp64d)
#define SSTATUS_SUM        (1UL << 18) // Allow S-mode access to U-mode pages when needed

// sie bitmasks
#define SIE_SSIE (1UL << 1)
#define SIE_STIE (1UL << 5)
#define SIE_SEIE (1UL << 9)

// scause values
#define SCAUSE_INTERRUPT_BIT (1UL << 63)
#define SCAUSE_IRQ_S_SOFT    1UL
#define SCAUSE_IRQ_S_TIMER   5UL
#define SCAUSE_IRQ_S_EXT     9UL
#define SCAUSE_EXC_ECALL_U   8UL

// ===== Trap frame and kernel context =====

// 31 general-purpose registers + sepc + sstatus + padding (34 * 8 = 272 bytes, 16-byte aligned).
struct trap_frame {
    uint64_t ra;      // 0
    uint64_t gp;      // 8
    uint64_t tp;      // 16
    uint64_t t0;      // 24
    uint64_t t1;      // 32
    uint64_t t2;      // 40
    uint64_t t3;      // 48
    uint64_t t4;      // 56
    uint64_t t5;      // 64
    uint64_t t6;      // 72
    uint64_t a0;      // 80
    uint64_t a1;      // 88
    uint64_t a2;      // 96
    uint64_t a3;      // 104
    uint64_t a4;      // 112
    uint64_t a5;      // 120
    uint64_t a6;      // 128
    uint64_t a7;      // 136
    uint64_t s0;      // 144
    uint64_t s1;      // 152
    uint64_t s2;      // 160
    uint64_t s3;      // 168
    uint64_t s4;      // 176
    uint64_t s5;      // 184
    uint64_t s6;      // 192
    uint64_t s7;      // 200
    uint64_t s8;      // 208
    uint64_t s9;      // 216
    uint64_t s10;     // 224
    uint64_t s11;     // 232
    uint64_t sp;      // 240
    uint64_t sepc;      // 248
    uint64_t sstatus;   // 256
    uint64_t kernel_tp; // 264 (saved S-mode hartid while running in U-mode)
} __attribute__((packed));

// Callee-saved registers of a kernel thread that is switched out
struct cpu_context {
    uint64_t ra;
    uint64_t sp;
    uint64_t s0;
    uint64_t s1;
    uint64_t s2;
    uint64_t s3;
    uint64_t s4;
    uint64_t s5;
    uint64_t s6;
    uint64_t s7;
    uint64_t s8;
    uint64_t s9;
    uint64_t s10;
    uint64_t s11;
};

#define ARCH_FP_WORDS 33 // f0..f31, fcsr
#define ARCH_REGSET_WORDS 33 // Largest ptrace register set (NT_PRFPREG), in 8-byte words

static inline void arch_context_init(struct cpu_context *c, void (*entry)(void), uintptr_t stack)
{
    c->ra = (uint64_t)(uintptr_t)entry;
    c->sp = stack;
}

// ===== System call ABI: number in a7, arguments in a0..a5, result in a0 =====

static inline long arch_syscall_nr(const struct trap_frame *f) { return (long)f->a7; }
static inline uint64_t arch_syscall_arg(const struct trap_frame *f, int n)
{
    return ((const uint64_t *)(const void *)&f->a0)[n];
}
static inline void arch_syscall_set_arg0(struct trap_frame *f, uint64_t v) { f->a0 = v; }
// Argument register `n` (0..5) as the caller sees it after the call: port_recv_short() returns words there
static inline void arch_syscall_set_arg(struct trap_frame *f, int n, uint64_t v) { ((uint64_t *)(void *)&f->a0)[n] = v; }
static inline uint64_t arch_syscall_ret(const struct trap_frame *f) { return f->a0; }
static inline void arch_syscall_set_ret(struct trap_frame *f, uint64_t v) { f->a0 = v; }

static inline vaddr_t arch_user_pc(const struct trap_frame *f) { return f->sepc; }
static inline void arch_set_user_pc(struct trap_frame *f, vaddr_t pc) { f->sepc = pc; }
static inline vaddr_t arch_user_sp(const struct trap_frame *f) { return f->sp; }
static inline void arch_set_user_sp(struct trap_frame *f, vaddr_t sp) { f->sp = sp; }
static inline void arch_set_user_tls(struct trap_frame *f, uint64_t tls) { f->tp = tls; }

// A new user thread starts at `pc` with stack `sp`, interrupts on, and the FPU usable.
static inline void arch_user_entry(struct trap_frame *f, vaddr_t pc, vaddr_t sp)
{
    f->sp = sp;
    f->sepc = pc;
    f->sstatus = SSTATUS_SPIE | SSTATUS_FS_INITIAL;
}

// ===== This hart =====

static inline uint64_t arch_cpu_id(void)
{
    uint64_t id;
    __asm__ __volatile__("mv %0, tp" : "=r"(id));
    return id;
}

static inline void arch_set_cpu_id(uint64_t id)
{
    __asm__ __volatile__("mv tp, %0" ::"r"(id));
}

static inline bool arch_irq_enabled(void) { return (READ_CSR(sstatus) & SSTATUS_SIE) != 0; }
static inline void arch_irq_disable(void) { __asm__ __volatile__("csrc sstatus, %0" ::"r"(SSTATUS_SIE) : "memory"); }
static inline void arch_irq_enable(void) { __asm__ __volatile__("csrs sstatus, %0" ::"r"(SSTATUS_SIE) : "memory"); }

struct process;
bool arch_vec_handle_trap(struct process *p, struct trap_frame *f, uint64_t stval);

static inline void arch_wait_for_interrupt(void) { __asm__ __volatile__("wfi"); }
static inline void arch_nop(void) { __asm__ __volatile__("nop"); }

// Full fence between normal memory accesses, and between device and memory accesses
static inline void arch_mb(void) { __asm__ __volatile__("fence rw, rw" ::: "memory"); }
static inline void arch_io_mb(void) { __asm__ __volatile__("fence iorw, iorw" ::: "memory"); }
// Make code written by this hart visible to its own instruction fetch
static inline void arch_icache_sync_local(void) { __asm__ __volatile__("fence.i" ::: "memory"); }
// The kernel wrote code through its own mapping (nothing to do: no data cache maintenance)
static inline void arch_code_written(paddr_t pa, size_t len) { (void)pa; (void)len; }

// ===== Time: the `time` CSR counts at the platform timebase =====

// QEMU virt aclint-mtimer frequency is 10 MHz -> 10 ms timeslice = 100,000 ticks.
#define ARCH_TIMEBASE_HZ 10000000UL
#define ARCH_TICK_INTERVAL (ARCH_TIMEBASE_HZ / 100) // One scheduler tick, 10 ms

static inline uint64_t arch_time(void)
{
    uint64_t t;
    __asm__ __volatile__("rdtime %0" : "=r"(t));
    return t;
}
static inline uint64_t arch_ticks_to_ns(uint64_t t) { return t * (1000000000UL / ARCH_TIMEBASE_HZ); }
static inline uint64_t arch_ns_to_ticks(uint64_t ns) { return ns / (1000000000UL / ARCH_TIMEBASE_HZ); }

// ===== Page tables (Sv39) =====
// The kernel speaks in the flags below; on RISC-V they are the hardware bits themselves.

#define PTE_V (1UL << 0) // Valid
#define PTE_R (1UL << 1) // Readable
#define PTE_W (1UL << 2) // Writable
#define PTE_X (1UL << 3) // Executable
#define PTE_U (1UL << 4) // User-mode accessible
#define PTE_G (1UL << 5) // Global mapping
#define PTE_A (1UL << 6) // Accessed
#define PTE_D (1UL << 7) // Dirty
#define PTE_DEVICE 0 // Device memory (uncached); RISC-V takes this from the physical memory map
#define PTE_FLAGS_MASK 0x3ffUL

#define ARCH_PT_LEVELS 3 // 9 bits each, 1 GiB entries at the top

// A leaf (with PTE_V) or populated-but-inaccessible (without) entry
static inline uint64_t pte_make(paddr_t pa, uint64_t flags) { return ((pa >> 12) << 10) | flags; }
static inline uint64_t pte_make_huge(paddr_t pa, uint64_t flags) { return ((pa >> 12) << 10) | flags; }
// An entry pointing at the next-level table
static inline uint64_t pte_table(paddr_t pa) { return ((pa >> 12) << 10) | PTE_V; }
static inline paddr_t pte_pa(uint64_t pte) { return ((pte >> 10) & 0x00000fffffffffffUL) << 12; }
static inline uint64_t pte_flags(uint64_t pte) { return pte & PTE_FLAGS_MASK; }
static inline bool pte_valid(uint64_t pte) { return (pte & PTE_V) != 0; }
static inline bool pte_is_leaf(uint64_t pte) { return (pte & (PTE_R | PTE_W | PTE_X)) != 0; }

static inline void arch_tlb_flush_all(void) { __asm__ __volatile__("sfence.vma" ::: "memory"); }
static inline void arch_tlb_flush_page(vaddr_t va) { __asm__ __volatile__("sfence.vma %0, zero" ::"r"(va) : "memory"); }
static inline void arch_tlb_flush_asid(uint16_t asid)
{
    __asm__ __volatile__("sfence.vma zero, %0" ::"r"((uint64_t)asid) : "memory");
}

#define SATP_MODE_SV39  (8UL << 60)
#define SATP_ASID_SHIFT 44
#define SATP_ASID_MASK  (0xffffUL << SATP_ASID_SHIFT)

static inline unsigned arch_asid_bits(void)
{
    uint64_t old = READ_CSR(satp);
    WRITE_CSR(satp, old | SATP_ASID_MASK);
    uint64_t mask = (READ_CSR(satp) & SATP_ASID_MASK) >> SATP_ASID_SHIFT;
    WRITE_CSR(satp, old);
    unsigned bits = 0;
    while (bits < 16 && (mask & (1UL << bits))) {
        bits++;
    }
    return bits;
}

static inline void arch_mmu_switch_asid(paddr_t root_pt, uint16_t asid)
{
    WRITE_CSR(satp, SATP_MODE_SV39 | ((uint64_t)asid << SATP_ASID_SHIFT) | (root_pt >> 12));
}

static inline void arch_mmu_switch(paddr_t root_pt)
{
    arch_tlb_flush_all();
    arch_mmu_switch_asid(root_pt, 0);
    arch_tlb_flush_all();
}

static inline uint64_t arch_mmu_root_reg(void) { return READ_CSR(satp); }
