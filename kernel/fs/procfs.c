// FILE: kernel/fs/procfs.c
// /proc: system and process information in the Linux format used by ps, top, free, and df

#include "blk.h"
#include "kernel.h"
#include "mm.h"
#include "port.h"
#include "swap.h"
#include "proc_internal.h"
#include "sanitizer.h"
#include "smp.h"
#include "syscall.h"
#include "tty.h"
#include "vfs.h"
#include "vfs_disk.h"
#include "socket.h"

// ===== Text output =====

#define TEXT_MAX 8192UL

struct text {
    char *buf;
    size_t len;
};

static void put_char(struct text *t, char c)
{
    if (t->len < TEXT_MAX) {
        t->buf[t->len++] = c;
    }
}

static void put_str(struct text *t, const char *s)
{
    while (*s) {
        put_char(t, *s++);
    }
}

static void put_num(struct text *t, uint64_t v)
{
    char digits[20];
    int n = 0;
    do {
        digits[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n > 0) {
        put_char(t, digits[--n]);
    }
}

// Append `label`, a number, and `end`.
static void put_field(struct text *t, const char *label, uint64_t v, const char *end)
{
    put_str(t, label);
    put_num(t, v);
    put_str(t, end);
}

// Append v / 100 with two decimals.
static void put_hundredths(struct text *t, uint64_t v, const char *end)
{
    put_num(t, v / 100);
    put_char(t, '.');
    put_char(t, (char)('0' + v / 10 % 10));
    put_char(t, (char)('0' + v % 10));
    put_str(t, end);
}

// ===== System files =====

static uint64_t to_ticks(uint64_t timebase_units)
{
    return timebase_units / ARCH_TICK_INTERVAL;
}

static void show_meminfo(struct text *t)
{
    uint64_t total = pmm_total_pages() * (PAGE_SIZE / 1024);
    uint64_t avail = pmm_free_pages() * (PAGE_SIZE / 1024);
    put_field(t, "MemTotal:       ", total, " kB\n");
    put_field(t, "MemFree:        ", avail, " kB\n");
    uint64_t cached = vfs_page_cache_size() * (PAGE_SIZE / 1024);
    put_field(t, "MemAvailable:   ", mm_mem_available_pages() * (PAGE_SIZE / 1024), " kB\n");
    put_field(t, "Buffers:        0 kB\nCached:         ", cached, " kB\n");
    put_field(t, "Shmem:          ", tmpfs_used_pages() * (PAGE_SIZE / 1024), " kB\n");
    struct swap_stats ss;
    swap_get_stats(&ss);
    uint64_t swap_total_kb = ss.disk_total_pages * (PAGE_SIZE / 1024);
    uint64_t swap_free_kb = (ss.disk_total_pages >= ss.disk_used_pages
                                 ? ss.disk_total_pages - ss.disk_used_pages
                                 : 0) *
                            (PAGE_SIZE / 1024);
    put_field(t, "SwapTotal:      ", swap_total_kb, " kB\n");
    put_field(t, "SwapFree:       ", swap_free_kb, " kB\n");
    put_str(t, "SReclaimable:   0 kB\n");
    put_field(t, "Slab:           ", kheap_pages() * (PAGE_SIZE / 1024), " kB\n");
}

static void show_uptime(struct text *t)
{
    uint64_t idle = 0;
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        idle += smp_cpu_by_id(h)->time_idle;
    }
    put_hundredths(t, timer_ticks(), " ");
    put_hundredths(t, to_ticks(idle), "\n");
}

static void put_cpu(struct text *t, uint64_t user, uint64_t sys, uint64_t idle)
{
    put_field(t, " ", to_ticks(user), " 0 ");
    put_num(t, to_ticks(sys));
    put_field(t, " ", to_ticks(idle), " 0 0 0 0 0 0\n");
}

static void show_stat(struct text *t)
{
    uint64_t user = 0;
    uint64_t sys = 0;
    uint64_t idle = 0;
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        const struct cpu *c = smp_cpu_by_id(h);
        user += c->time_user;
        sys += c->time_sys;
        idle += c->time_idle;
    }
    put_str(t, "cpu ");
    put_cpu(t, user, sys, idle);
    int n = 0;
    for (uint64_t h = 0; h < SMP_MAX_HARTS; h++) {
        const struct cpu *c = smp_cpu_by_id(h);
        if (c->online) {
            put_field(t, "cpu", (uint64_t)n++, "");
            put_cpu(t, c->time_user, c->time_sys, c->time_idle);
        }
    }
    struct sched_info info;
    sched_get_info(&info);
    put_field(t, "ctxt ", info.context_switches, "\n");
    put_field(t, "btime ", realtime_ns() / 1000000000UL - timer_ticks() / 100, "\n");
    put_field(t, "processes ", info.forks, "\n");
    put_field(t, "procs_running ", (uint64_t)info.running, "\nprocs_blocked 0\n");
}

static void show_loadavg(struct text *t)
{
    struct sched_info info;
    sched_get_info(&info);
    for (int i = 0; i < 3; i++) {
        put_hundredths(t, info.load[i] * 100 / LOAD_SCALE, " ");
    }
    put_num(t, (uint64_t)info.running);
    put_field(t, "/", (uint64_t)info.total, " ");
    put_field(t, "", (uint64_t)info.last_pid, "\n");
}

static void show_cpuinfo(struct text *t)
{
    // What the CPU offers, from the same bits as AT_HWCAP
    uint64_t hwcap = ARCH_HWCAP;
    for (int i = 0; i < smp_online_count(); i++) {
#if defined(__riscv)
        put_field(t, "processor\t: ", (uint64_t)i, "\nisa\t\t: rv64imafdc");
        put_str(t, (hwcap & (1UL << 21)) ? "v\nmmu\t\t: sv39\n\n" : "\nmmu\t\t: sv39\n\n");
#else
        put_field(t, "processor\t: ", (uint64_t)i, "\nFeatures\t:");
        put_str(t, (hwcap & 1) ? " fp" : "");
        put_str(t, (hwcap & 2) ? " asimd" : "");
        put_str(t, "\nCPU architecture: 8\n\n");
#endif
    }
}

static void show_version(struct text *t)
{
    put_str(t, "vOS version " VOS_RELEASE " (" ARCH_NAME ") " VOS_VERSION "\n");
}

static void show_filesystems(struct text *t)
{
    put_str(t, "\tvfs\nnodev\ttmpfs\nnodev\tdevfs\nnodev\tproc\n");
}

static void show_mounts(struct text *t)
{
    ssize_t n = vfs_show_mounts(t->buf + t->len, TEXT_MAX - t->len);
    t->len += n > 0 ? (size_t)n : 0;
}

// ===== Process files (proc_lock held) =====

static char state_letter(const struct process *p)
{
    if (p->group->dead) {
        return 'Z';
    }
    if (p->ptrace_stopped) {
        return 't';
    }
    if (p->group->stopped || p->group->pressure_frozen) {
        return 'T'; // Or suspended for memory
    }
    for_each_proc(q) {
        if (q->group == p->group &&
            (q->state == PROC_RUNNING || q->state == PROC_RUNNABLE)) {
            return 'R';
        }
    }
    return 'S';
}

static void memory_usage(const struct proc_group *g, size_t *mapped, size_t *resident)
{
    *mapped = *resident = 0;
    if (g->mm) {
        mm_usage(g->mm, mapped, resident);
    }
}

static void show_pid_stat(struct text *t, struct process *p)
{
    const struct proc_group *g = p->group;
    put_field(t, "", (uint64_t)p->tgid, " (");
    put_str(t, g->comm);
    put_str(t, ") ");
    put_char(t, state_letter(p));
    put_field(t, " ", (uint64_t)p->parent_pid, " ");
    put_field(t, "", (uint64_t)g->pgid, " ");
    put_field(t, "", (uint64_t)g->sid, " ");
    uint64_t rdev = 0;
    int fg_pgid = 0;
    if (!g->no_ctty) {
        tty_of_session(g->sid, &rdev, &fg_pgid);
    }
    put_field(t, "", rdev, " ");
    put_field(t, "", (uint64_t)fg_pgid, " 0 0 0 0 0 ");
    put_field(t, "", to_ticks(g->utime), " ");
    put_field(t, "", to_ticks(g->stime), " ");
    put_field(t, "", to_ticks(g->cutime), " ");
    put_field(t, "", to_ticks(g->cstime), " ");
    put_field(t, "", (uint64_t)(20 + p->nice), p->nice < 0 ? " -" : " ");
    put_field(t, "", (uint64_t)(p->nice < 0 ? -p->nice : p->nice), " ");
    put_field(t, "", (uint64_t)g->live, " 0 ");
    put_field(t, "", g->start_tick, " ");
    size_t mapped;
    size_t resident;
    memory_usage(g, &mapped, &resident);
    put_field(t, "", mapped * PAGE_SIZE, " ");
    put_field(t, "", resident, " 18446744073709551615 0 0 0 0 0 ");
    put_field(t, "", p->pending.set | g->pending.set, " ");
    put_field(t, "", p->sig_mask, " 0 0 0 0 0 17 0 0 0 0 0 0\n");
}

static void show_pid_status(struct text *t, struct process *p)
{
    const struct proc_group *g = p->group;
    put_str(t, "Name:\t");
    put_str(t, g->comm);
    put_str(t, "\nState:\t");
    char state = state_letter(p);
    put_char(t, state);
    put_str(t, state == 'R' ? " (running)" : state == 'S' ? " (sleeping)" : state == 'T' ? " (stopped)"
             : state == 't' ? " (tracing stop)" : " (zombie)");
    put_field(t, "\nTgid:\t", (uint64_t)p->tgid, "\n");
    put_field(t, "Pid:\t", (uint64_t)p->pid, "\n");
    put_field(t, "PPid:\t", (uint64_t)p->parent_pid, "\n");
    put_field(t, "TracerPid:\t", (uint64_t)p->tracer, "\n");
    const uint32_t ids[2][3] = {{g->uid, g->euid, g->suid}, {g->gid, g->egid, g->sgid}};
    for (int i = 0; i < 2; i++) {
        put_field(t, i == 0 ? "Uid:\t" : "Gid:\t", ids[i][0], "\t");
        put_field(t, "", ids[i][1], "\t");
        put_field(t, "", ids[i][2], "\t");
        put_field(t, "", ids[i][1], "\n");
    }
    size_t mapped;
    size_t resident;
    memory_usage(g, &mapped, &resident);
    put_field(t, "VmSize:\t", mapped * (PAGE_SIZE / 1024), " kB\n");
    put_field(t, "VmRSS:\t", resident * (PAGE_SIZE / 1024), " kB\n");
    put_field(t, "Threads:\t", (uint64_t)g->live, "\n");
    // This thread's (the main thread's under /proc/PID): see docs/qos.md
    put_str(t, "Qos:\t");
    put_str(t, qos_name(sched_qos_effective(p)));
    put_str(t, "\nQosRequested:\t");
    put_str(t, qos_name(p->qos));
    put_str(t, p->nice < 0 ? "\nNice:\t-" : "\nNice:\t");
    put_field(t, "", (uint64_t)(p->nice < 0 ? -p->nice : p->nice), "\n");
}

static void show_pid_statm(struct text *t, struct process *p)
{
    size_t mapped;
    size_t resident;
    memory_usage(p->group, &mapped, &resident);
    put_field(t, "", mapped, " ");
    put_field(t, "", resident, " 0 0 0 0 0\n");
}

static void show_pid_comm(struct text *t, struct process *p)
{
    put_str(t, p->group->comm);
    put_char(t, '\n');
}

static void show_pid_cmdline(struct text *t, struct process *p)
{
    for (size_t i = 0; i < p->group->cmdline_len; i++) {
        put_char(t, p->group->cmdline[i]);
    }
}

static void show_pid_auxv(struct text *t, struct process *p)
{
    const uint8_t *bytes = (const uint8_t *)p->group->auxv;
    for (size_t i = 0; i < p->group->auxv_words * sizeof(uint64_t); i++) {
        put_char(t, (char)bytes[i]);
    }
}

static void show_pid_exe(struct text *t, struct process *p)
{
    put_str(t, p->group->exe_path ? p->group->exe_path : "");
}

// ===== Nodes =====

struct proc_file {
    const char *name;
    uint32_t mode;
    void (*show)(struct text *t);
    void (*show_pid)(struct text *t, struct process *p);
};

static const struct proc_file system_files[] = {
    {"meminfo", S_IFREG | 0444, show_meminfo, NULL},
    {"uptime", S_IFREG | 0444, show_uptime, NULL},
    {"stat", S_IFREG | 0444, show_stat, NULL},
    {"loadavg", S_IFREG | 0444, show_loadavg, NULL},
    {"cpuinfo", S_IFREG | 0444, show_cpuinfo, NULL},
    {"version", S_IFREG | 0444, show_version, NULL},
    {"filesystems", S_IFREG | 0444, show_filesystems, NULL},
    {"mounts", S_IFREG | 0444, show_mounts, NULL},
};

// "cwd" has no generator because its path needs the VFS, not the process table.
static const struct proc_file pid_files[] = {
    {"stat", S_IFREG | 0444, NULL, show_pid_stat},
    {"status", S_IFREG | 0444, NULL, show_pid_status},
    {"statm", S_IFREG | 0444, NULL, show_pid_statm},
    {"comm", S_IFREG | 0444, NULL, show_pid_comm},
    {"cmdline", S_IFREG | 0444, NULL, show_pid_cmdline},
    {"mounts", S_IFREG | 0444, show_mounts, NULL},
    {"exe", S_IFLNK | 0777, NULL, show_pid_exe},
    {"cwd", S_IFLNK | 0777, NULL, NULL},
    {"fd", S_IFDIR | 0500, NULL, NULL},
    {"maps", S_IFREG | 0444, NULL, NULL},
    {"mem", S_IFREG | 0600, NULL, NULL},
    {"task", S_IFDIR | 0555, NULL, NULL},
    {"auxv", S_IFREG | 0400, NULL, show_pid_auxv},
};
#define PID_FD   8
#define PID_MAPS 9
#define PID_MEM  10
#define PID_TASK 11

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

// /proc/net, generated by the network stack. vos_loss (root may write it) drops that many TCP
// segments per thousand, for tests of retransmission.
static const struct {
    const char *name;
    uint32_t mode;
} net_files[] = {
    {"dev", S_IFREG | 0444},
    {"route", S_IFREG | 0444},
    {"tcp", S_IFREG | 0444},
    {"udp", S_IFREG | 0444},
    {"vos_loss", S_IFREG | 0644},
};

static const struct proc_file vos_files[] = {
    {"sanitizers", S_IFREG | 0644, NULL, NULL},
    {"asid", S_IFREG | 0644, NULL, NULL},
    {"blk", S_IFREG | 0444, NULL, NULL},
    {"fs", S_IFREG | 0444, NULL, NULL},
    {"mm", S_IFREG | 0644, NULL, NULL},
    {"mempressure", S_IFREG | 0444, NULL, NULL},
    {"ports", S_IFREG | 0444, NULL, NULL},
};

// A node is identified by its process (0 for system files) and file. Nodes come from a pool and
// are recycled once nobody has them open, so an open file never changes identity.
#define FILE_DIR  0xffffU // The directory of a process
#define FILE_SELF 0xfffeU // The "self" symlink
#define FILE_NET  0xfffdU // The "net" directory
#define FILE_VOS  0xfffcU // The "vos" directory
#define FILE_VOS0 0x40U   // Its first file
#define FILE_NET0 0x80U   // First file in "net"
#define FILE_FD0  0x100U  // Link of descriptor 0 in the "fd" directory; others follow
#define NODE_MAX  1024

struct proc_node {
    struct vnode vn;
    int pid;
    uint32_t file;
    bool used;
};

static struct proc_node *nodes;
static size_t next_victim;
static struct vnode *proc_root;
static struct spinlock proc_node_lock = SPINLOCK_INIT("procfs_nodes");

static const struct vnode_ops proc_file_ops;
static const struct vnode_ops proc_root_ops;
static const struct vnode_ops proc_fd_ops;
static const struct vnode_ops proc_pid_ops;
static const struct vnode_ops proc_net_ops;
static const struct vnode_ops proc_vos_ops;
static const struct vnode_ops proc_task_ops;

// A process, or one of its threads
static struct process *find_locked(int pid)
{
    struct process *p = proc_find_locked(pid);
    return p ? p : proc_find_task_locked(pid);
}

static struct proc_node *node_of(struct vnode *vn)
{
    return (struct proc_node *)vn->priv;
}

static uint64_t node_ino(int pid, uint32_t file)
{
    return ((uint64_t)pid << 16 | file) + 2;
}

static struct vnode *get_node(int pid, uint32_t file, uint32_t mode)
{
    struct proc_node *n = NULL;
    spin_lock(&proc_node_lock);
    for (size_t i = 0; i < NODE_MAX && !n; i++) {
        if (nodes[i].used && nodes[i].pid == pid && nodes[i].file == file) {
            n = &nodes[i];
        }
    }
    for (size_t i = 0; i < NODE_MAX && !n; i++) {
        struct proc_node *c = &nodes[next_victim++ % NODE_MAX];
        if (!c->used || c->vn.refcount == 1) {
            memset(c, 0, sizeof(*c));
            vnode_init(&c->vn, mode);
            c->used = true;
            c->pid = pid;
            c->file = file;
            c->vn.priv = c;
            c->vn.dev = DEV_PROC;
            c->vn.ino = node_ino(pid, file);
            c->vn.nlink = c->vn.type == VNODE_DIR ? 2 : 1;
            c->vn.ops = c->vn.type != VNODE_DIR ? &proc_file_ops
                        : file == FILE_DIR  ? &proc_pid_ops
                        : file == FILE_NET  ? &proc_net_ops
                        : file == FILE_VOS  ? &proc_vos_ops
                        : file == PID_TASK  ? &proc_task_ops
                                            : &proc_fd_ops;
            n = c;
        }
    }
    spin_unlock(&proc_node_lock);
    if (n && pid != 0) { // Show the process's owner
        spin_lock(&proc_lock);
        struct process *p = find_locked(pid);
        if (p) {
            n->vn.uid = p->group->euid;
            n->vn.gid = p->group->egid;
        }
        spin_unlock(&proc_lock);
    }
    return n ? &n->vn : NULL;
}

static bool process_exists(int pid)
{
    spin_lock(&proc_lock);
    bool found = find_locked(pid) != NULL;
    spin_unlock(&proc_lock);
    return found;
}

// The vnode behind a descriptor of a process, referenced, or NULL
static struct vnode *get_fd_vnode(int pid, int fd)
{
    struct vnode *vn = NULL;
    spin_lock(&proc_lock);
    struct process *p = find_locked(pid);
    if (p) {
        spin_lock(&p->group->lock);
        struct proc_group *g = p->group;
        vn = fd < g->fd_cap && g->fds[fd] ? vnode_get(g->fds[fd]->vnode) : NULL;
        spin_unlock(&p->group->lock);
    }
    spin_unlock(&proc_lock);
    return vn;
}

// Terminals and directories show their path, which ttyname() relies on. Anything else refers to
// /dev/fd, so that opening the link works.
static void show_fd(struct text *t, struct vnode *vn, int fd)
{
    char *path = (char *)kmalloc(VFS_PATH_MAX);
    size_t len = tty_name(vn, path);
    path[len] = '\0';
    if (len == 0 && vn->type == VNODE_DIR && vfs_dir_path(vn, path, VFS_PATH_MAX) <= 0) {
        path[0] = '\0';
    }
    if (len == 0 && vn->type == VNODE_FILE && vn->path) { // Where it was opened; memfds have a name
        size_t n = 0;
        while (vn->path[n] && n + 1 < VFS_PATH_MAX) {
            path[n] = vn->path[n];
            n++;
        }
        path[n] = '\0';
    }
    if (path[0]) {
        put_str(t, path);
    } else {
        put_field(t, "/dev/fd/", (uint64_t)fd, "");
    }
    kfree(path);
}

// Where a process's executable and working directory are, like its descriptors, is for its owner
// and root. A set-user-ID process belongs to the user it runs as as well.
static bool may_inspect_locked(const struct process *p)
{
    const struct proc_group *me = proc_current()->group;
    return me->euid == 0 || (me->euid == p->group->uid && me->euid == p->group->euid);
}

static ssize_t proc_read(struct vnode *vn, size_t offset, void *buf, size_t len, int flags)
{
    (void)flags;
    const struct proc_node *n = node_of(vn);
    struct text t = {.buf = (char *)kmalloc(TEXT_MAX)};
    ssize_t err = 0;
    if (n->file == FILE_SELF) {
        put_num(&t, (uint64_t)proc_current()->tgid);
    } else if (n->pid == 0 && n->file == FILE_VOS0) {
        t.len = sanitizer_proc_status(t.buf, TEXT_MAX);
    } else if (n->pid == 0 && n->file == FILE_VOS0 + 1) {
        t.len = vmm_asid_proc_status(t.buf, TEXT_MAX);
    } else if (n->pid == 0 && n->file == FILE_VOS0 + 2) {
        t.len = blk_proc_status(t.buf, TEXT_MAX);
    } else if (n->pid == 0 && n->file == FILE_VOS0 + 3) {
        t.len = vfs_disk_proc_status(t.buf, TEXT_MAX);
    } else if (n->pid == 0 && n->file == FILE_VOS0 + 4) {
        t.len = mm_proc_status(t.buf, TEXT_MAX);
    } else if (n->pid == 0 && n->file == FILE_VOS0 + 5) {
        t.len = mm_mempressure_status(t.buf, TEXT_MAX);
    } else if (n->pid == 0 && n->file == FILE_VOS0 + 6) {
        t.len = port_proc_status(t.buf, TEXT_MAX);
    } else if (n->pid == 0 && n->file >= FILE_NET0 && n->file < FILE_FD0) {
        ssize_t got = net_proc_show(net_files[n->file - FILE_NET0].name, t.buf, TEXT_MAX);
        if (got < 0) {
            err = got;
        } else {
            t.len = (size_t)got;
        }
    } else if (n->pid != 0 && n->file == PID_MEM) {
        kfree(t.buf);
        return proc_mem_access(n->pid, offset, buf, len, false);
    } else if (n->pid != 0 && n->file == PID_MAPS) {
        spin_lock(&proc_lock);
        struct process *p = find_locked(n->pid);
        struct mm *mm = p && p->group->mm && may_inspect_locked(p) ? p->group->mm : NULL;
        char exe[128] = {0};
        if (mm) {
            mm_get(mm);
            for (size_t i = 0; p->group->exe_path && p->group->exe_path[i] && i < sizeof(exe) - 1; i++) {
                exe[i] = p->group->exe_path[i];
            }
        }
        spin_unlock(&proc_lock);
        if (mm) {
            t.len = mm_maps(mm, t.buf, TEXT_MAX, exe);
            mm_destroy(mm);
        } else {
            err = p ? -EACCES : -ESRCH;
        }
    } else if (n->file >= FILE_FD0) {
        int fd = (int)(n->file - FILE_FD0);
        struct vnode *target = get_fd_vnode(n->pid, fd);
        if (target) {
            show_fd(&t, target, fd);
            vnode_put(target);
        } else {
            err = -ENOENT;
        }
    } else {
        const struct proc_file *pf = n->pid ? &pid_files[n->file] : &system_files[n->file];
        struct vnode *cwd = NULL;
        if (pf->show) {
            pf->show(&t);
        } else {
            spin_lock(&proc_lock);
            struct process *p = find_locked(n->pid);
            if (!p) {
                err = -ESRCH;
            } else if (vn->type == VNODE_SYMLINK && !may_inspect_locked(p)) {
                err = -EACCES; // exe and cwd
            } else if (pf->show_pid) {
                pf->show_pid(&t, p);
            } else if (p->group->cwd) {
                spin_lock(&p->group->lock);
                cwd = p->group->cwd ? vnode_get(p->group->cwd) : NULL;
                spin_unlock(&p->group->lock);
            }
            spin_unlock(&proc_lock);
        }
        if (cwd) {
            char *path = (char *)kmalloc(VFS_PATH_MAX);
            put_str(&t, vfs_dir_path(cwd, path, VFS_PATH_MAX) > 0 ? path : "(deleted)");
            kfree(path);
            vnode_put(cwd);
        } else if (err == 0 && t.len == 0 && vn->type == VNODE_SYMLINK) {
            put_char(&t, '/');
        }
    }
    size_t count = 0;
    if (err == 0 && offset < t.len) {
        count = t.len - offset < len ? t.len - offset : len;
        memcpy(buf, t.buf + offset, count);
    }
    kfree(t.buf);
    return err != 0 ? err : (ssize_t)count;
}

static struct vnode *pid_lookup(struct vnode *dir, const char *name)
{
    int pid = node_of(dir)->pid;
    for (uint32_t i = 0; i < COUNT(pid_files); i++) {
        if (strcmp(pid_files[i].name, name) == 0 && process_exists(pid)) {
            return get_node(pid, i, pid_files[i].mode);
        }
    }
    return NULL;
}

static ssize_t pid_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    size_t used = 0;
    int pid = node_of(dir)->pid;
    for (; *offset < COUNT(pid_files) && process_exists(pid); (*offset)++) {
        const struct proc_file *f = &pid_files[*offset];
        size_t n = 0;
        while (f->name[n]) {
            n++;
        }
        if (!vfs_emit_dirent(buf, len, &used, node_ino(pid, (uint32_t)*offset), (int64_t)*offset + 1,
                             f->mode, f->name, n)) {
            break;
        }
    }
    return (ssize_t)used;
}

static struct vnode *fd_lookup(struct vnode *dir, const char *name)
{
    int pid = node_of(dir)->pid;
    int fd = 0;
    const char *p = name;
    while (*p >= '0' && *p <= '9' && fd < PROC_MAX_FDS) {
        fd = fd * 10 + (*p++ - '0');
    }
    if (*p || p == name || (name[0] == '0' && name[1]) || fd >= PROC_MAX_FDS) {
        return NULL;
    }
    struct vnode *target = get_fd_vnode(pid, fd);
    if (!target) {
        return NULL;
    }
    vnode_put(target);
    return get_node(pid, FILE_FD0 + (uint32_t)fd, S_IFLNK | 0700);
}

static ssize_t fd_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    size_t used = 0;
    int pid = node_of(dir)->pid;
    for (; *offset < PROC_MAX_FDS; (*offset)++) {
        int fd = (int)*offset;
        struct vnode *target = get_fd_vnode(pid, fd);
        if (!target) {
            continue;
        }
        vnode_put(target);
        char digits[12];
        struct text t = {.buf = digits};
        put_num(&t, (uint64_t)fd);
        if (!vfs_emit_dirent(buf, len, &used, node_ino(pid, FILE_FD0 + (uint32_t)fd), fd + 1, S_IFLNK,
                             digits, t.len)) {
            break;
        }
    }
    return (ssize_t)used;
}

static struct vnode *task_lookup(struct vnode *dir, const char *name)
{
    int tgid = node_of(dir)->pid;
    int tid = 0;
    const char *c = name;
    while (*c >= '0' && *c <= '9' && tid < 100000000) {
        tid = tid * 10 + (*c++ - '0');
    }
    spin_lock(&proc_lock);
    struct process *p = *c == '\0' && name[0] != '0' ? find_locked(tid) : NULL;
    bool ok = p && p->tgid == tgid;
    spin_unlock(&proc_lock);
    return ok ? get_node(tid, FILE_DIR, S_IFDIR | 0555) : NULL;
}

// Offsets are thread IDs + 1, so listing resumes in the right place.
bool procfs_is_mem(const struct vnode *vn)
{
    const struct proc_node *n = node_of((struct vnode *)(uintptr_t)vn);
    return vn->ops == &proc_file_ops && n->pid != 0 && n->file == PID_MEM;
}

static ssize_t task_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    int tgid = node_of(dir)->pid;
    size_t used = 0;
    for (;;) {
        int next = 0;
        spin_lock(&proc_lock);
        for_each_proc(p) {
            if (p->tgid == tgid && p->group && p->state != PROC_UNUSED && p->state != PROC_ZOMBIE_THREAD &&
                (size_t)p->pid >= *offset && (next == 0 || p->pid < next)) {
                next = p->pid;
            }
        }
        spin_unlock(&proc_lock);
        if (next == 0) {
            break;
        }
        char digits[12];
        struct text t = {.buf = digits};
        put_num(&t, (uint64_t)next);
        if (!vfs_emit_dirent(buf, len, &used, node_ino(next, FILE_DIR), next + 1, S_IFDIR, digits, t.len)) {
            break;
        }
        *offset = (size_t)next + 1;
    }
    return (ssize_t)used;
}

static ssize_t proc_write(struct vnode *vn, size_t offset, const void *buf, size_t len, int flags)
{
    (void)offset;
    (void)flags;
    const struct proc_node *n = node_of(vn);
    if (n->pid != 0 && n->file == PID_MEM) {
        return proc_mem_access(n->pid, offset, (void *)(uintptr_t)buf, len, true);
    }
    if (n->pid == 0 && n->file == FILE_VOS0) {
        if (proc_current()->group->euid != 0) {
            return -EPERM;
        }
        return sanitizer_proc_command((const char *)buf, len);
    }
    if (n->pid == 0 && n->file == FILE_VOS0 + 1) {
        if (proc_current()->group->euid != 0) {
            return -EPERM;
        }
        return vmm_asid_proc_command((const char *)buf, len);
    }
    if (n->pid == 0 && n->file == FILE_VOS0 + 4) {
        if (proc_current()->group->euid != 0) {
            return -EPERM;
        }
        return mm_proc_control((const char *)buf, len);
    }
    if (n->pid != 0 || n->file != FILE_NET0 + 4) { // Only vos_loss
        return -EACCES;
    }
    if (proc_current()->group->euid != 0) {
        return -EPERM;
    }
    uint32_t v = 0;
    const char *c = (const char *)buf;
    size_t i = 0;
    for (; i < len && c[i] >= '0' && c[i] <= '9'; i++) {
        v = v * 10 + (uint32_t)(c[i] - '0');
    }
    if (i == 0 || v > 1000) {
        return -EINVAL;
    }
    net_set_loss(v);
    return (ssize_t)len;
}

static struct vnode *net_lookup(struct vnode *dir, const char *name)
{
    (void)dir;
    for (uint32_t i = 0; i < COUNT(net_files); i++) {
        if (strcmp(net_files[i].name, name) == 0) {
            return get_node(0, FILE_NET0 + i, net_files[i].mode);
        }
    }
    return NULL;
}

static ssize_t net_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    (void)dir;
    size_t used = 0;
    for (; *offset < COUNT(net_files); (*offset)++) {
        const char *name = net_files[*offset].name;
        size_t n = 0;
        while (name[n]) {
            n++;
        }
        if (!vfs_emit_dirent(buf, len, &used, node_ino(0, FILE_NET0 + (uint32_t)*offset), (int64_t)*offset + 1,
                             net_files[*offset].mode, name, n)) {
            break;
        }
    }
    return (ssize_t)used;
}

static struct vnode *vos_lookup(struct vnode *dir, const char *name)
{
    (void)dir;
    for (uint32_t i = 0; i < COUNT(vos_files); i++) {
        if (strcmp(vos_files[i].name, name) == 0) {
            return get_node(0, FILE_VOS0 + i, vos_files[i].mode);
        }
    }
    return NULL;
}

static ssize_t vos_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    (void)dir;
    size_t used = 0;
    for (; *offset < COUNT(vos_files); (*offset)++) {
        const char *name = vos_files[*offset].name;
        size_t n = 0;
        while (name[n]) {
            n++;
        }
        if (!vfs_emit_dirent(buf, len, &used, node_ino(0, FILE_VOS0 + (uint32_t)*offset), (int64_t)*offset + 1,
                             vos_files[*offset].mode, name, n)) {
            break;
        }
    }
    return (ssize_t)used;
}

static struct vnode *root_lookup(struct vnode *dir, const char *name)
{
    (void)dir;
    if (strcmp(name, "self") == 0) {
        return get_node(0, FILE_SELF, S_IFLNK | 0777);
    }
    if (strcmp(name, "net") == 0) {
        return get_node(0, FILE_NET, S_IFDIR | 0555);
    }
    if (strcmp(name, "vos") == 0) {
        return get_node(0, FILE_VOS, S_IFDIR | 0555);
    }
    for (uint32_t i = 0; i < COUNT(system_files); i++) {
        if (strcmp(system_files[i].name, name) == 0) {
            return get_node(0, i, system_files[i].mode);
        }
    }
    int pid = 0;
    const char *p = name;
    while (*p >= '0' && *p <= '9' && pid < 100000000) {
        pid = pid * 10 + (*p++ - '0');
    }
    return *p == '\0' && name[0] != '0' && process_exists(pid) ? get_node(pid, FILE_DIR, S_IFDIR | 0555) : NULL;
}

// Offsets: 0 is "self", then the system files, then ROOT_PIDS + pid for each process.
#define ROOT_PIDS 256

static ssize_t root_getdents64(struct vnode *dir, size_t *offset, void *buf, size_t len)
{
    (void)dir;
    size_t used = 0;
    if (*offset == 0) {
        if (!vfs_emit_dirent(buf, len, &used, node_ino(0, FILE_SELF), 1, S_IFLNK, "self", 4)) {
            return -EINVAL;
        }
        *offset = 1;
    }
    for (; *offset <= COUNT(system_files); (*offset)++) {
        const struct proc_file *f = &system_files[*offset - 1];
        size_t n = 0;
        while (f->name[n]) {
            n++;
        }
        if (!vfs_emit_dirent(buf, len, &used, node_ino(0, (uint32_t)*offset - 1), (int64_t)*offset + 1,
                             f->mode, f->name, n)) {
            return (ssize_t)used;
        }
    }
    if (*offset == COUNT(system_files) + 1) {
        if (!vfs_emit_dirent(buf, len, &used, node_ino(0, FILE_NET), (int64_t)*offset + 1, S_IFDIR, "net", 3)) {
            return (ssize_t)used;
        }
        (*offset)++;
    }
    if (*offset == COUNT(system_files) + 2) {
        if (!vfs_emit_dirent(buf, len, &used, node_ino(0, FILE_VOS), (int64_t)*offset + 1, S_IFDIR, "vos", 3)) {
            return (ssize_t)used;
        }
        (*offset)++;
    }
    if (*offset < ROOT_PIDS) {
        *offset = ROOT_PIDS;
    }
    for (;;) {
        // Report processes in ascending order of PID.
        int next = 0;
        spin_lock(&proc_lock);
        for_each_proc(p) {
            if (p->state != PROC_UNUSED && !p->is_thread && p->group &&
                p->tgid > (int)(*offset - ROOT_PIDS) && (next == 0 || p->tgid < next)) {
                next = p->tgid;
            }
        }
        spin_unlock(&proc_lock);
        if (next == 0) {
            return (ssize_t)used;
        }
        char digits[12];
        struct text t = {.buf = digits};
        put_num(&t, (uint64_t)next);
        if (!vfs_emit_dirent(buf, len, &used, node_ino(next, FILE_DIR), ROOT_PIDS + next, S_IFDIR,
                             digits, t.len)) {
            return (ssize_t)used;
        }
        *offset = (size_t)(ROOT_PIDS + next);
    }
}

static bool root_name_of(struct vnode *dir, const struct vnode *child, char name[VFS_NAME_MAX + 1])
{
    (void)dir;
    if (child->dev != DEV_PROC || child->type != VNODE_DIR) {
        return false;
    }
    const struct proc_node *n = (const struct proc_node *)child->priv;
    if (n->file == FILE_NET) {
        strcpy(name, "net");
        return true;
    }
    if (n->file == FILE_VOS) {
        strcpy(name, "vos");
        return true;
    }
    struct text t = {.buf = name};
    put_num(&t, (uint64_t)n->pid);
    name[t.len] = '\0';
    return true;
}

static short proc_poll(struct vnode *vn, int flags, short events)
{
    (void)flags;
    const struct proc_node *n = node_of(vn);
    if (n->pid == 0 && n->file == FILE_VOS0 + 5) {
        return mm_mempressure_poll(events);
    }
    return (short)(events & (POLLIN | POLLOUT));
}

static const struct vnode_ops proc_file_ops = {.read = proc_read, .write = proc_write, .poll = proc_poll};
static const struct vnode_ops proc_net_ops = {.lookup = net_lookup, .getdents64 = net_getdents64};
static const struct vnode_ops proc_vos_ops = {.lookup = vos_lookup, .getdents64 = vos_getdents64};
static const struct vnode_ops proc_pid_ops = {.lookup = pid_lookup, .getdents64 = pid_getdents64};
static const struct vnode_ops proc_fd_ops = {.lookup = fd_lookup, .getdents64 = fd_getdents64};
static const struct vnode_ops proc_task_ops = {.lookup = task_lookup, .getdents64 = task_getdents64};
static const struct vnode_ops proc_root_ops = {
    .lookup = root_lookup,
    .getdents64 = root_getdents64,
    .name_of = root_name_of,
};

struct vnode *procfs_create_root(void)
{
    if (!nodes) { // Mounts of procfs share the nodes; each has its own root
        nodes = (struct proc_node *)(uintptr_t)alloc_pages(
            align_up(NODE_MAX * sizeof(struct proc_node), PAGE_SIZE) / PAGE_SIZE);
    }
    proc_root = (struct vnode *)kzalloc(sizeof(struct vnode));
    vnode_init(proc_root, S_IFDIR | 0555);
    proc_root->dev = DEV_PROC;
    proc_root->ino = 1;
    proc_root->nlink = 2;
    proc_root->ops = &proc_root_ops;
    return proc_root;
}
