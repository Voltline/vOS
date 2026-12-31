// FILE: kernel/core/trap.c
// What traps mean to the portable kernel: time accounting, the scheduler tick, system calls,
// user faults, and signal delivery on the way back to user mode

#include "virtio_mmio.h"
#include "trap.h"
#include "kernel.h"
#include "mm.h"
#include "net.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "tty.h"
#include "trace.h"

void trap_enter(struct trap_frame *f, bool from_user)
{
    (void)f;
    if (from_user) {
        proc_account(TIME_USER);
        smp_cpu()->in_user = false;
    }
}

void trap_exit(struct trap_frame *f, bool from_user)
{
    if (from_user) {
        if (smp_cpu()->resched) {
            smp_cpu()->resched = false;
            proc_yield();
        }
        proc_cpu_limit_check();
        signal_deliver(f);
        proc_account(TIME_SYS);
        smp_cpu()->in_user = true;
    }
}

void trap_timer(bool from_user)
{
    proc_tick();
    net_timer_tick();
    virtio_gpu_tick();
    if (from_user) {
        proc_yield();
    }
}

// The program counter is already past the system call instruction.
void trap_syscall(struct trap_frame *f)
{
    struct process *p = proc_current();
    p->in_syscall = true;
    p->syscall_a0 = arch_syscall_arg(f, 0);
    if (!p->tracer || ptrace_syscall_entry(f)) {
        syscall_dispatch(f);
    }
    if (p->tracer) {
        ptrace_syscall_exit(f);
    }
}

// Resolve a page fault, or deliver a user-mode exception as a signal.
void trap_user_fault(struct trap_frame *f, enum user_fault kind, vaddr_t addr)
{
    int sig;
    int code;
    switch (kind) {
    case FAULT_ALIGN:
        sig = SIGBUS;
        code = BUS_ADRALN;
        break;
    case FAULT_BUS:
        sig = SIGBUS;
        code = BUS_ADRERR;
        break;
    case FAULT_ILLEGAL:
        sig = SIGILL;
        code = ILL_ILLOPC;
        break;
    case FAULT_BREAKPOINT:
        if (ptrace_step_trap(f)) {
            return;
        }
        sig = SIGTRAP;
        code = TRAP_BRKPT;
        break;
    default: {
        int access = kind == FAULT_PAGE_EXEC ? PROT_EXEC : kind == FAULT_PAGE_WRITE ? PROT_WRITE : PROT_READ;
        sig = mm_fault(proc_current()->group->mm, addr, access, &code);
        TRACE(TRACE_FAULT, addr, access, sig);
        if (sig == 0) {
            return;
        }
        if (sig == SIGKILL) {
            printf("[MM] out of memory: killed process %d (%s)\n", proc_current()->tgid,
                   proc_current()->group->comm);
            proc_exit_group(SIGKILL);
        }
        break;
    }
    }
    signal_force(sig, code, addr);
}

uint64_t timer_ticks(void)
{
    return arch_time() / ARCH_TICK_INTERVAL;
}

// Start this CPU's scheduler tick.
void timer_init(void)
{
    struct cpu *c = smp_cpu();
    c->next_tick = c->timer_at = arch_time() + ARCH_TICK_INTERVAL;
    arch_timer_set(c->timer_at);
    arch_timer_init();
}

void trap_device_irq(uint32_t irq)
{
    smp_cpu()->in_irq = true;
    if (irq == IRQ_UART0) {
        tty_handle_irq();
    } else if (!virtio_mmio_dispatch(irq)) {
        net_handle_irq();
    }
    smp_cpu()->in_irq = false;
}
