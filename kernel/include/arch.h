// FILE: kernel/include/arch.h
// The interface between the portable kernel and one architecture (kernel/arch/<arch>/).
//
// arch_impl.h of the architecture defines the trap frame, the kernel context, inline register
// and MMU helpers, and the time base; platform.h describes the machine's devices. The functions
// below are implemented in that architecture's directory.

#pragma once

#include "common.h"
#include "arch_impl.h"
#include "platform.h"

struct process;
struct mm;

// ===== Boot and CPUs =====

void arch_trap_init(void);              // Install this CPU's trap vector
void arch_irq_init_cpu(uint64_t cpu);   // Route device interrupts and IPIs to this CPU
void arch_irq_enable_line(uint32_t irq); // A device interrupt; any time for a VirtIO slot's line
void arch_irq_disable_line(uint32_t irq);
void arch_timer_init(void);             // Start this CPU's timer interrupt
void arch_timer_set(uint64_t at);       // Interrupt this CPU when arch_time() reaches `at`
// Start `cpu` on `stack_top`; it calls secondary_main(cpu). False if it does not exist.
bool arch_start_cpu(uint64_t cpu, uintptr_t stack_top);
void secondary_main(uint64_t cpu);

void arch_send_ipi(uint64_t cpu_mask);
void arch_remote_tlb_flush(uint64_t cpu_mask);    // Flush user translations on other CPUs
void arch_remote_tlb_flush_asid(uint64_t cpu_mask, uint16_t asid);
void arch_remote_icache_sync(uint64_t cpu_mask);  // After writing code they may execute

void arch_console_putc(char ch);        // Early, polled console output
__attribute__((noreturn)) void arch_system_reset(bool reboot);
uint64_t arch_rtc_ns(void);             // Wall-clock time from the platform RTC

// ===== Context switch and FP state =====

void arch_switch_context(struct cpu_context *prev, struct cpu_context *next);
// The kernel is built without FP instructions, so user FP registers stay live across traps and
// only need saving when switching threads or building signal frames.
void arch_fp_save(uint64_t *fp);
void arch_fp_restore(const uint64_t *fp);
// Optional vector register state, allocated lazily on the first vector instruction: RVV on
// RISC-V, SVE on AArch64 (NEON lives in arch_fp_save/arch_fp_restore). arch_vec_restore(NULL)
// means the thread has none, so its first vector instruction traps.
void arch_vec_init(void);
void *arch_vec_alloc(void);
void arch_vec_free(void *vec);
void arch_vec_save(void *vec);
void arch_vec_restore(const void *vec);
// SVE vector length in bytes, for prctl(PR_SVE_GET_VL); 0 without SVE (and on RISC-V)
size_t arch_sve_vl(void);

// ===== Traps: the architecture decodes them and calls these (kernel/core/trap.c) =====

enum user_fault {
    FAULT_PAGE_READ,
    FAULT_PAGE_WRITE,
    FAULT_PAGE_EXEC,
    FAULT_ALIGN,      // Misaligned access
    FAULT_BUS,        // No such physical memory
    FAULT_ILLEGAL,    // Undefined instruction
    FAULT_BREAKPOINT,
};

void trap_enter(struct trap_frame *f, bool from_user);
void trap_exit(struct trap_frame *f, bool from_user);
void trap_timer(bool from_user);
void trap_syscall(struct trap_frame *f);
void trap_user_fault(struct trap_frame *f, enum user_fault kind, vaddr_t addr);
void trap_device_irq(uint32_t irq);     // From the interrupt controller

__attribute__((naked)) void trap_return(struct trap_frame *f);

// ===== Signals and the user ABI =====

void arch_sigtramp_code(void *page);    // Code that calls rt_sigreturn, at USER_SIGTRAMP_VA
// struct rt_sigframe, as user space sees it, comes from the architecture's sigframe.h.
struct rt_sigframe;
// Fill the machine context of the frame (a kernel copy) from `f` and the FP state, or back.
void arch_sigframe_save(struct rt_sigframe *sf, const struct trap_frame *f);
void arch_sigframe_restore(struct trap_frame *f, const struct rt_sigframe *sf);
// Run `handler(sig, &frame->info, &frame->uc)` on the frame at `frame_va` in user memory.
void arch_signal_enter(struct trap_frame *f, vaddr_t frame_va, vaddr_t handler, int sig);

// ===== ptrace =====

// NT_PRSTATUS, NT_PRFPREG, and the architecture's own sets (NT_ARM_SVE); 0 if unknown.
// `vec` is the tracee's saved vector state (arch_vec_alloc), or NULL.
size_t arch_regset_size(int type);
void arch_regset_get(int type, const struct trap_frame *f, const uint64_t *fp, const void *vec, uint64_t *out);
void arch_regset_set(int type, struct trap_frame *f, uint64_t *fp, void *vec, const uint64_t *in, size_t size);
// PTRACE_SINGLESTEP: arrange for the tracee to stop after one instruction. Negative on error.
int arch_step_prepare(struct process *t, struct mm *mm, const struct trap_frame *f);
void arch_step_cancel(struct process *t, struct mm *mm); // Undo a step that did not happen
bool arch_step_hit(struct trap_frame *f); // A breakpoint trap that was the end of a step
