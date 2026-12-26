// FILE: kernel/mm/kcov.c
// kcov: per-thread kernel PC coverage buffer (-fsanitize-coverage=trace-pc).
// Compiled without coverage, UBSAN, KASAN, or SSP instrumentation.

#include "kcov.h"
#include "kernel.h"
#include "mm.h"
#include "proc.h"
#include "smp.h"
#include "syscall.h"
#include "vfs.h"

#ifdef CONFIG_KCOV

#define KCOV_MAX_ENTRIES 65536UL

struct kcov {
    struct spinlock lock;
    int refcount;
    paddr_t pages_pa;
    size_t nr_pages;
    size_t capacity;
    struct process *owner;
    volatile bool enabled;
    bool initialized;
};

static bool kcov_ready = false;
static uint32_t kcov_active = 0;

static void kcov_put(struct kcov *kc)
{
    bool free_it = false;
    spin_lock(&kc->lock);
    kc->refcount--;
    if (kc->refcount == 0) {
        free_it = true;
    }
    spin_unlock(&kc->lock);

    if (free_it) {
        if (kc->pages_pa != 0) {
            free_pages(kc->pages_pa, kc->nr_pages);
        }
        kfree(kc);
    }
}

void kcov_init(void)
{
    kcov_ready = true;
}

bool kcov_is_enabled(void)
{
    return true;
}

static int kcov_ioctl(struct vnode *vn, unsigned long req, vaddr_t arg_va)
{
    struct kcov *kc = (struct kcov *)vn->priv;
    struct process *p = proc_current();
    if (!kc || !p) {
        return -EINVAL;
    }

    switch (req) {
    case KCOV_INIT_TRACE: {
        size_t size = (size_t)arg_va;
        if (size < 2 || size > KCOV_MAX_ENTRIES) {
            return -EINVAL;
        }
        spin_lock(&kc->lock);
        if (kc->initialized) {
            spin_unlock(&kc->lock);
            return -EBUSY;
        }
        size_t nr_pages = align_up(size * sizeof(uint64_t), PAGE_SIZE) / PAGE_SIZE;
        paddr_t pa = alloc_pages_try(nr_pages);
        if (pa == 0) {
            spin_unlock(&kc->lock);
            return -ENOMEM;
        }
        kc->pages_pa = pa;
        kc->nr_pages = nr_pages;
        kc->capacity = size;
        kc->initialized = true;
        spin_unlock(&kc->lock);
        return 0;
    }
    case KCOV_ENABLE: {
        if (arg_va != KCOV_TRACE_PC) {
            return -EINVAL;
        }
        spin_lock(&kc->lock);
        if (!kc->initialized) {
            spin_unlock(&kc->lock);
            return -EINVAL;
        }
        if (kc->owner != NULL || p->kcov != NULL) {
            spin_unlock(&kc->lock);
            return -EBUSY;
        }
        kc->refcount++;
        kc->owner = p;
        p->kcov = kc;
        __atomic_fetch_add(&kcov_active, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&kc->enabled, true, __ATOMIC_RELEASE);
        spin_unlock(&kc->lock);
        return 0;
    }
    case KCOV_DISABLE: {
        spin_lock(&kc->lock);
        if (kc->owner != p) {
            spin_unlock(&kc->lock);
            return -EINVAL;
        }
        __atomic_store_n(&kc->enabled, false, __ATOMIC_RELEASE);
        __atomic_fetch_sub(&kcov_active, 1, __ATOMIC_RELEASE);
        p->kcov = NULL;
        kc->owner = NULL;
        spin_unlock(&kc->lock);
        kcov_put(kc);
        return 0;
    }
    default:
        return -ENOTTY;
    }
}

static int kcov_get_page(struct vnode *vn, size_t index, paddr_t *out)
{
    struct kcov *kc = (struct kcov *)vn->priv;
    if (!kc) {
        return -ENXIO;
    }
    spin_lock(&kc->lock);
    if (!kc->initialized || index >= kc->nr_pages) {
        spin_unlock(&kc->lock);
        return -ENXIO;
    }
    *out = kc->pages_pa + index * PAGE_SIZE;
    page_get(*out);
    spin_unlock(&kc->lock);
    return 0;
}

static void kcov_release(struct vnode *vn)
{
    struct kcov *kc = (struct kcov *)vn->priv;
    if (kc) {
        kcov_put(kc);
    }
    kfree(vn);
}

static const struct vnode_ops kcov_inst_ops = {
    .ioctl = kcov_ioctl,
    .get_page = kcov_get_page,
    .release = kcov_release,
};

static int kcov_open(struct vnode **vn, int flags)
{
    (void)flags;
    struct kcov *kc = (struct kcov *)kzalloc(sizeof(*kc));
    if (!kc) {
        return -ENOMEM;
    }
    spin_init(&kc->lock, "kcov");
    kc->refcount = 1;

    struct vnode *inst = (struct vnode *)kzalloc(sizeof(*inst));
    if (!inst) {
        kfree(kc);
        return -ENOMEM;
    }
    vnode_init(inst, (*vn)->mode);
    inst->dev = DEV_DEVFS;
    inst->ino = (*vn)->ino;
    inst->rdev = (*vn)->rdev;
    inst->nlink = 0;
    inst->ops = &kcov_inst_ops;
    inst->priv = kc;
    vnode_put(*vn);
    *vn = inst;
    return 0;
}

static const struct vnode_ops kcov_root_ops = {
    .open = kcov_open,
};

const struct vnode_ops *kcov_dev_ops(void)
{
    return &kcov_root_ops;
}

void kcov_task_exit(struct process *p)
{
    if (!p || !p->kcov) {
        return;
    }
    struct kcov *kc = (struct kcov *)p->kcov;
    spin_lock(&kc->lock);
    if (__atomic_load_n(&kc->enabled, __ATOMIC_RELAXED)) {
        __atomic_store_n(&kc->enabled, false, __ATOMIC_RELEASE);
        __atomic_fetch_sub(&kcov_active, 1, __ATOMIC_RELEASE);
    }
    p->kcov = NULL;
    kc->owner = NULL;
    spin_unlock(&kc->lock);
    kcov_put(kc);
}

void __sanitizer_cov_trace_pc(void)
{
    if (__builtin_expect(__atomic_load_n(&kcov_active, __ATOMIC_RELAXED) == 0, 1)) {
        return;
    }
    if (!kcov_ready) {
        return;
    }
    struct cpu *c = smp_cpu();
    if (!c || c->in_irq) {
        return;
    }
    struct process *p = c->current;
    if (!p) {
        return;
    }
    struct kcov *kc = (struct kcov *)p->kcov;
    if (!kc || !__atomic_load_n(&kc->enabled, __ATOMIC_RELAXED)) {
        return;
    }
    uint64_t *area = (uint64_t *)(uintptr_t)kc->pages_pa;
    uint64_t pos = area[0] + 1;
    if (pos < kc->capacity) {
        area[pos] = (uint64_t)(uintptr_t)__builtin_return_address(0);
        area[0] = pos;
    }
}

#else

static int kcov_open_disabled(struct vnode **vn, int flags)
{
    (void)vn;
    (void)flags;
    return -ENODEV;
}

static const struct vnode_ops kcov_disabled_ops = {
    .open = kcov_open_disabled,
};

void kcov_init(void) {}
const struct vnode_ops *kcov_dev_ops(void) { return &kcov_disabled_ops; }
void kcov_task_exit(struct process *p) { (void)p; }
bool kcov_is_enabled(void) { return false; }

#endif // CONFIG_KCOV
