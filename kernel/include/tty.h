// FILE: kernel/include/tty.h
// Console TTY: interrupt-driven UART input, line discipline, and job control

#pragma once

#include "vfs.h"

extern const struct vnode_ops tty_ops;

void tty_init(void);
void tty_handle_irq(void);
int tty_ioctl(struct file *f, unsigned long req, vaddr_t arg_va, paddr_t root_pt);
short tty_poll_events(short events);
int tty_session(void);
int tty_foreground(void);
