// FILE: kernel/drivers/tty.c
// Terminals: line discipline, job control, and the console on the platform UART

#include "tty.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"

enum {
    VINTR = 0, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN, VSTART = 8, VSTOP, VSUSP, VEOL,
    VREPRINT, VWERASE = 14, VLNEXT, VEOL2
};

// Input queue entries: a byte, optionally flagged as ending a canonical line.
#define IN_EOL 0x100U // Last byte of a line
#define IN_EOF 0x200U // End-of-file marker (no byte)

static struct tty console;
static struct spinlock uart_lock = SPINLOCK_INIT("uart");
static struct spinlock list_lock = SPINLOCK_INIT("tty_list");

static const struct linux_termios default_termios = {
    .c_iflag = TERMIOS_ICRNL | TERMIOS_IXON,
    .c_oflag = TERMIOS_OPOST | TERMIOS_ONLCR,
    .c_cflag = 0000017U | 0000060U | 0000200U, // B38400 | CS8 | CREAD
    .c_lflag = TERMIOS_ISIG | TERMIOS_ICANON | TERMIOS_ECHO | TERMIOS_ECHOE | TERMIOS_ECHOK |
               TERMIOS_ECHOCTL | TERMIOS_IEXTEN,
    .c_cc = {
        [VINTR] = 0x03, [VQUIT] = 0x1c, [VERASE] = 0x7f, [VKILL] = 0x15, [VEOF] = 0x04,
        [VTIME] = 0, [VMIN] = 1, [VSTART] = 0x11, [VSTOP] = 0x13, [VSUSP] = 0x1a,
        [VREPRINT] = 0x12, [VWERASE] = 0x17, [VLNEXT] = 0x16,
    },
};

void tty_setup(struct tty *t, const struct vnode_ops *ops, uint32_t mode, uint64_t rdev)
{
    spin_init(&t->lock, "tty");
    t->termios = default_termios;
    vnode_init(&t->node, S_IFCHR | mode);
    t->node.ops = ops;
    t->node.rdev = rdev;
    t->node.nlink = 1;
    t->node.priv = t;
}

static struct tty *tty_of(const struct vnode *vn)
{
    return (struct tty *)vn->priv;
}

// Called once, when /dev is created.
struct vnode *tty_console_node(void)
{
    tty_setup(&console, &tty_ops, 0600, 5UL << 8 | 1UL);
    console.winsize = (struct linux_winsize){.ws_row = 24, .ws_col = 80};
    return &console.node;
}

// ===== Output =====

static void put_raw(struct tty *t, char ch)
{
    if (!t->is_pty) {
        uart_putc(ch);
    } else if (t->out_count < TTY_OUT_SIZE) {
        t->out[(t->out_head + t->out_count++) % TTY_OUT_SIZE] = (uint8_t)ch;
    }
}

// For a pseudo-terminal, `t->lock` is held and output beyond its buffer is lost, so programs
// wait for room first; only echo may be dropped.
static void out_bytes(struct tty *t, const char *s, size_t len)
{
    uint32_t mode = t->termios.c_oflag;
    if (!t->is_pty) {
        spin_lock(&uart_lock);
    } else if (!(mode & TERMIOS_OPOST)) {
        size_t avail = TTY_OUT_SIZE - t->out_count;
        size_t n = len < avail ? len : avail;
        size_t pos = (t->out_head + t->out_count) % TTY_OUT_SIZE;
        size_t first = TTY_OUT_SIZE - pos;
        if (first > n) {
            first = n;
        }
        memcpy(t->out + pos, s, first);
        if (n > first) {
            memcpy(t->out, s + first, n - first);
        }
        t->out_count += n;
        return;
    }
    for (size_t i = 0; i < len; i++) {
        char ch = s[i];
        if (mode & TERMIOS_OPOST) {
            if (ch == '\n' && (mode & TERMIOS_ONLCR)) {
                put_raw(t, '\r');
            } else if (ch == '\r' && (mode & TERMIOS_OCRNL)) {
                ch = '\n';
            }
        }
        put_raw(t, ch);
    }
    if (!t->is_pty) {
        spin_unlock(&uart_lock);
    }
}

// ===== Input (`t->lock` held; the console calls this from its interrupt) =====

static void echo(struct tty *t, uint8_t ch)
{
    if (!(t->termios.c_lflag & TERMIOS_ECHO)) {
        if (ch == '\n' && (t->termios.c_lflag & TERMIOS_ECHONL) && (t->termios.c_lflag & TERMIOS_ICANON)) {
            out_bytes(t, "\n", 1);
        }
        return;
    }
    if ((t->termios.c_lflag & TERMIOS_ECHOCTL) && ((ch < 0x20 && ch != '\n' && ch != '\t') || ch == 0x7f)) {
        char s[2] = {'^', (char)(ch ^ 0x40)};
        out_bytes(t, s, 2);
    } else {
        out_bytes(t, (const char *)&ch, 1);
    }
}

static void enqueue(struct tty *t, uint16_t entry)
{
    if (t->in_count < TTY_IN_SIZE) {
        t->in_queue[(t->in_head + t->in_count++) % TTY_IN_SIZE] = entry;
        t->in_lines += (entry & (IN_EOL | IN_EOF)) != 0;
    }
}

static uint16_t dequeue(struct tty *t)
{
    uint16_t entry = t->in_queue[t->in_head];
    t->in_head = (t->in_head + 1) % TTY_IN_SIZE;
    t->in_count--;
    t->in_lines -= (entry & (IN_EOL | IN_EOF)) != 0;
    return entry;
}

static void finish_line(struct tty *t, uint16_t last_flag)
{
    for (size_t i = 0; i < t->line_len; i++) {
        enqueue(t, (uint16_t)(t->line[i] | (i + 1 == t->line_len ? last_flag : 0)));
    }
    t->line_len = 0;
}

static void erase_char(struct tty *t)
{
    if (t->line_len == 0) {
        return;
    }
    // Remove a whole UTF-8 sequence.
    uint8_t ch;
    do {
        ch = t->line[--t->line_len];
    } while ((ch & 0xc0) == 0x80 && t->line_len > 0);
    if ((t->termios.c_lflag & TERMIOS_ECHO) && (t->termios.c_lflag & TERMIOS_ECHOE)) {
        bool wide = (t->termios.c_lflag & TERMIOS_ECHOCTL) && ch < 0x20 && ch != '\t';
        out_bytes(t, "\b \b\b \b", wide ? 6 : 3);
    }
}

static bool is_cc(struct tty *t, uint8_t ch, int index)
{
    return t->termios.c_cc[index] != 0 && ch == t->termios.c_cc[index];
}

static void flush_input(struct tty *t)
{
    t->in_head = t->in_count = t->in_lines = t->line_len = 0;
}

static void append(struct tty *t, uint8_t ch)
{
    if (t->line_len < TTY_LINE_SIZE - 1) {
        echo(t, ch);
        t->line[t->line_len++] = ch;
    }
}

static void resume_output(struct tty *t)
{
    t->stopped = false;
    proc_wakeup_io(&t->out_count);
}

void tty_input(struct tty *t, uint8_t ch)
{
    const uint32_t iflag = t->termios.c_iflag;
    const uint32_t lflag = t->termios.c_lflag;
    if (iflag & TERMIOS_ISTRIP) {
        ch &= 0x7f;
    }
    if (t->literal) {
        t->literal = false;
        append(t, ch);
        return;
    }
    if (iflag & TERMIOS_IXON) {
        if (is_cc(t, ch, VSTOP) && !(t->stopped && t->termios.c_cc[VSTOP] == t->termios.c_cc[VSTART])) {
            t->stopped = true;
            return;
        }
        if (is_cc(t, ch, VSTART) || (t->stopped && (iflag & TERMIOS_IXANY))) {
            resume_output(t);
        }
        if (is_cc(t, ch, VSTART)) {
            return;
        }
    }
    if (ch == '\r') {
        if (iflag & TERMIOS_IGNCR) {
            return;
        }
        if (iflag & TERMIOS_ICRNL) {
            ch = '\n';
        }
    } else if (ch == '\n' && (iflag & TERMIOS_INLCR)) {
        ch = '\r';
    }

    if (lflag & TERMIOS_ISIG) {
        int sig = is_cc(t, ch, VINTR) ? SIGINT : is_cc(t, ch, VQUIT) ? SIGQUIT : is_cc(t, ch, VSUSP) ? SIGTSTP : 0;
        if (sig) {
            if (!(lflag & TERMIOS_NOFLSH)) {
                flush_input(t);
                t->out_count = 0;
            }
            resume_output(t);
            echo(t, ch);
            proc_send_pgrp_signal(t->fg_pgid, sig);
            return;
        }
    }

    if (!(lflag & TERMIOS_ICANON)) {
        echo(t, ch);
        enqueue(t, ch);
        return;
    }
    if (is_cc(t, ch, VERASE) || ch == '\b') {
        erase_char(t);
    } else if (is_cc(t, ch, VKILL)) {
        while (t->line_len > 0) {
            erase_char(t);
        }
        if ((lflag & TERMIOS_ECHOK) && !(lflag & TERMIOS_ECHOE)) {
            echo(t, '\n');
        }
    } else if (is_cc(t, ch, VWERASE) && (lflag & TERMIOS_IEXTEN)) {
        while (t->line_len > 0 && t->line[t->line_len - 1] == ' ') {
            erase_char(t);
        }
        while (t->line_len > 0 && t->line[t->line_len - 1] != ' ') {
            erase_char(t);
        }
    } else if (is_cc(t, ch, VLNEXT) && (lflag & TERMIOS_IEXTEN)) {
        t->literal = true;
    } else if (is_cc(t, ch, VREPRINT) && (lflag & TERMIOS_IEXTEN)) {
        echo(t, ch);
        echo(t, '\n');
        for (size_t i = 0; i < t->line_len; i++) {
            echo(t, t->line[i]);
        }
    } else if (is_cc(t, ch, VEOF)) {
        if (t->line_len > 0) {
            finish_line(t, IN_EOL);
        } else {
            enqueue(t, IN_EOF);
        }
    } else if (ch == '\n' || is_cc(t, ch, VEOL) || is_cc(t, ch, VEOL2)) {
        echo(t, ch);
        t->line[t->line_len++] = ch; // append() leaves room for it
        finish_line(t, IN_EOL);
    } else {
        append(t, ch);
    }
}

// Leave input where it comes from while the queue may not have room for a full line. The
// emulator applies back-pressure, so pasted text is never dropped.
bool tty_has_room(const struct tty *t)
{
    return t->in_count + t->line_len + 1 < TTY_IN_SIZE;
}

static void drain_uart(void)
{
    bool any = false;
    while (tty_has_room(&console) && uart_rx_ready()) {
        tty_input(&console, uart_getc());
        any = true;
    }
    uart_rx_irq(tty_has_room(&console));
    if (any) {
        proc_wakeup_io(&console.in_queue);
    }
}

// The program has taken input, so more can be accepted.
static void refill_input(struct tty *t)
{
    if (t->is_pty) {
        proc_wakeup_io(&t->in_count); // The master may be waiting for room
    } else {
        drain_uart();
    }
}

void tty_handle_irq(void)
{
    spin_lock(&console.lock);
    drain_uart();
    spin_unlock(&console.lock);
}

void tty_init(void)
{
    arch_irq_enable_line(IRQ_UART0);
    uart_rx_irq(true);
}

// ===== Sessions and job control =====

void pty_list_lock(void)
{
    spin_lock(&list_lock);
}

void pty_list_unlock(void)
{
    spin_unlock(&list_lock);
}

static struct tty *find_session_locked(int sid)
{
    if (sid <= 0) {
        return NULL;
    }
    return console.session == sid ? &console : pty_find_session(sid);
}

// Whether `t` is the controlling terminal of processes in `g`
static bool is_ctty(const struct tty *t, const struct proc_group *g)
{
    return t->session != 0 && t->session == g->sid && !g->no_ctty;
}

bool tty_of_session(int sid, uint64_t *rdev, int *fg_pgid)
{
    spin_lock(&list_lock);
    const struct tty *t = find_session_locked(sid);
    if (t) {
        *rdev = t->node.rdev;
        *fg_pgid = t->fg_pgid;
    }
    spin_unlock(&list_lock);
    return t != NULL;
}

// Make `t` the controlling terminal of the calling session leader. `steal` takes it away from
// another session.
static int acquire_ctty(struct tty *t, bool steal)
{
    struct process *p = proc_current();
    if (!p || !p->group || p->group->sid != p->tgid) {
        return -EPERM;
    }
    int err = 0;
    spin_lock(&list_lock);
    const struct tty *current = find_session_locked(p->group->sid);
    if (current) {
        err = current == t ? 0 : -EPERM;
    } else if (t->session != 0 && !steal) {
        err = -EPERM;
    } else {
        t->session = p->group->sid;
        t->fg_pgid = p->group->pgid;
    }
    spin_unlock(&list_lock);
    return err;
}

// The session leader has exited or given up its terminal.
void tty_session_exit(int sid)
{
    int pgid = 0;
    spin_lock(&list_lock);
    struct tty *t = find_session_locked(sid);
    if (t) {
        pgid = t->fg_pgid;
        t->session = t->fg_pgid = 0;
    }
    spin_unlock(&list_lock);
    if (t) {
        proc_signal_hangup(0, pgid);
    }
}

// The master of a pseudo-terminal has been closed.
void tty_hangup(struct tty *t)
{
    spin_lock(&list_lock);
    int sid = t->session;
    int pgid = t->fg_pgid;
    t->session = t->fg_pgid = 0;
    pty_unlist(t);
    spin_unlock(&list_lock);

    spin_lock(&t->lock);
    t->hungup = true;
    t->in_head = t->in_count = t->in_lines = t->line_len = 0;
    proc_wakeup_io(&t->in_queue);
    proc_wakeup_io(&t->out_count);
    spin_unlock(&t->lock);
    if (sid) {
        proc_signal_hangup(sid, pgid);
    }
}

// Stop a background process group that touches its controlling terminal. Returns 0 if the
// caller may proceed.
static int check_foreground(const struct tty *t, int sig)
{
    struct proc_group *g = proc_current()->group;
    if (!is_ctty(t, g) || g->pgid == t->fg_pgid) {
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

static int tty_open(struct vnode **vn, int flags)
{
    struct tty *t = tty_of(*vn);
    int err = 0;
    spin_lock(&t->lock);
    if (t->is_pty && (t->hungup || t->locked)) {
        err = -EIO;
    } else {
        t->slaves++;
        t->opened = true;
    }
    spin_unlock(&t->lock);
    if (err == 0 && !(flags & O_NOCTTY)) {
        acquire_ctty(t, false); // Only a session leader without a terminal succeeds
    }
    return err;
}

static void tty_close(struct vnode *vn)
{
    struct tty *t = tty_of(vn);
    spin_lock(&t->lock);
    if (--t->slaves == 0 && t->is_pty) {
        proc_wakeup_io(&t->out); // The master reads end-of-file
    }
    spin_unlock(&t->lock);
}

// Opening /dev/tty opens the controlling terminal itself.
static int ctty_open(struct vnode **vn, int flags)
{
    struct process *p = proc_current();
    spin_lock(&list_lock);
    struct tty *t = p && p->group && !p->group->no_ctty ? find_session_locked(p->group->sid) : NULL;
    struct vnode *node = t ? vnode_get(&t->node) : NULL;
    spin_unlock(&list_lock);
    if (!node) {
        return -ENXIO;
    }
    int err = tty_open(&node, flags | O_NOCTTY);
    if (err != 0) {
        vnode_put(node);
        return err;
    }
    vnode_put(*vn);
    *vn = node;
    return 0;
}

// Bytes a read() in non-canonical mode waits for
static size_t min_bytes(const struct tty *t)
{
    return t->termios.c_cc[VMIN] ? t->termios.c_cc[VMIN] : 1;
}

static ssize_t tty_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)offset;
    struct tty *t = tty_of(vn);
    if (len == 0) {
        return 0;
    }
    int err = check_foreground(t, SIGTTIN);
    if (err != 0) {
        return err;
    }

    uint8_t *out = (uint8_t *)buf;
    size_t n = 0;
    uint64_t deadline = 0;
    size_t seen = 0;
    spin_lock(&t->lock);
    while (!t->hungup) {
        const uint8_t *cc = t->termios.c_cc;
        if (t->termios.c_lflag & TERMIOS_ICANON) {
            if (t->in_lines > 0) {
                break;
            }
            deadline = 0;
        } else {
            size_t want = min_bytes(t);
            if (t->in_count >= (want < len ? want : len)) {
                break;
            }
            if (cc[VMIN] == 0 && cc[VTIME] == 0) {
                spin_unlock(&t->lock);
                return 0;
            }
            // VTIME counts from the start of the read without VMIN, else from the last byte.
            if (cc[VTIME] == 0) {
                deadline = 0;
            } else if (cc[VMIN] == 0 ? deadline == 0 : t->in_count > seen) {
                deadline = monotonic_ns() + cc[VTIME] * 100 * NSEC_PER_MSEC; // Tenths of a second
            }
            seen = t->in_count;
        }
        if (flags & O_NONBLOCK) {
            if (t->in_count > 0 && !(t->termios.c_lflag & TERMIOS_ICANON)) {
                break;
            }
            spin_unlock(&t->lock);
            return -EAGAIN;
        }
        err = proc_sleep(&t->in_queue, &t->lock, deadline, true);
        if (err != 0) {
            bool raw = !(t->termios.c_lflag & TERMIOS_ICANON);
            if (raw && t->in_count > 0) {
                break; // Return what has arrived
            }
            spin_unlock(&t->lock);
            return err == -ETIMEDOUT ? 0 : -ERESTARTSYS;
        }
    }

    bool canon = (t->termios.c_lflag & TERMIOS_ICANON) != 0;
    while (n < len && t->in_count > 0) {
        uint16_t entry = dequeue(t);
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
    refill_input(t);
    spin_unlock(&t->lock);
    return (ssize_t)n;
}

static ssize_t tty_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)offset;
    struct tty *t = tty_of(vn);
    const char *s = (const char *)buf;
    if (t->termios.c_lflag & TERMIOS_TOSTOP) {
        int err = check_foreground(t, SIGTTOU);
        if (err != 0) {
            return err;
        }
    }
    size_t n = 0;
    int err = 0;
    spin_lock(&t->lock);
    while (n < len) {
        if (t->hungup) {
            err = -EIO;
            break;
        }
        // Only halve the available space when OPOST + ONLCR can expand '\n' to "\r\n".
        uint32_t oflag = t->termios.c_oflag;
        bool expand_nl = (oflag & (TERMIOS_OPOST | TERMIOS_ONLCR)) == (TERMIOS_OPOST | TERMIOS_ONLCR);
        size_t avail = TTY_OUT_SIZE - t->out_count;
        size_t room = t->is_pty ? (expand_nl ? avail / 2 : avail) : len;
        if (room == 0 || t->stopped) {
            if (t->is_pty && n > 0) {
                proc_wakeup_io(&t->out);
            }
            err = flags & O_NONBLOCK ? -EAGAIN : proc_sleep(&t->out_count, &t->lock, 0, true);
            if (err != 0) {
                err = err == -EINTR ? -ERESTARTSYS : err;
                break;
            }
            continue;
        }
        size_t chunk = room < len - n ? room : len - n;
        if (t->is_pty) {
            out_bytes(t, s + n, chunk);
        } else {
            spin_unlock(&t->lock); // The UART is slow; keep accepting input meanwhile
            out_bytes(t, s + n, chunk);
            spin_lock(&t->lock);
        }
        n += chunk;
    }
    if (t->is_pty && n > 0) {
        proc_wakeup_io(&t->out);
    }
    spin_unlock(&t->lock);
    return n > 0 ? (ssize_t)n : err;
}

static bool input_ready(const struct tty *t)
{
    if (t->termios.c_lflag & TERMIOS_ICANON) {
        return t->in_lines > 0;
    }
    return t->in_count >= (t->termios.c_cc[VTIME] ? 1 : min_bytes(t));
}

// Every channel that a change of a tty's readiness wakes
void tty_poll_register(struct tty *t)
{
    poll_register(&t->in_queue);
    poll_register(&t->out_count);
    poll_register(&t->in_count);
    poll_register(&t->out);
}

static short tty_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct tty *t = tty_of(vn);
    short revents = 0;
    tty_poll_register(t);
    spin_lock(&t->lock);
    if (t->hungup) {
        revents = (short)((events & (POLLIN | POLLOUT)) | POLLHUP | POLLERR);
    } else {
        if (input_ready(t)) {
            revents |= (short)(events & POLLIN);
        }
        if (!t->stopped && (!t->is_pty || t->out_count + 1 < TTY_OUT_SIZE)) {
            revents |= (short)(events & POLLOUT);
        }
    }
    spin_unlock(&t->lock);
    return revents;
}

static void set_termios(struct tty *t, const struct linux_termios *nt, bool flush)
{
    spin_lock(&t->lock);
    bool was_canon = (t->termios.c_lflag & TERMIOS_ICANON) != 0;
    bool canon = (nt->c_lflag & TERMIOS_ICANON) != 0;
    if (flush) {
        flush_input(t);
    } else if (was_canon && !canon) {
        finish_line(t, 0); // A partial line becomes readable immediately in raw mode
    } else if (!was_canon && canon) {
        // Re-frame type-ahead that arrived in raw mode so it can be read as lines.
        size_t pending = t->in_count;
        t->in_lines = 0;
        for (size_t i = 0; i < pending; i++) {
            uint16_t *entry = &t->in_queue[(t->in_head + i) % TTY_IN_SIZE];
            if ((*entry & 0xff) == '\n') {
                *entry |= IN_EOL;
            }
            t->in_lines += (*entry & (IN_EOL | IN_EOF)) != 0;
        }
        // Move an unterminated tail back into the line editor.
        size_t tail = 0;
        while (tail < t->in_count && tail < TTY_LINE_SIZE - 1 &&
               !(t->in_queue[(t->in_head + t->in_count - 1 - tail) % TTY_IN_SIZE] & (IN_EOL | IN_EOF))) {
            tail++;
        }
        for (size_t i = 0; i < tail; i++) {
            t->line[i] = (uint8_t)t->in_queue[(t->in_head + t->in_count - tail + i) % TTY_IN_SIZE];
        }
        t->in_count -= tail;
        t->line_len = tail;
    }
    t->termios = *nt;
    t->literal = false;
    if (!(nt->c_iflag & TERMIOS_IXON) && t->stopped) {
        resume_output(t);
    }
    spin_unlock(&t->lock);
    proc_wakeup_io(&t->in_queue);
}

static int set_foreground(struct tty *t, bool master, int pgid)
{
    struct proc_group *g = proc_current()->group;
    if (master || !is_ctty(t, g)) {
        return -ENOTTY;
    }
    if (pgid <= 0) {
        return -EINVAL;
    }
    int err = check_foreground(t, SIGTTOU);
    if (err != 0) {
        return err;
    }
    if (!proc_pgrp_in_session(pgid, g->sid)) {
        return -EPERM;
    }
    spin_lock(&list_lock);
    if (t->session == g->sid) {
        t->fg_pgid = pgid;
    } else {
        err = -ENOTTY;
    }
    spin_unlock(&list_lock);
    return err;
}

static int set_winsize(struct tty *t, const struct linux_winsize *ws)
{
    spin_lock(&t->lock);
    bool changed = t->winsize.ws_row != ws->ws_row || t->winsize.ws_col != ws->ws_col;
    t->winsize = *ws;
    spin_unlock(&t->lock);
    if (changed) {
        proc_send_pgrp_signal(t->fg_pgid, SIGWINCH);
    }
    return 0;
}

int tty_do_ioctl(struct tty *t, bool master, unsigned long req, vaddr_t arg_va)
{
    const struct process *p = proc_current();
    int32_t value = 0;
    int err = 0;
    if (t->hungup) {
        return -EIO;
    }

    switch (req) {
    case TCGETS:
        return copy_to_user(p->root_pt, arg_va, &t->termios, sizeof(t->termios)) ? 0 : -EFAULT;
    case TCSETS:
    case TCSETSW:
    case TCSETSF: {
        struct linux_termios nt;
        if (!copy_from_user(p->root_pt, &nt, arg_va, sizeof(nt))) {
            return -EFAULT;
        }
        err = master ? 0 : check_foreground(t, SIGTTOU);
        if (err == 0) {
            set_termios(t, &nt, req == TCSETSF);
        }
        return err;
    }
    case TCSBRK:
        return 0; // Output does not wait in the kernel, so draining is a no-op
    case TCXONC:
        if (arg_va > 3) {
            return -EINVAL;
        }
        spin_lock(&t->lock);
        if (arg_va == 0) { // TCOOFF
            t->stopped = true;
        } else if (arg_va == 1) { // TCOON
            resume_output(t);
        } else { // TCIOFF, TCION
            out_bytes(t, (const char *)&t->termios.c_cc[arg_va == 2 ? VSTOP : VSTART], 1);
        }
        spin_unlock(&t->lock);
        return 0;
    case TCFLSH:
        if (arg_va > 2) {
            return -EINVAL;
        }
        spin_lock(&t->lock);
        if (arg_va != 1) { // Not TCOFLUSH
            flush_input(t);
            refill_input(t);
        }
        if (arg_va != 0) { // Not TCIFLUSH
            t->out_count = 0;
            proc_wakeup_io(&t->out_count);
        }
        spin_unlock(&t->lock);
        return 0;
    case TIOCGPGRP:
        if (!master && !is_ctty(t, p->group)) {
            return -ENOTTY;
        }
        value = t->fg_pgid;
        break;
    case TIOCSPGRP:
        if (!copy_from_user(p->root_pt, &value, arg_va, sizeof(value))) {
            return -EFAULT;
        }
        return set_foreground(t, master, value);
    case TIOCGSID:
        if (t->session == 0 || (!master && !is_ctty(t, p->group))) {
            return -ENOTTY;
        }
        value = t->session;
        break;
    case TIOCSCTTY:
        return master ? -EIO : acquire_ctty(t, arg_va == 1 && p->group->euid == 0);
    case TIOCNOTTY:
        if (master || !is_ctty(t, p->group)) {
            return -ENOTTY;
        }
        if (p->group->sid == p->tgid) {
            tty_session_exit(p->group->sid); // The leader takes the terminal from the whole session
        } else {
            p->group->no_ctty = true; // Only this process lets go of it
        }
        return 0;
    case TIOCGWINSZ:
        return copy_to_user(p->root_pt, arg_va, &t->winsize, sizeof(t->winsize)) ? 0 : -EFAULT;
    case TIOCSWINSZ: {
        struct linux_winsize ws;
        return copy_from_user(p->root_pt, &ws, arg_va, sizeof(ws)) ? set_winsize(t, &ws) : -EFAULT;
    }
    case FIONREAD:
        value = (int32_t)(master ? t->out_count : input_ready(t) ? t->in_count : 0);
        break;
    case TIOCOUTQ:
        value = (int32_t)(master ? 0 : t->out_count);
        break;
    default:
        return -ENOTTY;
    }
    return copy_to_user(p->root_pt, arg_va, &value, sizeof(value)) ? 0 : -EFAULT;
}

static int tty_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg_va)
{
    return tty_do_ioctl(tty_of(vn), false, req, arg_va);
}

static void tty_release(struct vnode *vn)
{
    if (tty_of(vn)->is_pty) {
        kfree(tty_of(vn));
    }
}

const struct vnode_ops tty_ops = {
    .open = tty_open,
    .close = tty_close,
    .read = tty_read,
    .write = tty_write,
    .poll = tty_poll,
    .ioctl = tty_ioctl,
    .release = tty_release,
};

const struct vnode_ops ctty_ops = {.open = ctty_open};

size_t tty_name(const struct vnode *vn, char name[24])
{
    if (vn->ops != &tty_ops) {
        return 0;
    }
    const struct tty *t = tty_of(vn);
    size_t n = t->is_pty ? 9 : 12;
    memcpy(name, t->is_pty ? "/dev/pts/" : "/dev/console", n);
    if (t->is_pty && t->index >= 100) {
        name[n++] = (char)('0' + t->index / 100);
    }
    if (t->is_pty && t->index >= 10) {
        name[n++] = (char)('0' + t->index / 10 % 10);
    }
    if (t->is_pty) {
        name[n++] = (char)('0' + t->index % 10);
    }
    return n;
}
