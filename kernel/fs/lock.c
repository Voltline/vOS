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

// Lists are guarded by one of LOCK_BUCKETS spin locks, picked by the vnode, so that locks on
// different files do not wait for each other. Waiters sleep on their vnode's list and are woken
// only when a lock on that vnode goes away or shrinks, not when one is added.
#define LOCK_BUCKETS 64
static struct spinlock buckets[LOCK_BUCKETS] = {[0 ... LOCK_BUCKETS - 1] = SPINLOCK_INIT("file_locks")};
static uint32_t bucket_waiters[LOCK_BUCKETS]; // POSIX waiters on the bucket's vnodes, under its lock

static unsigned bucket_index(const struct vnode *vn)
{
    uintptr_t a = (uintptr_t)vn;
    return (unsigned)((a >> 4) ^ (a >> 10) ^ (a >> 16)) & (LOCK_BUCKETS - 1);
}

static const void *wait_chan(struct vnode *vn)
{
    return &vn->locks;
}

// POSIX lock owners waiting in F_SETLKW, so that a wait that would close a cycle fails with
// EDEADLK instead of sleeping forever. Each entry lives on its waiter's stack and records the
// owner of the lock it waits for; the entry is cleared when that vnode's locks change, as Linux
// clears fl_blocker, so a waiter about to retry is not taken for one still blocked. Lock order:
// a bucket, then waiters_lock.
struct lock_waiter {
    struct lock_waiter *next;
    struct vnode *vn;
    const void *owner;
    const void *blocker; // Owner of the POSIX lock it waits for, or NULL
};
static struct spinlock waiters_lock = SPINLOCK_INIT("file_lock_wait");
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

// A lock on vn went away or shrank: the waiters there try again. Bucket lock held.
static void wake_waiters(struct vnode *vn)
{
    if (bucket_waiters[bucket_index(vn)] != 0) {
        spin_lock(&waiters_lock);
        for (struct lock_waiter *w = waiters; w; w = w->next) {
            if (w->vn == vn) {
                w->blocker = NULL;
            }
        }
        spin_unlock(&waiters_lock);
    }
    proc_wakeup(wait_chan(vn));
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
    bool changed = removed != NULL;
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
    if (changed) {
        wake_waiters(vn);
    }
}

static bool is_posix(const struct file_lock *l)
{
    return !l->whole_file && l->pid != -1;
}

// Would `want`, blocked by `l`, wait for itself? Follows the owners of the blocking locks through
// what they are waiting for. Only POSIX locks take part, as in Linux. waiters_lock held.
static bool would_deadlock(const struct file_lock *want, const struct file_lock *l)
{
    const void *owner = is_posix(l) ? l->owner : NULL;
    for (int depth = 0; owner && depth < DEADLOCK_DEPTH; depth++) {
        if (owner == want->owner) {
            return true;
        }
        const struct lock_waiter *w = waiters;
        while (w && (w->owner != owner || !w->blocker)) {
            w = w->next;
        }
        owner = w ? w->blocker : NULL;
    }
    return false;
}

static long acquire(struct vnode *vn, const struct file_lock *want, bool wait)
{
    long ret = 0;
    struct spinlock *lk = &buckets[bucket_index(vn)];
    uint32_t *nwait = &bucket_waiters[bucket_index(vn)];
    struct lock_waiter self = {.vn = vn, .owner = want->owner};
    bool listed = false;
    spin_lock(lk);
    const struct file_lock *l;
    while (want->type != F_UNLCK && (l = find_conflict(vn, want))) {
        if (!wait) {
            ret = -EAGAIN;
            break;
        }
        if (is_posix(want)) {
            spin_lock(&waiters_lock);
            if (would_deadlock(want, l)) {
                spin_unlock(&waiters_lock);
                ret = -EDEADLK;
                break;
            }
            self.blocker = is_posix(l) ? l->owner : NULL;
            if (!listed) {
                self.next = waiters;
                waiters = &self;
                listed = true;
                (*nwait)++;
            }
            spin_unlock(&waiters_lock);
        }
        if (proc_sleep(wait_chan(vn), lk, 0, true) != 0) {
            ret = -ERESTARTSYS;
            break;
        }
    }
    if (listed) {
        spin_lock(&waiters_lock);
        for (struct lock_waiter **pp = &waiters; *pp; pp = &(*pp)->next) {
            if (*pp == &self) {
                *pp = self.next;
                break;
            }
        }
        spin_unlock(&waiters_lock);
        (*nwait)--;
    }
    if (ret == 0) {
        apply(vn, want);
    }
    spin_unlock(lk);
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
    struct spinlock *lk = &buckets[bucket_index(f->vnode)];
    spin_lock(lk);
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
    spin_unlock(lk);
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
    struct spinlock *lk = &buckets[bucket_index(vn)];
    spin_lock(lk);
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
        wake_waiters(vn);
    }
    spin_unlock(lk);
}

void lock_release_process(struct vnode *vn, const void *group)
{
    release_owner(vn, group);
}

void lock_release_file(struct vnode *vn, const struct file *f)
{
    release_owner(vn, f);
}
