// FILE: kernel/proc/ipc.c
// System V IPC: shared memory segments, message queues, and semaphore sets.
//
// Objects live in fixed tables, one per kind, and are named by an id that combines the slot
// with a sequence number, as on Linux. One spinlock protects all three tables; data moves
// between user space and kernel buffers outside it.

#include "kernel.h"
#include "mm.h"
#include "proc_internal.h"
#include "syscall.h"
#include "timer.h"
#include "vfs.h"

#define IPC_CREAT   01000
#define IPC_EXCL    02000
#define IPC_NOWAIT  04000
#define IPC_RMID    0
#define IPC_SET     1
#define IPC_STAT    2
#define IPC_INFO    3
#define IPC_64      0x100
#define SHM_STAT    13
#define SHM_INFO    14
#define MSG_STAT    11
#define MSG_INFO    12
#define SEM_STAT    18
#define SEM_INFO    19
#define GETPID      11
#define GETVAL      12
#define GETALL      13
#define GETNCNT     14
#define GETZCNT     15
#define SETVAL      16
#define SETALL      17
#define SHM_RDONLY  010000
#define SHM_RND     020000
#define SHM_REMAP   040000
#define SHM_DEST    01000 // In shm_perm.mode: removed, waiting for the last detach
#define MSG_NOERROR 010000
#define MSG_EXCEPT  020000
#define MSG_COPY    040000
#define SEM_UNDO    0x1000

#define IPC_SLOTS   32      // Objects of each kind
#define SHM_MAX     (256UL << 20)
#define MSG_MAX     8192    // Bytes in one message
#define MSG_MNB     16384   // Default bytes in a queue
#define SEM_MSL     250     // Semaphores in a set
#define SEM_OPM     32      // Operations in one semop()
#define SEM_VMX     32767

struct ipc_perm_user {
    int32_t key;
    uint32_t uid, gid, cuid, cgid, mode;
    int32_t seq;
    int64_t pad1, pad2;
};

struct ipc_obj {
    bool used;
    int32_t key;
    uint32_t uid, gid, cuid, cgid, mode;
    int seq;
    int64_t ctime;
};

struct msg {
    struct msg *next;
    int64_t type;
    size_t len;
    uint8_t data[];
};

struct shm_seg {
    struct ipc_obj o;
    struct vnode *vn; // Anonymous tmpfs file with the contents
    size_t size;
    int64_t atime, dtime;
    int cpid, lpid;
    unsigned long nattch;
    bool removed;
};

struct msg_queue {
    struct ipc_obj o;
    struct msg *head, *tail;
    size_t bytes, count, max_bytes;
    int64_t stime, rtime;
    int lspid, lrpid;
};

struct sem {
    int value;
    int pid; // Last to operate
    int ncnt, zcnt;
};

struct sem_set {
    struct ipc_obj o;
    struct sem *sems;
    int nsems;
    int64_t otime;
};

// A process's attachment of a segment
struct shm_attach {
    struct shm_attach *next;
    vaddr_t addr;
    size_t size;
    int slot;
};

// SEM_UNDO adjustments a process owes a set
struct sem_undo {
    struct sem_undo *next;
    int id;
    int nsems;
    short adj[];
};

static struct spinlock ipc_lock = SPINLOCK_INIT("ipc");
static struct shm_seg shms[IPC_SLOTS];
static struct msg_queue msgqs[IPC_SLOTS];
static struct sem_set sems[IPC_SLOTS];

static int64_t now_sec(void)
{
    return (int64_t)(realtime_ns() / 1000000000UL);
}

static struct proc_group *me(void)
{
    return proc_current()->group;
}

static int make_id(const struct ipc_obj *o, int slot)
{
    return o->seq * IPC_SLOTS + slot;
}

// The slot of `id` if it names a live object of the table
static int slot_of(struct ipc_obj *(*obj)(int), int id)
{
    if (id < 0 || id % IPC_SLOTS >= IPC_SLOTS) {
        return -EINVAL;
    }
    struct ipc_obj *o = obj(id % IPC_SLOTS);
    return o->used && make_id(o, id % IPC_SLOTS) == id ? id % IPC_SLOTS : -EINVAL;
}

static struct ipc_obj *shm_obj(int i) { return &shms[i].o; }
static struct ipc_obj *msg_obj(int i) { return &msgqs[i].o; }
static struct ipc_obj *sem_obj(int i) { return &sems[i].o; }

static bool in_groups(const struct proc_group *g, uint32_t gid)
{
    if (g->egid == gid) {
        return true;
    }
    for (int i = 0; i < g->ngroups; i++) {
        if (g->groups[i] == gid) {
            return true;
        }
    }
    return false;
}

// `want`: 4 read, 2 write
static int check_perm(const struct ipc_obj *o, int want)
{
    const struct proc_group *g = me();
    if (g->euid == 0) {
        return 0;
    }
    uint32_t bits = (g->euid == o->uid || g->euid == o->cuid) ? o->mode >> 6
                  : in_groups(g, o->gid)                      ? o->mode >> 3
                                                              : o->mode;
    return (bits & (uint32_t)want) == (uint32_t)want ? 0 : -EACCES;
}

static bool is_owner(const struct ipc_obj *o)
{
    const struct proc_group *g = me();
    return g->euid == 0 || g->euid == o->uid || g->euid == o->cuid;
}

static void perm_out(const struct ipc_obj *o, struct ipc_perm_user *u)
{
    memset(u, 0, sizeof(*u));
    u->key = o->key;
    u->uid = o->uid;
    u->gid = o->gid;
    u->cuid = o->cuid;
    u->cgid = o->cgid;
    u->mode = o->mode;
    u->seq = o->seq;
}

// IPC_SET: owner, group, and permission bits from user space
static int perm_set(struct ipc_obj *o, const struct ipc_perm_user *u)
{
    if (!is_owner(o)) {
        return -EPERM;
    }
    o->uid = u->uid;
    o->gid = u->gid;
    o->mode = (o->mode & ~0777U) | (u->mode & 0777);
    o->ctime = now_sec();
    return 0;
}

// Find or create an object for `key`. Returns the slot and sets `*created`, or an error.
static int get_slot(struct ipc_obj *(*obj)(int), int32_t key, int flags, bool *created)
{
    *created = false;
    if (key != 0) {
        for (int i = 0; i < IPC_SLOTS; i++) {
            struct ipc_obj *o = obj(i);
            if (o->used && o->key == key) {
                if ((flags & IPC_CREAT) && (flags & IPC_EXCL)) {
                    return -EEXIST;
                }
                int want = (flags & 0400 ? 4 : 0) | (flags & 0200 ? 2 : 0);
                int err = check_perm(o, want);
                return err != 0 ? err : i;
            }
        }
        if (!(flags & IPC_CREAT)) {
            return -ENOENT;
        }
    }
    for (int i = 0; i < IPC_SLOTS; i++) {
        struct ipc_obj *o = obj(i);
        if (!o->used) {
            const struct proc_group *g = me();
            int seq = o->seq + 1;
            memset(o, 0, sizeof(*o));
            o->used = true;
            o->seq = seq % 1024;
            o->key = key;
            o->uid = o->cuid = g->euid;
            o->gid = o->cgid = g->egid;
            o->mode = (uint32_t)flags & 0777;
            o->ctime = now_sec();
            *created = true;
            return i;
        }
    }
    return -ENOSPC;
}

static int highest_used(struct ipc_obj *(*obj)(int))
{
    int top = 0;
    for (int i = 0; i < IPC_SLOTS; i++) {
        top = obj(i)->used ? i : top;
    }
    return top;
}

// ===== Shared memory =====

long ipc_shmget(int32_t key, size_t size, int flags)
{
    if (size > SHM_MAX) {
        return -EINVAL;
    }
    struct vnode *vn = NULL;
    bool created;
    spin_lock(&ipc_lock);
    int slot = get_slot(shm_obj, key, flags, &created);
    struct shm_seg *s = slot >= 0 ? &shms[slot] : NULL;
    if (s && created) {
        if (size == 0) {
            s->o.used = false;
            slot = -EINVAL;
        } else {
            s->size = size;
            s->cpid = proc_current()->tgid;
            s->lpid = 0; // no shmat or shmdt yet (a reused slot keeps the old one otherwise)
            s->nattch = 0;
            s->removed = false;
            s->atime = s->dtime = 0;
        }
    } else if (s && size > s->size) {
        slot = -EINVAL;
    }
    long ret = slot >= 0 ? make_id(&s->o, slot) : slot;
    bool need_file = slot >= 0 && created;
    spin_unlock(&ipc_lock);
    if (need_file) {
        vn = tmpfs_create_anonymous(align_up(size, PAGE_SIZE));
        spin_lock(&ipc_lock);
        s->vn = vn;
        spin_unlock(&ipc_lock);
    }
    return ret;
}

// Free a removed segment once nobody has it attached; ipc_lock held. Returns the vnode to drop.
static struct vnode *shm_maybe_free_locked(struct shm_seg *s)
{
    if (!s->removed || s->nattch > 0) {
        return NULL;
    }
    struct vnode *vn = s->vn;
    s->vn = NULL;
    s->o.used = false;
    return vn;
}

long ipc_shmat(int id, vaddr_t addr, int flags)
{
    struct proc_group *g = me();
    spin_lock(&ipc_lock);
    int slot = slot_of(shm_obj, id);
    struct shm_seg *s = slot >= 0 ? &shms[slot] : NULL;
    int err = slot < 0 ? slot : check_perm(&s->o, (flags & SHM_RDONLY) ? 4 : 6);
    if (err == 0 && (s->removed || !s->vn)) {
        err = s->removed ? -EIDRM : -EINVAL;
    }
    struct vnode *vn = err == 0 ? vnode_get(s->vn) : NULL;
    size_t size = err == 0 ? s->size : 0;
    if (err == 0) {
        s->nattch++; // Held while mapping, so that IPC_RMID cannot free it meanwhile
    }
    spin_unlock(&ipc_lock);
    if (err != 0) {
        return err;
    }
    if (addr && (flags & SHM_RND)) {
        addr &= ~(PAGE_SIZE - 1);
    }
    long at = addr % PAGE_SIZE ? -EINVAL : 0;
    if (at == 0) {
        int prot = PROT_READ | ((flags & SHM_RDONLY) ? 0 : PROT_WRITE);
        struct file *f = vfs_file_from_vnode(vn, (flags & SHM_RDONLY) ? O_RDONLY : O_RDWR);
        at = mm_mmap(g->mm, addr, size, prot, MAP_SHARED | (addr ? MAP_FIXED : 0), f, 0);
        vfs_close(f); // The mapping holds the vnode
    } else {
        vnode_put(vn);
    }
    spin_lock(&ipc_lock);
    if (at < 0) {
        s->nattch--;
        vn = shm_maybe_free_locked(s);
    } else {
        struct shm_attach *a = (struct shm_attach *)kzalloc(sizeof(*a));
        a->addr = (vaddr_t)at;
        a->size = size;
        a->slot = slot;
        a->next = g->shm_attach;
        g->shm_attach = a;
        s->atime = now_sec();
        s->lpid = proc_current()->tgid;
        vn = NULL;
    }
    spin_unlock(&ipc_lock);
    vnode_put(vn);
    return at;
}

// Forget attachment `a` of the calling process; ipc_lock held. Returns a vnode to drop.
static struct vnode *detach_locked(struct shm_attach *a)
{
    struct shm_seg *s = &shms[a->slot];
    s->nattch--;
    s->dtime = now_sec();
    s->lpid = proc_current()->tgid;
    return shm_maybe_free_locked(s);
}

long ipc_shmdt(vaddr_t addr)
{
    struct proc_group *g = me();
    spin_lock(&ipc_lock);
    struct shm_attach **l = &g->shm_attach;
    while (*l && (*l)->addr != addr) {
        l = &(*l)->next;
    }
    struct shm_attach *a = *l;
    struct vnode *vn = NULL;
    if (a) {
        *l = a->next;
        vn = detach_locked(a);
    }
    spin_unlock(&ipc_lock);
    if (!a) {
        return -EINVAL;
    }
    mm_munmap(g->mm, a->addr, align_up(a->size, PAGE_SIZE));
    kfree(a);
    vnode_put(vn);
    return 0;
}

struct shmid_user {
    struct ipc_perm_user perm;
    uint64_t segsz;
    int64_t atime, dtime, ctime;
    int32_t cpid, lpid;
    uint64_t nattch, pad1, pad2;
};

long ipc_shmctl(int id, int cmd, vaddr_t buf_va)
{
    cmd &= ~IPC_64;
    paddr_t pt = proc_current()->root_pt;
    if (cmd == IPC_INFO || cmd == SHM_INFO) {
        uint64_t info[9] = {0};
        spin_lock(&ipc_lock);
        int top = highest_used(shm_obj);
        if (cmd == IPC_INFO) {
            info[0] = SHM_MAX; // shmmax, shmmin, shmmni, shmseg, shmall
            info[1] = 1;
            info[2] = IPC_SLOTS;
            info[3] = IPC_SLOTS;
            info[4] = SHM_MAX / PAGE_SIZE;
        } else {
            int used = 0;
            uint64_t pages = 0;
            for (int i = 0; i < IPC_SLOTS; i++) {
                used += shms[i].o.used;
                pages += shms[i].o.used ? align_up(shms[i].size, PAGE_SIZE) / PAGE_SIZE : 0;
            }
            info[0] = (uint64_t)used; // used_ids (int, padded), shm_tot, shm_rss
            info[1] = pages;
            info[2] = pages;
        }
        spin_unlock(&ipc_lock);
        return copy_to_user(pt, buf_va, info, cmd == IPC_INFO ? 72 : 48) ? top : -EFAULT;
    }
    struct shmid_user u;
    if (cmd == IPC_SET && !copy_from_user(pt, &u, buf_va, sizeof(u))) {
        return -EFAULT;
    }
    spin_lock(&ipc_lock);
    int slot = cmd == SHM_STAT ? (id >= 0 && id < IPC_SLOTS && shms[id].o.used ? id : -EINVAL)
                               : slot_of(shm_obj, id);
    struct shm_seg *s = slot >= 0 ? &shms[slot] : NULL;
    long ret = slot < 0 ? slot : 0;
    struct vnode *drop = NULL;
    if (ret == 0 && (cmd == IPC_STAT || cmd == SHM_STAT)) {
        ret = check_perm(&s->o, 4);
        memset(&u, 0, sizeof(u));
        perm_out(&s->o, &u.perm);
        u.perm.mode |= s->removed ? SHM_DEST : 0;
        u.segsz = s->size;
        u.atime = s->atime;
        u.dtime = s->dtime;
        u.ctime = s->o.ctime;
        u.cpid = s->cpid;
        u.lpid = s->lpid;
        u.nattch = s->nattch;
        if (ret == 0 && cmd == SHM_STAT) {
            ret = make_id(&s->o, slot);
        }
    } else if (ret == 0 && cmd == IPC_SET) {
        ret = perm_set(&s->o, &u.perm);
    } else if (ret == 0 && cmd == IPC_RMID) {
        if (!is_owner(&s->o)) {
            ret = -EPERM;
        } else {
            s->removed = true;
            s->o.key = 0; // IPC_PRIVATE from now on: nobody can find it by key
            drop = shm_maybe_free_locked(s);
        }
    } else if (ret == 0) {
        ret = -EINVAL;
    }
    spin_unlock(&ipc_lock);
    vnode_put(drop);
    if (ret >= 0 && (cmd == IPC_STAT || cmd == SHM_STAT) && !copy_to_user(pt, buf_va, &u, sizeof(u))) {
        return -EFAULT;
    }
    return ret;
}

// ===== Message queues =====

long ipc_msgget(int32_t key, int flags)
{
    bool created;
    spin_lock(&ipc_lock);
    int slot = get_slot(msg_obj, key, flags, &created);
    struct msg_queue *q = slot >= 0 ? &msgqs[slot] : NULL;
    if (q && created) {
        q->head = q->tail = NULL;
        q->bytes = q->count = 0;
        q->max_bytes = MSG_MNB;
        q->stime = q->rtime = 0;
        q->lspid = q->lrpid = 0;
    }
    long ret = q ? make_id(&q->o, slot) : slot;
    spin_unlock(&ipc_lock);
    return ret;
}

// Sleep for a change of `chan` with ipc_lock held. Returns 0 to look again, or an error.
static int ipc_wait_locked(const void *chan, int seq_slot_id, struct ipc_obj *(*obj)(int))
{
    int err = proc_sleep(chan, &ipc_lock, 0, true);
    if (slot_of(obj, seq_slot_id) < 0) {
        return -EIDRM;
    }
    return err == -EINTR ? -EINTR : 0;
}

long ipc_msgsnd(int id, vaddr_t msgp, size_t len, int flags)
{
    if (len > MSG_MAX) {
        return -EINVAL;
    }
    struct msg *m = (struct msg *)kmalloc(sizeof(struct msg) + len);
    m->len = len;
    m->next = NULL;
    paddr_t pt = proc_current()->root_pt;
    if (!copy_from_user(pt, &m->type, msgp, sizeof(m->type)) ||
        (len && !copy_from_user(pt, m->data, msgp + sizeof(int64_t), len))) {
        kfree(m);
        return -EFAULT;
    }
    if (m->type <= 0) {
        kfree(m);
        return -EINVAL;
    }
    spin_lock(&ipc_lock);
    int slot = slot_of(msg_obj, id);
    long err = slot < 0 ? slot : check_perm(&msgqs[slot].o, 2);
    while (err == 0 && msgqs[slot].bytes + len > msgqs[slot].max_bytes) {
        err = (flags & IPC_NOWAIT) ? -EAGAIN : ipc_wait_locked(&msgqs[slot], id, msg_obj);
    }
    if (err == 0) {
        struct msg_queue *q = &msgqs[slot];
        if (q->tail) {
            q->tail->next = m;
        } else {
            q->head = m;
        }
        q->tail = m;
        q->bytes += len;
        q->count++;
        q->stime = now_sec();
        q->lspid = proc_current()->tgid;
        proc_wakeup(q);
    }
    spin_unlock(&ipc_lock);
    if (err != 0) {
        kfree(m);
    }
    return err;
}

// The message msgrcv() takes for `type`, with the link to it, or NULL
static struct msg **find_msg(struct msg_queue *q, int64_t type, int flags)
{
    struct msg **best = NULL;
    for (struct msg **l = &q->head; *l; l = &(*l)->next) {
        int64_t t = (*l)->type;
        if (type == 0 || (type > 0 && !(flags & MSG_EXCEPT) && t == type) ||
            (type > 0 && (flags & MSG_EXCEPT) && t != type)) {
            return l;
        }
        if (type < 0 && t <= -type && (!best || t < (*best)->type)) {
            best = l;
        }
    }
    return best;
}

long ipc_msgrcv(int id, vaddr_t msgp, size_t len, int64_t type, int flags)
{
    if ((int64_t)len < 0) {
        return -EINVAL;
    }
    if (flags & MSG_COPY) {
        return -ENOSYS;
    }
    spin_lock(&ipc_lock);
    int slot = slot_of(msg_obj, id);
    long err = slot < 0 ? slot : check_perm(&msgqs[slot].o, 4);
    struct msg *m = NULL;
    while (err == 0) {
        struct msg_queue *q = &msgqs[slot];
        struct msg **l = find_msg(q, type, flags);
        if (l && (*l)->len > len && !(flags & MSG_NOERROR)) {
            err = -E2BIG;
            break;
        }
        if (l) {
            m = *l;
            *l = m->next;
            if (q->tail == m) {
                q->tail = NULL;
                for (struct msg *t = q->head; t; t = t->next) {
                    q->tail = t;
                }
            }
            q->bytes -= m->len;
            q->count--;
            q->rtime = now_sec();
            q->lrpid = proc_current()->tgid;
            proc_wakeup(q);
            break;
        }
        err = (flags & IPC_NOWAIT) ? -ENOMSG : ipc_wait_locked(&msgqs[slot], id, msg_obj);
    }
    spin_unlock(&ipc_lock);
    if (!m) {
        return err;
    }
    size_t n = m->len < len ? m->len : len;
    paddr_t pt = proc_current()->root_pt;
    bool ok = copy_to_user(pt, msgp, &m->type, sizeof(m->type)) &&
              (n == 0 || copy_to_user(pt, msgp + sizeof(int64_t), m->data, n));
    kfree(m);
    return ok ? (long)n : -EFAULT;
}

struct msqid_user {
    struct ipc_perm_user perm;
    int64_t stime, rtime, ctime;
    uint64_t cbytes, qnum, qbytes;
    int32_t lspid, lrpid;
    uint64_t unused[2];
};

static void free_queue_locked(struct msg_queue *q)
{
    while (q->head) {
        struct msg *m = q->head;
        q->head = m->next;
        kfree(m);
    }
    q->tail = NULL;
    q->o.used = false;
    proc_wakeup(q);
}

long ipc_msgctl(int id, int cmd, vaddr_t buf_va)
{
    cmd &= ~IPC_64;
    paddr_t pt = proc_current()->root_pt;
    if (cmd == IPC_INFO || cmd == MSG_INFO) {
        int32_t info[8] = {0};
        spin_lock(&ipc_lock);
        int top = highest_used(msg_obj);
        info[2] = MSG_MAX;   // msgmax
        info[3] = MSG_MNB;   // msgmnb
        info[4] = IPC_SLOTS; // msgmni
        info[5] = 16;        // msgssz
        for (int i = 0; cmd == MSG_INFO && i < IPC_SLOTS; i++) {
            info[0] += msgqs[i].o.used; // msgpool: queues in use
            info[1] += (int32_t)msgqs[i].count; // msgmap: messages
            info[6] += (int32_t)msgqs[i].bytes; // msgtql: bytes
        }
        spin_unlock(&ipc_lock);
        return copy_to_user(pt, buf_va, info, sizeof(info)) ? top : -EFAULT;
    }
    struct msqid_user u;
    if (cmd == IPC_SET && !copy_from_user(pt, &u, buf_va, sizeof(u))) {
        return -EFAULT;
    }
    spin_lock(&ipc_lock);
    int slot = cmd == MSG_STAT ? (id >= 0 && id < IPC_SLOTS && msgqs[id].o.used ? id : -EINVAL)
                               : slot_of(msg_obj, id);
    struct msg_queue *q = slot >= 0 ? &msgqs[slot] : NULL;
    long ret = slot < 0 ? slot : 0;
    if (ret == 0 && (cmd == IPC_STAT || cmd == MSG_STAT)) {
        ret = check_perm(&q->o, 4);
        memset(&u, 0, sizeof(u));
        perm_out(&q->o, &u.perm);
        u.stime = q->stime;
        u.rtime = q->rtime;
        u.ctime = q->o.ctime;
        u.cbytes = q->bytes;
        u.qnum = q->count;
        u.qbytes = q->max_bytes;
        u.lspid = q->lspid;
        u.lrpid = q->lrpid;
        if (ret == 0 && cmd == MSG_STAT) {
            ret = make_id(&q->o, slot);
        }
    } else if (ret == 0 && cmd == IPC_SET) {
        if (u.qbytes > MSG_MNB && me()->euid != 0) {
            ret = -EPERM;
        } else if ((ret = perm_set(&q->o, &u.perm)) == 0) {
            q->max_bytes = u.qbytes;
            proc_wakeup(q);
        }
    } else if (ret == 0 && cmd == IPC_RMID) {
        if (!is_owner(&q->o)) {
            ret = -EPERM;
        } else {
            free_queue_locked(q);
        }
    } else if (ret == 0) {
        ret = -EINVAL;
    }
    spin_unlock(&ipc_lock);
    if (ret >= 0 && (cmd == IPC_STAT || cmd == MSG_STAT) && !copy_to_user(pt, buf_va, &u, sizeof(u))) {
        return -EFAULT;
    }
    return ret;
}

// ===== Semaphores =====

long ipc_semget(int32_t key, int nsems, int flags)
{
    if (nsems < 0 || nsems > SEM_MSL) {
        return -EINVAL;
    }
    struct sem *array = nsems ? (struct sem *)kzalloc(sizeof(struct sem) * (size_t)nsems) : NULL;
    bool created;
    spin_lock(&ipc_lock);
    int slot = get_slot(sem_obj, key, flags, &created);
    struct sem_set *s = slot >= 0 ? &sems[slot] : NULL;
    if (s && created) {
        if (nsems == 0) {
            s->o.used = false;
            slot = -EINVAL;
        } else {
            s->sems = array;
            s->nsems = nsems;
            s->otime = 0;
            array = NULL;
        }
    } else if (s && nsems > s->nsems) {
        slot = -EINVAL;
    }
    long ret = slot >= 0 ? make_id(&s->o, slot) : slot;
    spin_unlock(&ipc_lock);
    kfree(array);
    return ret;
}

struct sembuf_user {
    uint16_t num;
    int16_t op;
    int16_t flg;
};

// The calling process's undo record for set `id`, created if `create`; ipc_lock held
static struct sem_undo *undo_for_locked(int id, int nsems, bool create)
{
    struct proc_group *g = me();
    for (struct sem_undo *u = g->sem_undo; u; u = u->next) {
        if (u->id == id) {
            return u;
        }
    }
    if (!create) {
        return NULL;
    }
    struct sem_undo *u = (struct sem_undo *)kzalloc(sizeof(struct sem_undo) + sizeof(short) * (size_t)nsems);
    u->id = id;
    u->nsems = nsems;
    u->next = g->sem_undo;
    g->sem_undo = u;
    return u;
}

// Try all operations at once. Returns 0 when done, 1 when one must wait (setting `*blocker`
// to its index), or an error.
static int try_semop(struct sem_set *s, int id, const struct sembuf_user *ops, int nops, int *blocker)
{
    for (int i = 0; i < nops; i++) {
        int v = s->sems[ops[i].num].value;
        for (int j = 0; j < i; j++) {
            v += ops[j].num == ops[i].num ? ops[j].op : 0;
        }
        if (ops[i].op < 0 && v + ops[i].op < 0) {
            *blocker = i;
            return (ops[i].flg & IPC_NOWAIT) ? -EAGAIN : 1;
        }
        if (ops[i].op == 0 && v != 0) {
            *blocker = i;
            return (ops[i].flg & IPC_NOWAIT) ? -EAGAIN : 1;
        }
        if (v + ops[i].op > SEM_VMX) {
            return -ERANGE;
        }
    }
    int pid = proc_current()->tgid;
    for (int i = 0; i < nops; i++) {
        s->sems[ops[i].num].value += ops[i].op;
        s->sems[ops[i].num].pid = pid;
        if ((ops[i].flg & SEM_UNDO) && ops[i].op != 0) {
            struct sem_undo *u = undo_for_locked(id, s->nsems, true);
            u->adj[ops[i].num] = (short)(u->adj[ops[i].num] - ops[i].op);
        }
    }
    s->otime = now_sec();
    return 0;
}

long ipc_semtimedop(int id, vaddr_t sops_va, size_t nops, vaddr_t timeout_va)
{
    if (nops == 0 || nops > SEM_OPM) {
        return nops == 0 ? -EINVAL : -E2BIG;
    }
    struct sembuf_user ops[SEM_OPM];
    if (!copy_from_user(proc_current()->root_pt, ops, sops_va, sizeof(ops[0]) * nops)) {
        return -EFAULT;
    }
    uint64_t deadline = 0;
    if (timeout_va) {
        uint64_t ns;
        int err = read_timespec(timeout_va, &ns);
        if (err != 0) {
            return err;
        }
        deadline = ns == 0 ? 1 : deadline_after(ns);
    }
    bool alter = false;
    for (size_t i = 0; i < nops; i++) {
        alter = alter || ops[i].op != 0;
    }
    spin_lock(&ipc_lock);
    int slot = slot_of(sem_obj, id);
    long err = slot < 0 ? slot : check_perm(&sems[slot].o, alter ? 2 : 4);
    for (size_t i = 0; err == 0 && i < nops; i++) {
        err = ops[i].num >= sems[slot].nsems ? -EFBIG : 0;
    }
    while (err == 0) {
        struct sem_set *s = &sems[slot];
        int blocker = 0;
        int r = try_semop(s, id, ops, (int)nops, &blocker);
        if (r <= 0) {
            err = r;
            if (r == 0) {
                proc_wakeup(s);
            }
            break;
        }
        struct sem *b = &s->sems[ops[blocker].num];
        int *count = ops[blocker].op == 0 ? &b->zcnt : &b->ncnt;
        (*count)++;
        int w = proc_sleep(s, &ipc_lock, deadline, true);
        if (slot_of(sem_obj, id) < 0) {
            err = -EIDRM;
            break;
        }
        (*count)--;
        err = w == -ETIMEDOUT ? -EAGAIN : w == -EINTR ? -EINTR : 0;
    }
    spin_unlock(&ipc_lock);
    return err;
}

struct semid_user {
    struct ipc_perm_user perm;
    int64_t otime, ctime;
    uint64_t nsems;
    int64_t unused3, unused4;
};

static void free_set_locked(struct sem_set *s)
{
    kfree(s->sems);
    s->sems = NULL;
    s->o.used = false;
    proc_wakeup(s);
}

long ipc_semctl(int id, int num, int cmd, uint64_t arg)
{
    cmd &= ~IPC_64;
    paddr_t pt = proc_current()->root_pt;
    vaddr_t va = (vaddr_t)arg;
    if (cmd == IPC_INFO || cmd == SEM_INFO) {
        int32_t info[10] = {IPC_SLOTS, IPC_SLOTS, IPC_SLOTS * SEM_MSL, IPC_SLOTS, SEM_MSL, SEM_OPM, IPC_SLOTS,
                            16, SEM_VMX, SEM_VMX};
        spin_lock(&ipc_lock);
        int top = highest_used(sem_obj);
        if (cmd == SEM_INFO) {
            info[7] = 0; // semusz: sets in use; semaem: semaphores in use
            info[9] = 0;
            for (int i = 0; i < IPC_SLOTS; i++) {
                info[7] += sems[i].o.used;
                info[9] += sems[i].o.used ? sems[i].nsems : 0;
            }
        }
        spin_unlock(&ipc_lock);
        return copy_to_user(pt, va, info, sizeof(info)) ? top : -EFAULT;
    }
    struct semid_user u;
    if (cmd == IPC_SET && !copy_from_user(pt, &u, va, sizeof(u))) {
        return -EFAULT;
    }
    uint16_t *vals = NULL;
    int nvals = 0;
    if (cmd == SETALL || cmd == GETALL) {
        spin_lock(&ipc_lock);
        int slot = slot_of(sem_obj, id);
        nvals = slot >= 0 ? sems[slot].nsems : 0;
        spin_unlock(&ipc_lock);
        if (slot < 0) {
            return slot;
        }
        vals = (uint16_t *)kmalloc(sizeof(uint16_t) * (size_t)nvals);
        if (cmd == SETALL && !copy_from_user(pt, vals, va, sizeof(uint16_t) * (size_t)nvals)) {
            kfree(vals);
            return -EFAULT;
        }
    }
    spin_lock(&ipc_lock);
    int slot = cmd == SEM_STAT ? (id >= 0 && id < IPC_SLOTS && sems[id].o.used ? id : -EINVAL)
                               : slot_of(sem_obj, id);
    struct sem_set *s = slot >= 0 ? &sems[slot] : NULL;
    long ret = slot < 0 ? slot : 0;
    bool needs_num = cmd == GETVAL || cmd == SETVAL || cmd == GETPID || cmd == GETNCNT || cmd == GETZCNT;
    if (ret == 0 && needs_num && (num < 0 || num >= s->nsems)) {
        ret = -EINVAL;
    }
    if (ret == 0 && (cmd == SETALL || cmd == GETALL) && s->nsems != nvals) {
        ret = -EIDRM; // Replaced meanwhile
    }
    if (ret == 0) {
        switch (cmd) {
        case IPC_STAT:
        case SEM_STAT:
            ret = check_perm(&s->o, 4);
            memset(&u, 0, sizeof(u));
            perm_out(&s->o, &u.perm);
            u.otime = s->otime;
            u.ctime = s->o.ctime;
            u.nsems = (uint64_t)s->nsems;
            if (ret == 0 && cmd == SEM_STAT) {
                ret = make_id(&s->o, slot);
            }
            break;
        case IPC_SET:
            ret = perm_set(&s->o, &u.perm);
            break;
        case IPC_RMID:
            ret = is_owner(&s->o) ? 0 : -EPERM;
            if (ret == 0) {
                free_set_locked(s);
            }
            break;
        case GETVAL:
        case GETPID:
        case GETNCNT:
        case GETZCNT:
            ret = check_perm(&s->o, 4);
            if (ret == 0) {
                const struct sem *e = &s->sems[num];
                ret = cmd == GETVAL ? e->value : cmd == GETPID ? e->pid : cmd == GETNCNT ? e->ncnt : e->zcnt;
            }
            break;
        case GETALL:
            ret = check_perm(&s->o, 4);
            for (int i = 0; ret == 0 && i < nvals; i++) {
                vals[i] = (uint16_t)s->sems[i].value;
            }
            break;
        case SETVAL:
        case SETALL:
            ret = check_perm(&s->o, 2);
            if (ret == 0 && cmd == SETVAL && ((int)arg < 0 || (int)arg > SEM_VMX)) {
                ret = -ERANGE;
            }
            for (int i = 0; ret == 0 && cmd == SETALL && i < nvals; i++) {
                ret = vals[i] > SEM_VMX ? -ERANGE : 0;
            }
            if (ret == 0) {
                int pid = proc_current()->tgid;
                for (int i = cmd == SETVAL ? num : 0; i < (cmd == SETVAL ? num + 1 : nvals); i++) {
                    s->sems[i].value = cmd == SETVAL ? (int)arg : vals[i];
                    s->sems[i].pid = pid;
                }
                // Linux clears the undo adjustments for changed semaphores
                spin_lock(&proc_lock);
                for_each_proc(p) {
                    for (struct sem_undo *un = p->group ? p->group->sem_undo : NULL; un; un = un->next) {
                        for (int i = 0; un->id == id && i < un->nsems; i++) {
                            un->adj[i] = (cmd == SETALL || i == num) ? 0 : un->adj[i];
                        }
                    }
                }
                spin_unlock(&proc_lock);
                s->o.ctime = now_sec();
                proc_wakeup(s);
            }
            break;
        default:
            ret = -EINVAL;
        }
    }
    spin_unlock(&ipc_lock);
    if (ret >= 0 && (cmd == IPC_STAT || cmd == SEM_STAT) && !copy_to_user(pt, va, &u, sizeof(u))) {
        ret = -EFAULT;
    }
    if (ret >= 0 && cmd == GETALL && !copy_to_user(pt, va, vals, sizeof(uint16_t) * (size_t)nvals)) {
        ret = -EFAULT;
    }
    kfree(vals);
    return ret;
}

// ===== Process life =====

void ipc_fork(struct proc_group *child, struct proc_group *parent)
{
    spin_lock(&ipc_lock);
    for (struct shm_attach *a = parent->shm_attach; a; a = a->next) {
        struct shm_attach *c = (struct shm_attach *)kzalloc(sizeof(*c));
        *c = *a;
        c->next = child->shm_attach;
        child->shm_attach = c;
        shms[a->slot].nattch++;
    }
    spin_unlock(&ipc_lock);
}

// The address space is going away (exec or exit): forget the attachments.
void ipc_drop_attachments(struct proc_group *g)
{
    spin_lock(&ipc_lock);
    struct vnode *drop[IPC_SLOTS];
    int ndrop = 0;
    while (g->shm_attach) {
        struct shm_attach *a = g->shm_attach;
        g->shm_attach = a->next;
        struct vnode *vn = detach_locked(a);
        if (vn) {
            drop[ndrop++] = vn;
        }
        kfree(a);
    }
    spin_unlock(&ipc_lock);
    for (int i = 0; i < ndrop; i++) {
        vnode_put(drop[i]);
    }
}

// Exit: apply SEM_UNDO adjustments and drop attachments.
void ipc_exit(struct proc_group *g)
{
    spin_lock(&ipc_lock);
    while (g->sem_undo) {
        struct sem_undo *u = g->sem_undo;
        g->sem_undo = u->next;
        int slot = slot_of(sem_obj, u->id);
        if (slot >= 0) {
            struct sem_set *s = &sems[slot];
            for (int i = 0; i < u->nsems && i < s->nsems; i++) {
                int v = s->sems[i].value + u->adj[i];
                s->sems[i].value = v < 0 ? 0 : v > SEM_VMX ? SEM_VMX : v;
            }
            proc_wakeup(s);
        }
        kfree(u);
    }
    spin_unlock(&ipc_lock);
    ipc_drop_attachments(g);
}
