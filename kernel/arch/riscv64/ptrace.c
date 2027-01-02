// FILE: kernel/arch/riscv64/ptrace.c
// ptrace register sets, and single step: RISC-V has no hardware single step, so
// PTRACE_SINGLESTEP plants a c.ebreak at the next instruction.

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"

#define NT_PRSTATUS 1
#define NT_PRFPREG  2
#define REGS_SIZE   (32 * 8)  // struct user_regs_struct: pc, then x1..x31
#define FPREGS_SIZE (33 * 8)  // struct __riscv_d_ext_state: f0..f31 and fcsr
#define C_EBREAK    0x9002U

// Trap frame offsets of x1..x31, in units of 8 bytes
static const uint8_t reg_slot[32] = {
    [1] = 0, [2] = 30, [3] = 1, [4] = 2, [5] = 3, [6] = 4, [7] = 5, [8] = 18, [9] = 19,
    [10] = 10, [11] = 11, [12] = 12, [13] = 13, [14] = 14, [15] = 15, [16] = 16, [17] = 17,
    [18] = 20, [19] = 21, [20] = 22, [21] = 23, [22] = 24, [23] = 25, [24] = 26, [25] = 27,
    [26] = 28, [27] = 29, [28] = 6, [29] = 7, [30] = 8, [31] = 9,
};


static uint64_t get_reg(const struct trap_frame *f, unsigned r)
{
    return r == 0 ? 0 : ((const uint64_t *)(const void *)f)[reg_slot[r & 31]];
}

static int64_t sext(uint64_t v, int bits)
{
    return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

// Where the instruction at f->sepc goes next, evaluating branches with the current registers.
static vaddr_t next_pc(const struct trap_frame *f, uint32_t insn)
{
    vaddr_t pc = f->sepc;
    if ((insn & 3) != 3) { // Compressed
        uint32_t c = insn & 0xffff;
        uint32_t op = c & 3;
        uint32_t funct3 = c >> 13;
        if (op == 1 && funct3 == 5) { // c.j
            uint64_t imm = ((c >> 1) & 0x800) | ((c >> 7) & 0x10) | ((c >> 1) & 0x300) | ((c << 2) & 0x400) |
                           ((c >> 1) & 0x40) | ((c << 1) & 0x80) | ((c >> 2) & 0xe) | ((c << 3) & 0x20);
            return pc + (vaddr_t)sext(imm, 12);
        }
        if (op == 1 && funct3 >= 6) { // c.beqz, c.bnez
            uint64_t imm = ((c >> 4) & 0x100) | ((c >> 7) & 0x18) | ((c << 1) & 0xc0) | ((c >> 2) & 6) |
                           ((c << 3) & 0x20);
            bool zero = get_reg(f, 8 + ((c >> 7) & 7)) == 0;
            return zero == (funct3 == 6) ? pc + (vaddr_t)sext(imm, 9) : pc + 2;
        }
        if (op == 2 && funct3 == 4 && ((c >> 2) & 31) == 0 && ((c >> 7) & 31) != 0) { // c.jr, c.jalr
            return get_reg(f, (c >> 7) & 31) & ~1UL;
        }
        return pc + 2;
    }
    uint32_t opcode = insn & 0x7f;
    unsigned rs1 = (insn >> 15) & 31;
    unsigned rs2 = (insn >> 20) & 31;
    if (opcode == 0x6f) { // jal
        uint64_t imm = ((uint64_t)(insn >> 31) << 20) | ((insn >> 21) & 0x3ff) << 1 | ((insn >> 20) & 1) << 11 |
                       (insn & 0xff000);
        return pc + (vaddr_t)sext(imm, 21);
    }
    if (opcode == 0x67) { // jalr
        return (get_reg(f, rs1) + (vaddr_t)sext(insn >> 20, 12)) & ~1UL;
    }
    if (opcode == 0x63) { // Branches
        uint64_t imm = ((uint64_t)(insn >> 31) << 12) | ((insn >> 25) & 0x3f) << 5 | ((insn >> 8) & 0xf) << 1 |
                       ((insn >> 7) & 1) << 11;
        uint64_t a = get_reg(f, rs1);
        uint64_t b = get_reg(f, rs2);
        bool taken;
        switch ((insn >> 12) & 7) {
        case 0: taken = a == b; break;
        case 1: taken = a != b; break;
        case 4: taken = (int64_t)a < (int64_t)b; break;
        case 5: taken = (int64_t)a >= (int64_t)b; break;
        case 6: taken = a < b; break;
        case 7: taken = a >= b; break;
        default: taken = false; break;
        }
        return taken ? pc + (vaddr_t)sext(imm, 13) : pc + 4;
    }
    return pc + 4;
}

// Take out a single-step breakpoint that is still planted.
static void unplant(struct process *t, struct mm *mm)
{
    if (t->stepping) {
        mm_access(mm, t->step_addr, &t->step_insn, sizeof(t->step_insn), true);
        t->stepping = false;
    }
}

void arch_step_cancel(struct process *t, struct mm *mm)
{
    unplant(t, mm);
}

bool arch_step_hit(struct trap_frame *f)
{
    struct process *p = proc_current();
    if (!p->stepping || f->sepc != p->step_addr) {
        return false;
    }
    unplant(p, p->group->mm);
    return true;
}

int arch_step_prepare(struct process *t, struct mm *mm, const struct trap_frame *f)
{
    uint32_t insn = 0;
    if (mm_access(mm, f->sepc, &insn, 2, false) != 2 ||
        ((insn & 3) == 3 && mm_access(mm, f->sepc + 2, (uint8_t *)&insn + 2, 2, false) != 2)) {
        return -EIO;
    }
    vaddr_t next = next_pc(f, insn);
    uint16_t bp = C_EBREAK;
    if (mm_access(mm, next, &t->step_insn, 2, false) == 2 && mm_access(mm, next, &bp, 2, true) == 2) {
        t->step_addr = next;
        t->stepping = true;
    }
    return 0;
}

// ===== Register sets =====

size_t arch_regset_size(int type)
{
    return type == NT_PRSTATUS ? REGS_SIZE : type == NT_PRFPREG ? FPREGS_SIZE : 0;
}

void arch_regset_get(int type, const struct trap_frame *f, const uint64_t *fp, const void *vec, uint64_t *out)
{
    (void)vec;
    if (type == NT_PRFPREG) {
        memcpy(out, fp, FPREGS_SIZE);
        return;
    }
    const uint64_t *slots = (const uint64_t *)(const void *)f;
    out[0] = f->sepc;
    for (int i = 1; i < 32; i++) {
        out[i] = slots[reg_slot[i]];
    }
}

void arch_regset_set(int type, struct trap_frame *f, uint64_t *fp, void *vec, const uint64_t *in, size_t size)
{
    if (type == NT_PRFPREG) {
        memcpy(fp, in, size);
        return;
    }
    uint64_t all[32];
    arch_regset_get(type, f, fp, vec, all);
    memcpy(all, in, size);
    uint64_t *slots = (uint64_t *)(void *)f;
    f->sepc = all[0];
    for (int i = 1; i < 32; i++) {
        slots[reg_slot[i]] = all[i];
    }
}
