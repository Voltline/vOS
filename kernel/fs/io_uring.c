// FILE: kernel/fs/io_uring.c
// io_uring (Phase 24 step 7): Linux's submission and completion rings for a subset of
// operations (nop, read, write, readv, writev, fsync, openat, close, accept, recv, send,
// poll_add, timeout), without SQPOLL, fixed files, or linked requests.
//
// Requests run in the submitter's context inside io_uring_enter(). One whose file is not ready
// (a pipe with nothing in it, a socket with no connection waiting) is parked with the wait
// channels its file's poll operation named, as epoll does; io_uring_enter() runs parked
// requests again whenever it is called, and while it waits for completions it sleeps woken by
// those channels and the earliest timeout. A request whose file names no channels makes that
// wait fall back to the global poll generation. Completions that find the completion queue
// full wait in an overflow list (IORING_FEAT_NODROP) and are posted as room appears.

#include "io_uring.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "syscall.h"
#include "vfs.h"

#define URING_MAX_ENTRIES 4096
#define URING_REQ_CHANS   6

// Where the shared ring lives in its pages: Linux's layout is described by the offsets in
// io_uring_params, so any layout works; this one puts each ring's counters first.
#define SQ_HEAD    0
#define SQ_TAIL    4
#define SQ_MASK    8
#define SQ_ENTRIES 12
#define SQ_FLAGS   16
#define SQ_DROPPED 20
#define CQ_HEAD    32
#define CQ_TAIL    36
#define CQ_MASK    40
#define CQ_ENTRIES 44
#define CQ_OVERFLOW 48
#define CQ_FLAGS   52
#define CQ_CQES    64

struct uring_req {
    struct uring_req *next;
    struct io_uring_sqe sqe; // Copied at submission (IORING_FEAT_SUBMIT_STABLE)
    uint64_t deadline;       // TIMEOUT: when it expires (0: by count only)
    uint64_t count_target;   // TIMEOUT: completes after this many completions in all
    int nchans;              // Channels that may make it ready; -1: none named (any change)
    uint64_t chans[URING_REQ_CHANS];
    int32_t res; // Overflow list: the result to post
};

struct uring {
    struct vnode vn; // First, so that a vnode pointer is a ring pointer
    struct mutex lock;
    paddr_t ring_pa, sqe_pa;
    size_t ring_pages, sqe_pages;
    uint8_t *ring;
    struct io_uring_sqe *sqes;
    uint32_t sq_entries, cq_entries;
    uint32_t *sq_array;
    struct io_uring_cqe *cqes;
    struct uring_req *pending;  // Parked
    struct uring_req *overflow; // Finished, waiting for room in the completion queue, in order
    struct uring_req **overflow_tail;
    uint64_t completed;         // Completions posted or queued, for TIMEOUT counts
};

static const struct vnode_ops uring_ops;

static uint32_t *ring_u32(struct uring *u, size_t off)
{
    return (uint32_t *)(void *)(u->ring + off);
}

static uint32_t cq_ready(struct uring *u)
{
    return __atomic_load_n(ring_u32(u, CQ_TAIL), __ATOMIC_ACQUIRE) -
           __atomic_load_n(ring_u32(u, CQ_HEAD), __ATOMIC_ACQUIRE);
}

// Post a completion, or keep it for later if the completion queue is full.
static bool post_cqe(struct uring *u, uint64_t user_data, int32_t res)
{
    uint32_t tail = *ring_u32(u, CQ_TAIL);
    if (tail - __atomic_load_n(ring_u32(u, CQ_HEAD), __ATOMIC_ACQUIRE) >= u->cq_entries) {
        return false;
    }
    struct io_uring_cqe *cqe = &u->cqes[tail & (u->cq_entries - 1)];
    cqe->user_data = user_data;
    cqe->res = res;
    cqe->flags = 0;
    __atomic_store_n(ring_u32(u, CQ_TAIL), tail + 1, __ATOMIC_RELEASE);
    return true;
}

static void flush_overflow(struct uring *u)
{
    while (u->overflow && post_cqe(u, u->overflow->sqe.user_data, u->overflow->res)) {
        struct uring_req *r = u->overflow;
        u->overflow = r->next;
        kfree(r);
    }
    if (!u->overflow) {
        u->overflow_tail = &u->overflow;
        __atomic_fetch_and(ring_u32(u, SQ_FLAGS), ~IORING_SQ_CQ_OVERFLOW, __ATOMIC_RELAXED);
    }
}

// Finish `r` (which may be a stack copy when `heap` is false) with `res`.
static void complete(struct uring *u, struct uring_req *r, bool heap, int32_t res)
{
    u->completed++;
    if (!u->overflow && post_cqe(u, r->sqe.user_data, res)) {
        if (heap) {
            kfree(r);
        }
        return;
    }
    struct uring_req *keep = heap ? r : kzalloc(sizeof(*keep));
    if (!keep) {
        __atomic_fetch_add(ring_u32(u, CQ_OVERFLOW), 1, __ATOMIC_RELAXED); // Lost after all
        return;
    }
    if (!heap) {
        keep->sqe = r->sqe;
    }
    keep->res = res;
    keep->next = NULL;
    *u->overflow_tail = keep;
    u->overflow_tail = &keep->next;
    __atomic_fetch_or(ring_u32(u, SQ_FLAGS), IORING_SQ_CQ_OVERFLOW, __ATOMIC_RELAXED);
}

// The readiness a request waits for before it runs, or 0 if it runs at once.
static short wanted_events(const struct io_uring_sqe *s)
{
    switch (s->opcode) {
    case IORING_OP_READ:
    case IORING_OP_READV:
    case IORING_OP_RECV:
    case IORING_OP_ACCEPT:
        return POLLIN;
    case IORING_OP_WRITE:
    case IORING_OP_WRITEV:
    case IORING_OP_SEND:
        return POLLOUT;
    case IORING_OP_POLL_ADD:
        return (short)(s->op_flags & 0xffff);
    default:
        return 0;
    }
}

// Try to run `r`. Returns false if it must wait (its channels are in `r`), true if done.
static bool attempt(struct uring *u, struct uring_req *r, bool heap)
{
    const struct io_uring_sqe *s = &r->sqe;
    if (s->opcode == IORING_OP_TIMEOUT) {
        if ((r->deadline && monotonic_ns() >= r->deadline)) {
            complete(u, r, heap, -ETIME);
            return true;
        }
        if (r->count_target && u->completed >= r->count_target) {
            complete(u, r, heap, 0);
            return true;
        }
        r->nchans = 0;
        return false;
    }
    short want = wanted_events(s);
    if (want) {
        struct file *f = proc_fd_ref(s->fd);
        if (!f) {
            complete(u, r, heap, -EBADF);
            return true;
        }
        enum vnode_type type = f->vnode->type;
        if (type != VNODE_FILE && type != VNODE_DIR) {
            struct poll_table cap; // Only the counters: zeroing its 1 KiB costs more than the poll
            cap.n = 0;
            cap.calls = 0;
            cap.complete = true;
            struct poll_table *old = poll_table_swap(&cap);
            short rev = vfs_poll_events(f, want);
            poll_table_swap(old);
            short hit = (short)(rev & (want | POLLERR | POLLHUP | POLLNVAL));
            if (!hit) {
                r->nchans = cap.complete && cap.n <= URING_REQ_CHANS ? cap.n : -1;
                for (int i = 0; i < r->nchans; i++) {
                    r->chans[i] = cap.subs[i].chan;
                }
                vfs_close(f);
                return false;
            }
            if (s->opcode == IORING_OP_POLL_ADD) {
                vfs_close(f);
                complete(u, r, heap, hit);
                return true;
            }
        } else if (s->opcode == IORING_OP_POLL_ADD) {
            vfs_close(f);
            complete(u, r, heap, (short)(want & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM)));
            return true;
        }
        vfs_close(f);
    }
    long res = io_uring_do_op(s);
    proc_release_held(); // Descriptors the operation looked up
    if (res == -ERESTARTSYS || res == -ERESTARTNOHAND) {
        res = -EINTR;
    }
    complete(u, r, heap, (int32_t)res);
    return true;
}

static void park(struct uring *u, struct uring_req *r)
{
    r->next = u->pending;
    u->pending = r;
}

// Take one submission queue entry.
static void submit_one(struct uring *u, const struct io_uring_sqe *s)
{
    struct uring_req stack = {.sqe = *s};
    if (s->flags & ~IOSQE_ASYNC) {
        complete(u, &stack, false, -EINVAL); // Fixed files, links, and buffer selection
        return;
    }
    if (s->opcode == IORING_OP_TIMEOUT) {
        int64_t ts[2];
        if (s->len != 1 || !copy_from_user(proc_current()->root_pt, ts, s->addr, sizeof(ts)) ||
            ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) {
            complete(u, &stack, false, s->len != 1 ? -EINVAL : -EFAULT);
            return;
        }
        uint64_t sec = (uint64_t)ts[0];
        uint64_t nsec = (uint64_t)ts[1];
        uint64_t max_u64 = ~(uint64_t)0;
        uint64_t ns;
        if (sec > (max_u64 - nsec) / 1000000000ULL) {
            ns = max_u64;
        } else {
            ns = sec * 1000000000ULL + nsec;
        }
        bool absolute = s->op_flags & IORING_TIMEOUT_ABS;
        if (ns || !s->off || absolute) {
            if (absolute) {
                stack.deadline = ns;
            } else {
                uint64_t now = monotonic_ns();
                stack.deadline = ns > max_u64 - now ? max_u64 : now + ns;
            }
            stack.deadline = stack.deadline ? stack.deadline : 1;
        }
        stack.count_target = s->off ? u->completed + s->off : 0;
    }
    if (attempt(u, &stack, false)) {
        return;
    }
    struct uring_req *r = kmalloc(sizeof(*r));
    if (!r) {
        complete(u, &stack, false, -ENOMEM);
        return;
    }
    *r = stack;
    park(u, r);
}

// Run the parked requests again; returns the earliest timeout deadline (0: none).
static uint64_t run_pending(struct uring *u)
{
    struct uring_req *list = u->pending;
    u->pending = NULL;
    uint64_t earliest = 0;
    while (list) {
        struct uring_req *r = list;
        list = r->next;
        if (!attempt(u, r, true)) {
            park(u, r);
            if (r->deadline && (!earliest || r->deadline < earliest)) {
                earliest = r->deadline;
            }
        }
    }
    return earliest;
}

static uint32_t submit(struct uring *u, uint32_t to_submit)
{
    uint32_t head = *ring_u32(u, SQ_HEAD);
    uint32_t tail = __atomic_load_n(ring_u32(u, SQ_TAIL), __ATOMIC_ACQUIRE);
    uint32_t done = 0;
    while (done < to_submit && head != tail) {
        uint32_t idx = __atomic_load_n(&u->sq_array[head & (u->sq_entries - 1)], __ATOMIC_ACQUIRE);
        head++;
        if (idx >= u->sq_entries) {
            __atomic_fetch_add(ring_u32(u, SQ_DROPPED), 1, __ATOMIC_RELAXED);
            __atomic_store_n(ring_u32(u, SQ_HEAD), head, __ATOMIC_RELEASE);
            continue;
        }
        struct io_uring_sqe s = u->sqes[idx];
        __atomic_store_n(ring_u32(u, SQ_HEAD), head, __ATOMIC_RELEASE); // The entry is free again
        done++;
        submit_one(u, &s);
    }
    return done;
}

long sys_io_uring_enter(int fd, uint32_t to_submit, uint32_t min_complete, uint32_t flags)
{
    if (flags & ~IORING_ENTER_GETEVENTS) {
        return -EINVAL;
    }
    struct file *f = proc_fd_ref(fd);
    if (!f) {
        return -EBADF;
    }
    if (f->vnode->ops != &uring_ops) {
        vfs_close(f);
        return -EOPNOTSUPP;
    }
    struct uring *u = (struct uring *)(void *)f->vnode;
    mutex_lock(&u->lock);
    uint32_t posted_before = *ring_u32(u, CQ_TAIL);
    flush_overflow(u);
    long ret = submit(u, to_submit);
    uint64_t earliest = run_pending(u);
    flush_overflow(u);
    if (flags & IORING_ENTER_GETEVENTS) {
        min_complete = min_complete > u->cq_entries ? u->cq_entries : min_complete;
        struct poll_table pt;
        while (cq_ready(u) < min_complete) {
            uint64_t generation = proc_poll_generation();
            earliest = run_pending(u);
            flush_overflow(u);
            if (cq_ready(u) >= min_complete) {
                break;
            }
            poll_table_begin(&pt);
            poll_register(u); // Completions by other threads
            for (struct uring_req *r = u->pending; r; r = r->next) {
                if (r->nchans < 0) {
                    pt.complete = false;
                }
                for (int i = 0; i < r->nchans; i++) {
                    poll_register((const void *)(uintptr_t)r->chans[i]);
                }
            }
            poll_table_end();
            if (*ring_u32(u, CQ_TAIL) != posted_before) {
                proc_wakeup_io(u);
                posted_before = *ring_u32(u, CQ_TAIL);
            }
            mutex_unlock(&u->lock);
            int err = proc_poll_sleep_table(&pt, generation, earliest);
            mutex_lock(&u->lock);
            if (err != 0 && err != -ETIMEDOUT) {
                ret = ret ? ret : -EINTR;
                break;
            }
        }
    }
    bool posted = *ring_u32(u, CQ_TAIL) != posted_before;
    mutex_unlock(&u->lock);
    if (posted) {
        proc_wakeup_io(u); // Pollers of the ring, and other threads waiting in it
    }
    vfs_close(f);
    return ret;
}

static int uring_get_page(struct vnode *vn, size_t index, paddr_t *out)
{
    struct uring *u = (struct uring *)(void *)vn;
    size_t off = index * PAGE_SIZE;
    paddr_t base;
    size_t rel, pages;
    if (off >= IORING_OFF_SQES) {
        base = u->sqe_pa, rel = (off - IORING_OFF_SQES) / PAGE_SIZE, pages = u->sqe_pages;
    } else if (off >= IORING_OFF_CQ_RING) {
        base = u->ring_pa, rel = (off - IORING_OFF_CQ_RING) / PAGE_SIZE, pages = u->ring_pages;
    } else {
        base = u->ring_pa, rel = index, pages = u->ring_pages;
    }
    if (rel >= pages) {
        return -ENXIO;
    }
    *out = base + rel * PAGE_SIZE;
    page_get(*out);
    return 0;
}

static short uring_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    struct uring *u = (struct uring *)(void *)vn;
    poll_register(u);
    short rev = 0;
    if (cq_ready(u)) {
        rev |= POLLIN | POLLRDNORM;
    }
    uint32_t sq_used = __atomic_load_n(ring_u32(u, SQ_TAIL), __ATOMIC_ACQUIRE) -
                       __atomic_load_n(ring_u32(u, SQ_HEAD), __ATOMIC_ACQUIRE);
    if (sq_used < u->sq_entries) {
        rev |= POLLOUT | POLLWRNORM;
    }
    return (short)(rev & events);
}

static void free_list(struct uring_req *r)
{
    while (r) {
        struct uring_req *next = r->next;
        kfree(r);
        r = next;
    }
}

static void uring_release(struct vnode *vn)
{
    struct uring *u = (struct uring *)(void *)vn;
    free_list(u->pending);
    free_list(u->overflow);
    free_pages(u->ring_pa, u->ring_pages); // Mappings keep their own references
    free_pages(u->sqe_pa, u->sqe_pages);
    kfree(u);
}

static ssize_t uring_rw(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)vn, (void)offset, (void)buf, (void)len, (void)flags;
    return -EINVAL;
}

static const struct vnode_ops uring_ops = {
    .read = uring_rw,
    .write = (ssize_t (*)(struct vnode *, size_t, const void *, size_t, int))uring_rw,
    .poll = uring_poll,
    .get_page = uring_get_page,
    .release = uring_release,
};

static uint32_t round_up_pow2(uint32_t v)
{
    uint32_t p = 1;
    while (p < v) {
        p <<= 1;
    }
    return p;
}

long sys_io_uring_setup(uint32_t entries, vaddr_t params_va)
{
    struct process *cur = proc_current();
    struct io_uring_params p;
    if (!copy_from_user(cur->root_pt, &p, params_va, sizeof(p))) {
        return -EFAULT;
    }
    if (p.flags & ~(IORING_SETUP_CQSIZE | IORING_SETUP_CLAMP)) {
        return -EINVAL; // SQPOLL, IOPOLL, and the rest
    }
    for (int i = 0; i < 3; i++) {
        if (p.resv[i]) {
            return -EINVAL;
        }
    }
    bool clamp = p.flags & IORING_SETUP_CLAMP;
    if (entries == 0 || (entries > URING_MAX_ENTRIES && !clamp)) {
        return -EINVAL;
    }
    entries = round_up_pow2(entries > URING_MAX_ENTRIES ? URING_MAX_ENTRIES : entries);
    uint32_t cq = 2 * entries;
    if (p.flags & IORING_SETUP_CQSIZE) {
        if (p.cq_entries == 0 || (p.cq_entries > 2 * URING_MAX_ENTRIES && !clamp)) {
            return -EINVAL;
        }
        cq = round_up_pow2(p.cq_entries > 2 * URING_MAX_ENTRIES ? 2 * URING_MAX_ENTRIES : p.cq_entries);
        if (cq < entries) {
            return -EINVAL;
        }
    }

    struct uring *u = kzalloc(sizeof(*u));
    if (!u) {
        return -ENOMEM;
    }
    size_t array_off = CQ_CQES + (size_t)cq * sizeof(struct io_uring_cqe);
    u->ring_pages = align_up(array_off + (size_t)entries * sizeof(uint32_t), PAGE_SIZE) / PAGE_SIZE;
    u->sqe_pages = align_up((size_t)entries * sizeof(struct io_uring_sqe), PAGE_SIZE) / PAGE_SIZE;
    u->ring_pa = alloc_pages_try(u->ring_pages);
    u->sqe_pa = u->ring_pa ? alloc_pages_try(u->sqe_pages) : 0;
    if (!u->sqe_pa) {
        if (u->ring_pa) {
            free_pages(u->ring_pa, u->ring_pages);
        }
        kfree(u);
        return -ENOMEM;
    }
    u->ring = (uint8_t *)(uintptr_t)u->ring_pa; // The direct map
    u->sqes = (struct io_uring_sqe *)(uintptr_t)u->sqe_pa;
    memset(u->ring, 0, u->ring_pages * PAGE_SIZE);
    memset(u->sqes, 0, u->sqe_pages * PAGE_SIZE);
    u->sq_entries = entries;
    u->cq_entries = cq;
    u->sq_array = (uint32_t *)(void *)(u->ring + array_off);
    u->cqes = (struct io_uring_cqe *)(void *)(u->ring + CQ_CQES);
    u->overflow_tail = &u->overflow;
    u->lock = (struct mutex)MUTEX_INIT("io_uring");
    *ring_u32(u, SQ_MASK) = entries - 1;
    *ring_u32(u, SQ_ENTRIES) = entries;
    *ring_u32(u, CQ_MASK) = cq - 1;
    *ring_u32(u, CQ_ENTRIES) = cq;

    static uint64_t next_ino = 1;
    vnode_init(&u->vn, S_IFCHR | 0600);
    u->vn.type = VNODE_CHARDEV;
    u->vn.dev = DEV_EVENT;
    u->vn.ino = (2UL << 40) + __atomic_fetch_add(&next_ino, 1, __ATOMIC_RELAXED);
    u->vn.nlink = 1;
    u->vn.ops = &uring_ops;
    struct file *f = vfs_file_from_vnode(&u->vn, O_RDWR); // Releasing it frees the ring
    if (!f) {
        uring_release(&u->vn);
        return -ENOMEM;
    }

    p.sq_entries = entries;
    p.cq_entries = cq;
    p.features = IORING_FEAT_SINGLE_MMAP | IORING_FEAT_NODROP | IORING_FEAT_SUBMIT_STABLE | IORING_FEAT_RW_CUR_POS;
    p.sq_off = (struct io_sqring_offsets){.head = SQ_HEAD, .tail = SQ_TAIL, .ring_mask = SQ_MASK,
                                          .ring_entries = SQ_ENTRIES, .flags = SQ_FLAGS,
                                          .dropped = SQ_DROPPED, .array = (uint32_t)array_off};
    p.cq_off = (struct io_cqring_offsets){.head = CQ_HEAD, .tail = CQ_TAIL, .ring_mask = CQ_MASK,
                                          .ring_entries = CQ_ENTRIES, .overflow = CQ_OVERFLOW,
                                          .cqes = CQ_CQES, .flags = CQ_FLAGS};
    if (!copy_to_user(cur->root_pt, params_va, &p, sizeof(p))) {
        vfs_close(f);
        return -EFAULT;
    }
    int fd = proc_fd_alloc_flags(cur, f, FD_CLOEXEC); // As Linux: close-on-exec
    if (fd < 0) {
        vfs_close(f);
    }
    return fd;
}
