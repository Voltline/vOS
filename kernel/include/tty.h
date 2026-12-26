// FILE: kernel/include/tty.h
// Terminals: a line discipline with job control, shared by the serial console and
// pseudo-terminals

#pragma once

#include "smp.h"
#include "vfs.h"

#define TTY_IN_SIZE   8192U
#define TTY_LINE_SIZE 4096U
#define TTY_OUT_SIZE  8192U

// `lock` protects everything except `session` and `fg_pgid`, which change under the terminal
// list lock. It is taken in interrupt context and before the process table lock.
struct tty {
    struct spinlock lock;
    struct vnode node; // What programs open; for a pseudo-terminal, the slave
    struct linux_termios termios;
    struct linux_winsize winsize;
    int session; // Session this is the controlling terminal of, or 0
    int fg_pgid;

    uint16_t in_queue[TTY_IN_SIZE];
    size_t in_head, in_count, in_lines;
    uint8_t line[TTY_LINE_SIZE]; // Line being edited in canonical mode
    size_t line_len;
    bool literal; // The next character follows VLNEXT
    bool stopped; // Output suspended with VSTOP or TCOOFF

    // Pseudo-terminals
    bool is_pty;
    int index;                 // N in /dev/pts/N
    uint8_t out[TTY_OUT_SIZE]; // Output waiting for the master
    size_t out_head, out_count;
    int slaves;  // Open files of the slave
    bool opened; // The slave has been open before
    bool locked; // Until unlockpt()
    bool hungup; // The master is gone
};

extern const struct vnode_ops tty_ops;  // The console and slaves
extern const struct vnode_ops ctty_ops; // /dev/tty

void tty_init(void);
// The console UART (kernel/drivers/uart_*.c)
void uart_putc(char ch);
bool uart_rx_ready(void);
uint8_t uart_getc(void);
void uart_rx_irq(bool on);

void tty_handle_irq(void);
struct vnode *tty_console_node(void);
void tty_setup(struct tty *t, const struct vnode_ops *ops, uint32_t mode, uint64_t rdev);
bool tty_has_room(const struct tty *t);
void tty_poll_register(struct tty *t); // poll(): name the channels that wake a poller
void tty_input(struct tty *t, uint8_t ch); // `t->lock` held
int tty_do_ioctl(struct tty *t, bool master, unsigned long req, vaddr_t arg_va);
void tty_hangup(struct tty *t);
void tty_session_exit(int sid);
bool tty_of_session(int sid, uint64_t *rdev, int *fg_pgid);
size_t tty_name(const struct vnode *vn, char name[24]); // Path of a terminal, or 0

// kernel/drivers/pty.c
extern const struct vnode_ops ptmx_ops;
extern const struct vnode_ops pts_dir_ops;
struct tty *pty_find_session(int sid); // Terminal list lock held
void pty_unlist(struct tty *t);        // Terminal list lock held
void pty_list_lock(void);
void pty_list_unlock(void);
