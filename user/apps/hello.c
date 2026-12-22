// FILE: user/hello.c
// Child ELF64 user process spawned via VFS (/bin/hello)

#include "vos_syscall.h"

static void write_digit(long n)
{
    char c = (char)('0' + (n % 10));
    sys_write(1, &c, 1);
}

static volatile long user_counter;

__attribute__((section(".text.start")))
void _start(void)
{
    long pid = sys_getpid();

    for (long i = 0; i < 3; i++) {
        user_counter++;
        write_str("[USER] pid=");
        write_digit(pid);
        write_str(" step=");
        write_digit(user_counter);
        write_str("\n");

        for (volatile long spin = 0; spin < 200000; spin++) {
        }
        sys_sched_yield();
    }

    sys_exit(user_counter == 3 ? 0 : 1);
}
