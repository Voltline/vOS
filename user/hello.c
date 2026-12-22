// FILE: user/hello.c
// First RV64 U-mode ELF64 program for vOS (uses Linux RISC-V syscall numbers)

#define SYS_write       64
#define SYS_exit        93
#define SYS_sched_yield 124
#define SYS_getpid      172

static inline long syscall3(long sysno, long a0, long a1, long a2)
{
    register long r_a0 __asm__("a0") = a0;
    register long r_a1 __asm__("a1") = a1;
    register long r_a2 __asm__("a2") = a2;
    register long r_a7 __asm__("a7") = sysno;
    __asm__ __volatile__(
        "ecall"
        : "+r"(r_a0)
        : "r"(r_a1), "r"(r_a2), "r"(r_a7)
        : "memory"
    );
    return r_a0;
}

static inline long syscall1(long sysno, long a0)
{
    return syscall3(sysno, a0, 0, 0);
}

static inline long syscall0(long sysno)
{
    return syscall3(sysno, 0, 0, 0);
}

static void write_str(const char *s)
{
    long len = 0;
    while (s[len]) {
        len++;
    }
    syscall3(SYS_write, 1, (long)s, len);
}

static void write_digit(long n)
{
    char c = (char)('0' + (n % 10));
    syscall3(SYS_write, 1, (long)&c, 1);
}

// Verify user .bss zero-initialization and per-process isolated writable memory.
static volatile long user_counter;

__attribute__((section(".text.start")))
void _start(void)
{
    long pid = syscall0(SYS_getpid);

    for (long i = 0; i < 3; i++) {
        user_counter++;
        write_str("[USER] pid=");
        write_digit(pid);
        write_str(" step=");
        write_digit(user_counter);
        write_str("\n");

        // Burn a short loop so timer interrupts also fire while running in U-mode.
        for (volatile long spin = 0; spin < 200000; spin++) {
        }
        syscall0(SYS_sched_yield);
    }

    // Return 0 if isolated user_counter reached 3 cleanly, else non-zero.
    syscall1(SYS_exit, user_counter == 3 ? 0 : 1);
    for (;;) {
    }
}
