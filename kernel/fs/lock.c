// FILE: kernel/fs/lock.c
// Advisory file locks: POSIX record locks, open-file-description locks, and flock()

#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "vfs.h"

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

struct file_lock {
    struct file_lock *next;
    const void *owner; // proc_group for POSIX locks, struct file otherwise
    bool whole_file;   // flock() locks do not interact with fcntl() ones
    int type;          // F_RDLCK or F_WRLCK
    int pid;           // -1 for locks not owned by a process
    uint64_t start;
    uint64_t end;      // Inclusive
};

static struct spinlock locks_lock = SPINLOCK_INIT("file_locks");

// POSIX lock owners waiting in F_SETLKW, so that a wait that would close a cycle fails with
// EDEADLK instead of sleeping forever. Each entry lives on its waiter's stack.
struct lock_waiter {
    struct lock_waiter *next;
    struct vnode *vn;
    const struct file_lock *want;
};
static struct lock_waiter *waiters = NULL;
#define DEADLOCK_DEPTH 10 // As in Linux: longer chains are not followed

static struct file_lock *find_conflict(struct vnode *vn, const struct file_lock *want)
{
    for (struct file_lock *l = vn->locks; l; l = l->next) {
        if (l->owner != want->owner && l->whole_file == want->whole_file &&
            l->start <= want->end && want->start <= l->end &&
            (l->type == F_WRLCK || want->type == F_WRLCK)) {
            return l;
        }
    }
    return NULL;
}

static void insert(struct vnode *vn, const struct file_lock *tmpl, uint64_t start, uint64_t end, int type)
{
    struct file_lock *l = (struct file_lock *)kmalloc(sizeof(*l));
    *l = *tmpl;
    l->start = start;
    l->end = end;
    l->type = type;
    l->next = vn->locks;
    vn->locks = l;
}

// Replace whatever the owner holds in the range with `want` (or nothing for F_UNLCK).
static void apply(struct vnode *vn, const struct file_lock *want)
{
    struct file_lock **pp = &vn->locks;
    struct file_lock *removed = NULL;
    while (*pp) {
        struct file_lock *l = *pp;
        if (l->owner == want->owner && l->whole_file == want->whole_file &&
            l->start <= want->end && want->start <= l->end) {
            *pp = l->next;
            l->next = removed;
            removed = l;
        } else {
            pp = &l->next;
        }
    }
    while (removed) {
        struct file_lock *l = removed;
        removed = l->next;
        if (l->start < want->start) {
            insert(vn, l, l->start, want->start - 1, l->type);
        }
        if (l->end > want->end) {
            insert(vn, l, want->end + 1, l->end, l->type);
        }
        kfree(l);
    }
    if (want->type != F_UNLCK) {
        insert(vn, want, want->start, want->end, want->type);
    }
    proc_wakeup(&locks_lock);
}

static bool is_posix(const struct file_lock *l)
{
    return !l->whole_file && l->pid != -1;
}

// Would `want`, blocked by `l`, wait for itself? Follows the owners of the blocking locks through
// what they are waiting for. Only POSIX locks take part, as in Linux.
static bool would_deadlock(const struct file_lock *want, const struct file_lock *l)
{
    for (int depth = 0; l && is_posix(l) && depth < DEADLOCK_DEPTH; depth++) {
        if (l->owner == want->owner) {
            return true;
        }
        const struct lock_waiter *w = waiters;
        while (w && w->want->owner != l->owner) {
            w = w->next;
        }
        if (!w) {
            return false;
        }
        l = find_conflict(w->vn, w->want);
    }
    return false;
}

static long acquire(struct vnode *vn, const struct file_lock *want, bool wait)
{
    long ret = 0;
    struct lock_waiter self = {.vn = vn, .want = want};
    spin_lock(&locks_lock);
    const struct file_lock *l;
    while (want->type != F_UNLCK && (l = find_conflict(vn, want))) {
        if (!wait) {
            ret = -EAGAIN;
            break;
        }
        if (is_posix(want) && would_deadlock(want, l)) {
            ret = -EDEADLK;
            break;
        }
        self.next = waiters;
        waiters = &self;
        int err = proc_sleep(&locks_lock, &locks_lock, 0, true);
        for (struct lock_waiter **pp = &waiters; *pp; pp = &(*pp)->next) {
            if (*pp == &self) {
                *pp = self.next;
                break;
            }
        }
        if (err != 0) {
            ret = -ERESTARTSYS;
            break;
        }
    }
    if (ret == 0) {
        apply(vn, want);
    }
    spin_unlock(&locks_lock);
    return ret;
}

long lock_fcntl(struct file *f, struct linux_flock *fl, bool ofd, bool get, bool wait)
{
    struct process *p = proc_current();
    if (fl->l_type < F_RDLCK || fl->l_type > F_UNLCK || (get && fl->l_type == F_UNLCK) ||
        (ofd && fl->l_pid != 0)) {
        return -EINVAL;
    }
    int acc = f->flags & O_ACCMODE;
    if (!get && ((fl->l_type == F_RDLCK && acc == O_WRONLY) || (fl->l_type == F_WRLCK && acc == O_RDONLY))) {
        return -EBADF;
    }
    int64_t base = fl->l_whence == SEEK_SET ? 0 : fl->l_whence == SEEK_CUR ? (int64_t)f->offset
                 : fl->l_whence == SEEK_END ? (int64_t)f->vnode->size : -1;
    if (base < 0) {
        return -EINVAL;
    }
    int64_t start = base + fl->l_start;
    if (fl->l_len < 0) {
        start += fl->l_len;
    }
    if (start < 0) {
        return -EINVAL;
    }
    uint64_t len = (uint64_t)(fl->l_len < 0 ? -fl->l_len : fl->l_len);
    struct file_lock want = {
        .owner = ofd ? (const void *)f : (const void *)p->group,
        .type = fl->l_type,
        .pid = ofd ? -1 : p->tgid,
        .start = (uint64_t)start,
        .end = len == 0 ? ~0UL : (uint64_t)start + len - 1,
    };
    if (!get) {
        return acquire(f->vnode, &want, wait);
    }
    spin_lock(&locks_lock);
    const struct file_lock *l = find_conflict(f->vnode, &want);
    if (l) {
        *fl = (struct linux_flock){
            .l_type = (int16_t)l->type,
            .l_whence = SEEK_SET,
            .l_start = (int64_t)l->start,
            .l_len = l->end == ~0UL ? 0 : (int64_t)(l->end - l->start + 1),
            .l_pid = l->pid,
        };
    } else {
        fl->l_type = F_UNLCK;
    }
    spin_unlock(&locks_lock);
    return 0;
}

long lock_flock(struct file *f, int op)
{
    struct file_lock want = {.owner = f, .whole_file = true, .pid = -1, .end = ~0UL};
    switch (op & ~LOCK_NB) {
    case LOCK_SH:
        want.type = F_RDLCK;
        break;
    case LOCK_EX:
        want.type = F_WRLCK;
        break;
    case LOCK_UN:
        want.type = F_UNLCK;
        break;
    default:
        return -EINVAL;
    }
    return acquire(f->vnode, &want, !(op & LOCK_NB));
}

static void release_owner(struct vnode *vn, const void *owner)
{
    spin_lock(&locks_lock);
    struct file_lock **pp = &vn->locks;
    bool any = false;
    while (*pp) {
        struct file_lock *l = *pp;
        if (l->owner == owner) {
            *pp = l->next;
            kfree(l);
            any = true;
        } else {
            pp = &l->next;
        }
    }
    if (any) {
        proc_wakeup(&locks_lock);
    }
    spin_unlock(&locks_lock);
}

void lock_release_process(struct vnode *vn, const void *group)
{
    release_owner(vn, group);
}

void lock_release_file(struct vnode *vn, const struct file *f)
{
    release_owner(vn, f);
}
