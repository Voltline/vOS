// FILE: kernel/proc.c
// Process management, RV64 context switching, and round-robin scheduling

#include "proc.h"
#include "elf.h"
#include "kernel.h"
#include "mm.h"

static struct process procs[PROC_MAX];
static struct process *current_proc = NULL;
static struct process *idle_proc = NULL;
static int next_pid = 1;

__attribute__((naked))
static void switch_context(struct cpu_context *prev, struct cpu_context *next)
{
    __asm__ __volatile__(
        "sd ra,  0(a0)\n"
        "sd sp,  8(a0)\n"
        "sd s0,  16(a0)\n"
        "sd s1,  24(a0)\n"
        "sd s2,  32(a0)\n"
        "sd s3,  40(a0)\n"
        "sd s4,  48(a0)\n"
        "sd s5,  56(a0)\n"
        "sd s6,  64(a0)\n"
        "sd s7,  72(a0)\n"
        "sd s8,  80(a0)\n"
        "sd s9,  88(a0)\n"
        "sd s10, 96(a0)\n"
        "sd s11, 104(a0)\n"

        "ld ra,  0(a1)\n"
        "ld sp,  8(a1)\n"
        "ld s0,  16(a1)\n"
        "ld s1,  24(a1)\n"
        "ld s2,  32(a1)\n"
        "ld s3,  40(a1)\n"
        "ld s4,  48(a1)\n"
        "ld s5,  56(a1)\n"
        "ld s6,  64(a1)\n"
        "ld s7,  72(a1)\n"
        "ld s8,  80(a1)\n"
        "ld s9,  88(a1)\n"
        "ld s10, 96(a1)\n"
        "ld s11, 104(a1)\n"
        "ret\n"
    );
}

// First-time entry trampoline for a newly spawned user process.
static void user_proc_trampoline(void)
{
    trap_return(current_proc->initial_tf);
}

void proc_init(void)
{
    memset(procs, 0, sizeof(procs));

    // Slot 0 is the boot/idle kernel context.
    idle_proc = &procs[0];
    idle_proc->pid = 0;
    idle_proc->state = PROC_RUNNING;
    idle_proc->root_pt = vmm_kernel_root();
    current_proc = idle_proc;
}

struct process *proc_current(void)
{
    return current_proc;
}

struct process *proc_spawn_elf(const void *elf_data, size_t elf_size)
{
    struct process *p = NULL;
    for (int i = 1; i < PROC_MAX; i++) {
        if (procs[i].state == PROC_UNUSED) {
            p = &procs[i];
            break;
        }
    }
    if (!p) {
        PANIC("proc_spawn_elf: no free process slots");
    }

    memset(p, 0, sizeof(*p));
    p->pid = next_pid++;
    p->root_pt = vmm_create_user_table();
    p->kstack = alloc_pages(PROC_KSTACK_PAGES);

    vaddr_t entry = elf64_load(p->root_pt, elf_data, elf_size);

    // Map user stack at [USER_STACK_TOP - USER_STACK_SIZE, USER_STACK_TOP).
    for (size_t i = 0; i < USER_STACK_PAGES; i++) {
        paddr_t page = alloc_page();
        vaddr_t va = USER_STACK_TOP - USER_STACK_SIZE + i * PAGE_SIZE;
        vmm_map_page(p->root_pt, va, page, PTE_R | PTE_W | PTE_U);
    }

    // Place initial trap_frame at the top of the process kernel stack so that
    // trap_return() sets sscratch = kstack_top automatically on U-mode entry.
    uintptr_t kstack_top = (uintptr_t)p->kstack + PROC_KSTACK_SIZE;
    struct trap_frame *tf = (struct trap_frame *)(kstack_top - sizeof(struct trap_frame));
    memset(tf, 0, sizeof(*tf));
    tf->sp = USER_STACK_TOP;
    tf->sepc = entry;
    // SPP = 0 (return to U-mode), SPIE = 1 (enable interrupts upon sret).
    tf->sstatus = SSTATUS_SPIE;

    p->initial_tf = tf;
    p->ctx.ra = (uint64_t)(uintptr_t)user_proc_trampoline;
    p->ctx.sp = (uint64_t)(uintptr_t)tf;
    p->state = PROC_RUNNABLE;

    return p;
}

void proc_yield(void)
{
    if (!current_proc) {
        return;
    }

    int cur_idx = (int)(current_proc - procs);
    struct process *next = NULL;

    // Round-robin search over user processes first (slots 1..PROC_MAX-1).
    for (int offset = 1; offset <= PROC_MAX; offset++) {
        int idx = (cur_idx + offset) % PROC_MAX;
        if (idx == 0) {
            continue;
        }
        if (procs[idx].state == PROC_RUNNABLE) {
            next = &procs[idx];
            break;
        }
    }

    if (!next) {
        if (current_proc->state == PROC_RUNNING) {
            return;
        }
        next = idle_proc;
    }

    if (next == current_proc) {
        return;
    }

    struct process *prev = current_proc;
    if (prev->state == PROC_RUNNING) {
        prev->state = PROC_RUNNABLE;
    }
    next->state = PROC_RUNNING;
    current_proc = next;

    vmm_switch(next->root_pt);
    switch_context(&prev->ctx, &next->ctx);
}

void proc_exit(int exit_code)
{
    current_proc->exit_code = exit_code;
    current_proc->state = PROC_EXITED;
    proc_yield();
    PANIC("proc_exit: returned after exit");
}

bool proc_has_runnable_user(void)
{
    for (int i = 1; i < PROC_MAX; i++) {
        if (procs[i].state == PROC_RUNNABLE || procs[i].state == PROC_RUNNING) {
            return true;
        }
    }
    return false;
}

int proc_get_exit_code(int pid, int *out_code)
{
    for (int i = 1; i < PROC_MAX; i++) {
        if (procs[i].pid == pid && procs[i].state == PROC_EXITED) {
            if (out_code) {
                *out_code = procs[i].exit_code;
            }
            return 0;
        }
    }
    return -1;
}
