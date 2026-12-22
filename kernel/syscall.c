// FILE: kernel/syscall.c
// OpenSBI ecall wrappers and Linux-aligned RISC-V user syscall dispatcher

#include "syscall.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "trap.h"

struct sbiret sbi_call(
    long arg0, long arg1, long arg2, long arg3,
    long arg4, long arg5, long fid, long eid)
{
    register long a0 __asm__("a0") = arg0;
    register long a1 __asm__("a1") = arg1;
    register long a2 __asm__("a2") = arg2;
    register long a3 __asm__("a3") = arg3;
    register long a4 __asm__("a4") = arg4;
    register long a5 __asm__("a5") = arg5;
    register long a6 __asm__("a6") = fid;
    register long a7 __asm__("a7") = eid;

    __asm__ __volatile__(
        "ecall"
        : "=r"(a0), "=r"(a1)
        : "r"(a0), "r"(a1), "r"(a2), "r"(a3),
          "r"(a4), "r"(a5), "r"(a6), "r"(a7)
        : "memory"
    );
    return (struct sbiret){.error = a0, .value = a1};
}

void sbi_set_timer(uint64_t stime_value)
{
    sbi_call((long)stime_value, 0, 0, 0, 0, 0, 0, SBI_EID_TIME);
}

uint64_t read_time(void)
{
    uint64_t t;
    __asm__ __volatile__("rdtime %0" : "=r"(t));
    return t;
}

static long sys_write(int fd, vaddr_t buf, size_t count)
{
    if (fd != 1 && fd != 2) {
        return -EBADF;
    }

    struct process *p = proc_current();
    size_t written = 0;

    while (written < count) {
        vaddr_t cur_va = buf + written;
        paddr_t pa = 0;
        uint64_t flags = 0;

        if (!vmm_translate(p->root_pt, cur_va, &pa, &flags) ||
            (flags & (PTE_U | PTE_R)) != (PTE_U | PTE_R)) {
            return written > 0 ? (long)written : -EFAULT;
        }

        size_t page_rem = PAGE_SIZE - (size_t)(cur_va & (PAGE_SIZE - 1));
        size_t chunk = (count - written < page_rem) ? (count - written) : page_rem;
        const char *kptr = (const char *)(uintptr_t)pa;
        for (size_t i = 0; i < chunk; i++) {
            putchar(kptr[i]);
        }
        written += chunk;
    }

    return (long)written;
}

void syscall_dispatch(struct trap_frame *f)
{
    long sysno = (long)f->a7;
    long ret = -ENOSYS;

    switch (sysno) {
    case SYS_write:
        ret = sys_write((int)f->a0, (vaddr_t)f->a1, (size_t)f->a2);
        break;
    case SYS_exit:
    case SYS_exit_group:
        proc_exit((int)f->a0);
        break;
    case SYS_sched_yield:
        proc_yield();
        ret = 0;
        break;
    case SYS_getpid:
        ret = (long)proc_current()->pid;
        break;
    default:
        printf("[SYSCALL] unimplemented sysno=%ld (pid=%d, sepc=%lx)\n",
               sysno, proc_current()->pid, f->sepc);
        ret = -ENOSYS;
        break;
    }

    f->a0 = (uint64_t)ret;
}
