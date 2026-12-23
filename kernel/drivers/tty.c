// FILE: kernel/drivers/tty.c
// Console TTY over the QEMU virt NS16550A UART

#include "tty.h"
#include "kernel.h"
#include "mm.h"
#include "plic.h"
#include "proc.h"
#include "syscall.h"

#define UART_REG(n)   (*(volatile uint8_t *)(MMIO_VA(0x10000000UL) + (n)))
#define UART_RBR      UART_REG(0)
#define UART_THR      UART_REG(0)
#define UART_IER      UART_REG(1)
#define UART_LSR      UART_REG(5)
#define UART_IER_RX   0x01U
#define UART_LSR_DR   0x01U
#define UART_LSR_THRE 0x20U

enum { VINTR = 0, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN, VSUSP = 10, VEOL, VWERASE = 14, VEOL2 = 16 };

// Input queue entries: a byte, optionally flagged as ending a canonical line.
#define IN_EOL 0x100U // Last byte of a line
#define IN_EOF 0x200U // End-of-file marker (no byte)

#define IN_SIZE   8192U
#define LINE_SIZE 4096U

static struct spinlock tty_lock = SPINLOCK_INIT("tty");
static struct spinlock out_lock = SPINLOCK_INIT("tty_out");
static uint16_t in_queue[IN_SIZE];
static size_t in_head, in_count, in_lines;
static uint8_t line[LINE_SIZE]; // Line being edited in canonical mode
static size_t line_len;
static int fg_pgid = 1;
static int session = 1;

static struct linux_termios termios = {
    .c_iflag = TERMIOS_ICRNL,
    .c_oflag = TERMIOS_OPOST | TERMIOS_ONLCR,
    .c_cflag = 0000017U | 0000060U | 0000200U, // B38400 | CS8 | CREAD
    .c_lflag = TERMIOS_ISIG | TERMIOS_ICANON | TERMIOS_ECHO | TERMIOS_ECHOE | TERMIOS_ECHOK |
               TERMIOS_ECHOCTL | TERMIOS_IEXTEN,
    .c_cc = {
        [VINTR] = 0x03, [VQUIT] = 0x1c, [VERASE] = 0x7f, [VKILL] = 0x15, [VEOF] = 0x04,
        [VTIME] = 0, [VMIN] = 1, [8] = 0x11, [9] = 0x13, [VSUSP] = 0x1a, [VWERASE] = 0x17,
    },
};
static struct linux_winsize winsize = {.ws_row = 24, .ws_col = 80};

// ===== Output =====

static void uart_putc(char ch)
{
    while (!(UART_LSR & UART_LSR_THRE)) {
    }
    UART_THR = (uint8_t)ch;
}

static void out_char(char ch)
{
    if (ch == '\n' && (termios.c_oflag & TERMIOS_OPOST) && (termios.c_oflag & TERMIOS_ONLCR)) {
        uart_putc('\r');
    }
    uart_putc(ch);
}

static void out_bytes(const char *s, size_t len)
{
    spin_lock(&out_lock);
    for (size_t i = 0; i < len; i++) {
        out_char(s[i]);
    }
    spin_unlock(&out_lock);
}

// ===== Input (interrupt context, tty_lock held) =====

static void echo(uint8_t ch)
{
    if (!(termios.c_lflag & TERMIOS_ECHO)) {
        if (ch == '\n' && (termios.c_lflag & TERMIOS_ECHONL) && (termios.c_lflag & TERMIOS_ICANON)) {
            out_bytes("\n", 1);
        }
        return;
    }
    if ((termios.c_lflag & TERMIOS_ECHOCTL) && ((ch < 0x20 && ch != '\n' && ch != '\t') || ch == 0x7f)) {
        char s[2] = {'^', (char)(ch ^ 0x40)};
        out_bytes(s, 2);
    } else {
        out_bytes((const char *)&ch, 1);
    }
}

static void enqueue(uint16_t entry)
{
    if (in_count < IN_SIZE) {
        in_queue[(in_head + in_count++) % IN_SIZE] = entry;
        in_lines += (entry & (IN_EOL | IN_EOF)) != 0;
    }
}

static uint16_t dequeue(void)
{
    uint16_t entry = in_queue[in_head];
    in_head = (in_head + 1) % IN_SIZE;
    in_count--;
    in_lines -= (entry & (IN_EOL | IN_EOF)) != 0;
    return entry;
}

static void finish_line(uint16_t last_flag)
{
    for (size_t i = 0; i < line_len; i++) {
        enqueue((uint16_t)(line[i] | (i + 1 == line_len ? last_flag : 0)));
    }
    line_len = 0;
}

static void erase_char(void)
{
    if (line_len == 0) {
        return;
    }
    // Remove a whole UTF-8 sequence.
    uint8_t ch;
    do {
        ch = line[--line_len];
    } while ((ch & 0xc0) == 0x80 && line_len > 0);
    if ((termios.c_lflag & TERMIOS_ECHO) && (termios.c_lflag & TERMIOS_ECHOE)) {
        bool wide = (termios.c_lflag & TERMIOS_ECHOCTL) && ch < 0x20 && ch != '\t';
        out_bytes("\b \b\b \b", wide ? 6 : 3);
    }
}

static bool is_cc(uint8_t ch, int index)
{
    return termios.c_cc[index] != 0 && ch == termios.c_cc[index];
}

static void flush_input(void)
{
    in_head = in_count = in_lines = line_len = 0;
}

static void input_char(uint8_t ch)
{
    if (ch == '\r') {
        if (termios.c_iflag & TERMIOS_IGNCR) {
            return;
        }
        if (termios.c_iflag & TERMIOS_ICRNL) {
            ch = '\n';
        }
    } else if (ch == '\n' && (termios.c_iflag & TERMIOS_INLCR)) {
        ch = '\r';
    }

    if (termios.c_lflag & TERMIOS_ISIG) {
        int sig = is_cc(ch, VINTR) ? SIGINT : is_cc(ch, VQUIT) ? SIGQUIT : is_cc(ch, VSUSP) ? SIGTSTP : 0;
        if (sig) {
            if (!(termios.c_lflag & TERMIOS_NOFLSH)) {
                flush_input();
            }
            echo(ch);
            proc_send_pgrp_signal(fg_pgid, sig);
            return;
        }
    }

    if (!(termios.c_lflag & TERMIOS_ICANON)) {
        echo(ch);
        enqueue(ch);
        return;
    }
    if (is_cc(ch, VERASE) || ch == '\b') {
        erase_char();
    } else if (is_cc(ch, VKILL)) {
        while (line_len > 0) {
            erase_char();
        }
    } else if (is_cc(ch, VWERASE) && (termios.c_lflag & TERMIOS_IEXTEN)) {
        while (line_len > 0 && line[line_len - 1] == ' ') {
            erase_char();
        }
        while (line_len > 0 && line[line_len - 1] != ' ') {
            erase_char();
        }
    } else if (is_cc(ch, VEOF)) {
        if (line_len > 0) {
            finish_line(IN_EOL);
        } else {
            enqueue(IN_EOF);
        }
    } else if (ch == '\n' || is_cc(ch, VEOL) || is_cc(ch, VEOL2)) {
        echo(ch);
        if (line_len < LINE_SIZE) {
            line[line_len++] = ch;
        }
        finish_line(IN_EOL);
    } else if (line_len < LINE_SIZE - 1) {
        echo(ch);
        line[line_len++] = ch;
    }
}

// Leave bytes in the UART while the queue may not have room for a full line; the emulator
// applies back-pressure, so pasted input is never dropped.
static bool has_room(void)
{
    return in_count + line_len + 1 < IN_SIZE;
}

static void drain_uart(void)
{
    bool any = false;
    while (has_room() && (UART_LSR & UART_LSR_DR)) {
        input_char(UART_RBR);
        any = true;
    }
    UART_IER = has_room() ? UART_IER_RX : 0;
    if (any) {
        proc_wakeup_io(&in_queue);
    }
}

void tty_handle_irq(void)
{
    spin_lock(&tty_lock);
    drain_uart();
    spin_unlock(&tty_lock);
}

void tty_init(void)
{
    plic_enable_irq(PLIC_IRQ_UART0);
    UART_IER = UART_IER_RX;
}

// ===== Job control =====

// Stop a background process group that touches its controlling terminal. Returns 0 if the
// caller may proceed.
static int check_foreground(int sig)
{
    struct proc_group *g = proc_current()->group;
    if (g->sid != session || g->pgid == fg_pgid) {
        return 0;
    }
    if (signal_blocked_or_ignored(sig)) {
        return sig == SIGTTIN ? -EIO : 0;
    }
    if (proc_pgrp_orphaned(g->pgid)) {
        return -EIO;
    }
    proc_send_pgrp_signal(g->pgid, sig);
    return -ERESTARTSYS;
}

// ===== File operations =====

static bool input_ready(void)
{
    return (termios.c_lflag & TERMIOS_ICANON) ? in_lines > 0 : in_count > 0;
}

static ssize_t tty_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)vn;
    (void)offset;
    if (len == 0) {
        return 0;
    }
    int err = check_foreground(SIGTTIN);
    if (err != 0) {
        return err;
    }

    uint8_t *out = (uint8_t *)buf;
    size_t n = 0;
    uint64_t deadline = 0;
    spin_lock(&tty_lock);
    while (!input_ready()) {
        bool canon = (termios.c_lflag & TERMIOS_ICANON) != 0;
        if (!canon && termios.c_cc[VMIN] == 0) {
            if (termios.c_cc[VTIME] == 0) {
                spin_unlock(&tty_lock);
                return 0;
            }
            if (deadline == 0) {
                deadline = monotonic_ns() + termios.c_cc[VTIME] * 100 * NSEC_PER_MSEC; // Tenths of a second
            }
        }
        if (flags & O_NONBLOCK) {
            spin_unlock(&tty_lock);
            return -EAGAIN;
        }
        err = proc_sleep(&in_queue, &tty_lock, deadline, true);
        if (err != 0) {
            spin_unlock(&tty_lock);
            return err == -ETIMEDOUT ? 0 : -ERESTARTSYS;
        }
    }

    bool canon = (termios.c_lflag & TERMIOS_ICANON) != 0;
    while (n < len && in_count > 0) {
        uint16_t entry = dequeue();
        if (entry & IN_EOF) {
            if (canon) {
                break;
            }
            continue;
        }
        out[n++] = (uint8_t)entry;
        if (canon && (entry & IN_EOL)) {
            break;
        }
    }
    drain_uart();
    spin_unlock(&tty_lock);
    return (ssize_t)n;
}

static ssize_t tty_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)vn;
    (void)offset;
    (void)flags;
    if (termios.c_lflag & TERMIOS_TOSTOP) {
        int err = check_foreground(SIGTTOU);
        if (err != 0) {
            return err;
        }
    }
    out_bytes((const char *)buf, len);
    return (ssize_t)len;
}

int tty_session(void)
{
    return session;
}

int tty_foreground(void)
{
    return fg_pgid;
}

static short tty_poll(struct vnode *vn, int flags, short events)
{
    (void)vn;
    (void)flags;
    spin_lock(&tty_lock);
    short revents = (short)(events & POLLOUT);
    if ((events & POLLIN) && input_ready()) {
        revents |= POLLIN;
    }
    spin_unlock(&tty_lock);
    return revents;
}

static void set_termios(const struct linux_termios *nt, bool flush)
{
    spin_lock(&tty_lock);
    if (flush) {
        flush_input();
    } else if ((termios.c_lflag & TERMIOS_ICANON) && !(nt->c_lflag & TERMIOS_ICANON)) {
        finish_line(0); // A partial line becomes readable immediately in raw mode
    } else if (!(termios.c_lflag & TERMIOS_ICANON) && (nt->c_lflag & TERMIOS_ICANON)) {
        // Re-frame type-ahead that arrived in raw mode so it can be read as lines.
        size_t pending = in_count;
        in_lines = 0;
        for (size_t i = 0; i < pending; i++) {
            uint16_t *entry = &in_queue[(in_head + i) % IN_SIZE];
            if ((*entry & 0xff) == '\n') {
                *entry |= IN_EOL;
            }
            in_lines += (*entry & (IN_EOL | IN_EOF)) != 0;
        }
        // Move an unterminated tail back into the line editor.
        size_t tail = 0;
        while (tail < in_count && tail < LINE_SIZE - 1 &&
               !(in_queue[(in_head + in_count - 1 - tail) % IN_SIZE] & (IN_EOL | IN_EOF))) {
            tail++;
        }
        for (size_t i = 0; i < tail; i++) {
            line[i] = (uint8_t)in_queue[(in_head + in_count - tail + i) % IN_SIZE];
        }
        in_count -= tail;
        line_len = tail;
    }
    termios = *nt;
    spin_unlock(&tty_lock);
    proc_wakeup_io(&in_queue);
}

static int tty_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg_va)
{
    (void)vn;
    paddr_t root_pt = proc_current()->root_pt;
    struct proc_group *g = proc_current()->group;
    int err;

    switch (req) {
    case TCGETS:
        return copy_to_user(root_pt, arg_va, &termios, sizeof(termios)) ? 0 : -EFAULT;
    case TCSETS:
    case TCSETSW:
    case TCSETSF: {
        struct linux_termios nt;
        if (!copy_from_user(root_pt, &nt, arg_va, sizeof(nt))) {
            return -EFAULT;
        }
        err = check_foreground(SIGTTOU);
        if (err == 0) {
            set_termios(&nt, req == TCSETSF);
        }
        return err;
    }
    case TCSBRK:
    case TCXONC:
        return 0; // Output is synchronous, so draining is a no-op
    case TCFLSH:
        if (arg_va != 1) { // TCOFLUSH discards output only
            spin_lock(&tty_lock);
            flush_input();
            spin_unlock(&tty_lock);
        }
        return 0;
    case TIOCGPGRP:
        if (g->sid != session) {
            return -ENOTTY;
        }
        return copy_to_user(root_pt, arg_va, &fg_pgid, sizeof(fg_pgid)) ? 0 : -EFAULT;
    case TIOCSPGRP: {
        int32_t pgid = 0;
        if (!copy_from_user(root_pt, &pgid, arg_va, sizeof(pgid))) {
            return -EFAULT;
        }
        if (g->sid != session) {
            return -ENOTTY;
        }
        if (pgid <= 0) {
            return -EINVAL;
        }
        err = check_foreground(SIGTTOU);
        if (err != 0) {
            return err;
        }
        if (!proc_pgrp_in_session(pgid, session)) {
            return -EPERM;
        }
        fg_pgid = pgid;
        return 0;
    }
    case TIOCGSID:
        return copy_to_user(root_pt, arg_va, &session, sizeof(session)) ? 0 : -EFAULT;
    case TIOCSCTTY:
        if (g->sid == session) {
            return 0;
        }
        if (g->sid != proc_current()->tgid) {
            return -EPERM;
        }
        session = g->sid;
        fg_pgid = g->pgid;
        return 0;
    case TIOCGWINSZ:
        return copy_to_user(root_pt, arg_va, &winsize, sizeof(winsize)) ? 0 : -EFAULT;
    case TIOCSWINSZ:
        if (!copy_from_user(root_pt, &winsize, arg_va, sizeof(winsize))) {
            return -EFAULT;
        }
        proc_send_pgrp_signal(fg_pgid, SIGWINCH);
        return 0;
    case FIONREAD: {
        int32_t avail = input_ready() ? (int32_t)in_count : 0;
        return copy_to_user(root_pt, arg_va, &avail, sizeof(avail)) ? 0 : -EFAULT;
    }
    default:
        return -ENOTTY;
    }
}

const struct vnode_ops tty_ops = {
    .read = tty_read,
    .write = tty_write,
    .poll = tty_poll,
    .ioctl = tty_ioctl,
};
