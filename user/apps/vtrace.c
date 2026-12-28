// FILE: user/apps/vtrace.c
// vtrace: record the kernel's tracepoints (/dev/trace) and write them as Chrome trace JSON,
// which chrome://tracing, ui.perfetto.dev, and speedscope open as a timeline.
//
//   vtrace record [-o FILE] [-e EVENTS] [-s SECONDS] [-- COMMAND [ARGS...]]
//   vtrace start [-e EVENTS] | stop | dump [-o FILE] | stat | locks
//   vtrace display start | display stop FILE | report FILE [--json]
//
// record starts tracing, runs COMMAND (or waits SECONDS, 1 by default), stops, writes FILE
// (trace.json by default), and prints a summary. EVENTS is a comma-separated list of switch,
// wake, syscall, fault, name, exit, blk, net, display, or all (the default).
//
// The timeline has a track per thread (when it ran, and each system call as a slice), a track
// per hart (which thread it ran), and tracks for the disk and the network.

#if defined(__APPLE__) && !defined(VTRACE_HOST)
#define VTRACE_HOST 1
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef VTRACE_HOST
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

#include "vos_trace.h"
#endif

#ifndef VTRACE_HOST

// ---- system call names (the generic Linux table, shared by riscv64 and aarch64) ----

static const char *const syscall_names[] = {
    [17] = "getcwd", [19] = "eventfd2", [20] = "epoll_create1", [21] = "epoll_ctl", [22] = "epoll_pwait",
    [23] = "dup", [24] = "dup3", [25] = "fcntl", [26] = "inotify_init1", [27] = "inotify_add_watch",
    [28] = "inotify_rm_watch", [29] = "ioctl", [32] = "flock", [33] = "mknodat", [34] = "mkdirat",
    [35] = "unlinkat", [36] = "symlinkat", [37] = "linkat", [38] = "renameat", [39] = "umount2",
    [40] = "mount", [41] = "pivot_root", [43] = "statfs", [44] = "fstatfs", [46] = "ftruncate",
    [47] = "fallocate", [48] = "faccessat", [49] = "chdir", [50] = "fchdir", [51] = "chroot",
    [52] = "fchmod", [53] = "fchmodat", [54] = "fchownat", [55] = "fchown", [56] = "openat",
    [57] = "close", [59] = "pipe2", [61] = "getdents64", [62] = "lseek", [63] = "read", [64] = "write",
    [65] = "readv", [66] = "writev", [67] = "pread64", [68] = "pwrite64", [71] = "sendfile",
    [72] = "pselect6", [73] = "ppoll", [74] = "signalfd4", [76] = "splice", [78] = "readlinkat",
    [79] = "newfstatat", [80] = "fstat", [81] = "sync", [82] = "fsync", [83] = "fdatasync",
    [85] = "timerfd_create", [86] = "timerfd_settime", [87] = "timerfd_gettime", [88] = "utimensat",
    [93] = "exit", [94] = "exit_group", [95] = "waitid", [96] = "set_tid_address", [98] = "futex",
    [99] = "set_robust_list", [101] = "nanosleep", [102] = "getitimer", [103] = "setitimer",
    [107] = "timer_create", [112] = "clock_settime", [113] = "clock_gettime", [114] = "clock_getres",
    [115] = "clock_nanosleep", [117] = "ptrace", [122] = "sched_setaffinity", [123] = "sched_getaffinity",
    [124] = "sched_yield", [129] = "kill", [130] = "tkill", [131] = "tgkill", [132] = "sigaltstack",
    [133] = "rt_sigsuspend", [134] = "rt_sigaction", [135] = "rt_sigprocmask", [136] = "rt_sigpending",
    [137] = "rt_sigtimedwait", [139] = "rt_sigreturn", [140] = "setpriority", [141] = "getpriority",
    [142] = "reboot", [143] = "setregid", [144] = "setgid", [145] = "setreuid", [146] = "setuid",
    [147] = "setresuid", [148] = "getresuid", [149] = "setresgid", [150] = "getresgid", [153] = "times",
    [154] = "setpgid", [155] = "getpgid", [157] = "setsid", [158] = "getgroups", [159] = "setgroups",
    [160] = "uname", [161] = "sethostname", [163] = "getrlimit", [165] = "getrusage", [166] = "umask",
    [167] = "prctl", [169] = "gettimeofday", [172] = "getpid", [173] = "getppid", [174] = "getuid",
    [175] = "geteuid", [176] = "getgid", [177] = "getegid", [178] = "gettid", [179] = "sysinfo",
    [198] = "socket", [199] = "socketpair", [200] = "bind", [201] = "listen", [202] = "accept",
    [203] = "connect", [204] = "getsockname", [205] = "getpeername", [206] = "sendto", [207] = "recvfrom",
    [208] = "setsockopt", [209] = "getsockopt", [210] = "shutdown", [211] = "sendmsg", [212] = "recvmsg",
    [214] = "brk", [215] = "munmap", [216] = "mremap", [220] = "clone", [221] = "execve", [222] = "mmap",
    [226] = "mprotect", [227] = "msync", [233] = "madvise", [242] = "accept4", [260] = "wait4",
    [261] = "prlimit64", [278] = "getrandom", [279] = "memfd_create", [281] = "execveat",
    [285] = "copy_file_range", [291] = "statx", [435] = "clone3",
};

static const char *syscall_name(uint64_t nr, char *buf, size_t len)
{
    if (nr < sizeof(syscall_names) / sizeof(syscall_names[0]) && syscall_names[nr]) {
        return syscall_names[nr];
    }
    snprintf(buf, len, "syscall_%llu", (unsigned long long)nr);
    return buf;
}

// ---- names of threads and processes ----

#define MAX_TIDS 65536

static char tid_name[MAX_TIDS][17];
static int tid_tgid[MAX_TIDS];

static const char *name_of(uint32_t tid)
{
    if (tid == 0) return "idle";
    if (tid < MAX_TIDS && tid_name[tid][0]) return tid_name[tid];
    if (tid < MAX_TIDS && tid_tgid[tid] > 0 && tid_name[tid_tgid[tid]][0]) return tid_name[tid_tgid[tid]];
    return "?";
}

static int tgid_of(uint32_t tid)
{
    return tid < MAX_TIDS && tid_tgid[tid] > 0 ? tid_tgid[tid] : (int)tid;
}

static void learn(uint32_t tid, int tgid)
{
    if (tid > 0 && tid < MAX_TIDS && tgid > 0) {
        tid_tgid[tid] = tgid;
    }
}

// ---- the device ----

static int open_dev(void)
{
    int fd = open("/dev/trace", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "vtrace: /dev/trace: %s%s\n", strerror(errno), errno == EACCES ? " (run as root)" : "");
        exit(1);
    }
    return fd;
}

static uint32_t parse_events(const char *list)
{
    static const struct { const char *name; uint32_t bits; } names[] = {
        {"switch", 1U << VOSTRACE_SWITCH}, {"wake", 1U << VOSTRACE_WAKE},
        {"syscall", (1U << VOSTRACE_SYSCALL) | (1U << VOSTRACE_SYSRET)}, {"fault", 1U << VOSTRACE_FAULT},
        {"name", 1U << VOSTRACE_NAME}, {"exit", 1U << VOSTRACE_EXIT},
        {"blk", (1U << VOSTRACE_BLK_SUBMIT) | (1U << VOSTRACE_BLK_DONE)},
        {"display", (1U << VOSTRACE_INPUT_BATCH) | (1U << VOSTRACE_FB_SUBMIT) | (1U << VOSTRACE_FB_DONE)},
        {"net", (1U << VOSTRACE_NET_RX) | (1U << VOSTRACE_NET_TX)}, {"all", 0},
    };
    uint32_t mask = 0;
    char *copy = strdup(list);
    for (char *tok = strtok(copy, ","); tok; tok = strtok(NULL, ",")) {
        size_t i;
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            if (strcmp(tok, names[i].name) == 0) break;
        }
        if (i == sizeof(names) / sizeof(names[0])) {
            fprintf(stderr, "vtrace: unknown event '%s'\n", tok);
            exit(2);
        }
        if (names[i].bits == 0) { free(copy); return 0; }
        mask |= names[i].bits;
    }
    free(copy);
    return mask | (1U << VOSTRACE_NAME);
}

static struct vos_trace_record *read_all(int fd, size_t *count, struct vos_trace_info *info)
{
    if (ioctl(fd, VOSTRACE_INFO, info) < 0) {
        perror("vtrace: VOSTRACE_INFO");
        exit(1);
    }
    uint64_t total = 0;
    for (int h = 0; h < VOSTRACE_MAX_HARTS; h++) total += info->records[h];
    struct vos_trace_record *recs = calloc(total ? total : 1, sizeof(*recs));
    struct vos_trace_read rd = {(uint64_t)(uintptr_t)recs, total};
    int n = ioctl(fd, VOSTRACE_READ, &rd);
    if (n < 0) {
        perror("vtrace: VOSTRACE_READ");
        exit(1);
    }
    *count = (size_t)n;
    return recs;
}

static int by_time(const void *x, const void *y)
{
    const struct vos_trace_record *a = x, *b = y;
    if (a->ts != b->ts) return a->ts < b->ts ? -1 : 1;
    return a->hart < b->hart ? -1 : a->hart > b->hart;
}

// ---- JSON ----

#define PID_HARTS 1000000 // synthetic process for the per-hart tracks
#define PID_DISK  1000001
#define PID_NET   1000002
#define PID_DISPLAY 1000003

static FILE *out;
static bool first_event = true;

static void sep(void)
{
    fputs(first_event ? "\n" : ",\n", out);
    first_event = false;
}

static void json_str(const char *s)
{
    fputc('"', out);
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') fprintf(out, "\\%c", ch);
        else if (ch < 0x20) fprintf(out, "\\u%04x", ch);
        else fputc(ch, out);
    }
    fputc('"', out);
}

static double us(uint64_t ns) { return (double)ns / 1000.0; }

static void meta(const char *what, int pid, int tid, const char *name)
{
    sep();
    fprintf(out, "{\"ph\":\"M\",\"name\":\"%s\",\"pid\":%d,\"tid\":%d,\"args\":{\"name\":", what, pid, tid);
    json_str(name);
    fputs("}}", out);
}

static void slice(const char *name, const char *cat, int pid, int tid, uint64_t start, uint64_t end, const char *args)
{
    sep();
    fputs("{\"ph\":\"X\",\"name\":", out);
    json_str(name);
    fprintf(out, ",\"cat\":\"%s\",\"pid\":%d,\"tid\":%d,\"ts\":%.3f,\"dur\":%.3f%s%s%s}", cat, pid, tid, us(start),
            us(end > start ? end - start : 0), args ? ",\"args\":{" : "", args ? args : "", args ? "}" : "");
}

static void instant(const char *name, const char *cat, int pid, int tid, uint64_t ts, const char *args)
{
    sep();
    fputs("{\"ph\":\"i\",\"s\":\"t\",\"name\":", out);
    json_str(name);
    fprintf(out, ",\"cat\":\"%s\",\"pid\":%d,\"tid\":%d,\"ts\":%.3f%s%s%s}", cat, pid, tid, us(ts),
            args ? ",\"args\":{" : "", args ? args : "", args ? "}" : "");
}

// ---- summary counters ----

struct sys_stat { uint64_t calls, ns, errors; };
static struct sys_stat sys_stats[512];
static uint64_t event_counts[VOSTRACE_EVENTS];
static uint64_t run_ns[MAX_TIDS];
static uint64_t faults_of[MAX_TIDS];
// Wake-up latency: from a thread's wake to its next start on a hart
static uint64_t woken_at[MAX_TIDS];
static uint64_t wake_n[MAX_TIDS], wake_sum[MAX_TIDS], wake_max[MAX_TIDS];

struct pending_call { uint64_t nr, arg, start; bool open; };
static struct pending_call pending[MAX_TIDS];

static void write_json(const struct vos_trace_record *r, size_t n, const struct vos_trace_info *info)
{
    // Names first: NAME records may come after a thread's first appearance
    for (size_t i = 0; i < n; i++) {
        if (r[i].event == VOSTRACE_NAME && r[i].tid < MAX_TIDS) {
            char name[17] = {0};
            memcpy(name, &r[i].b, 8);
            memcpy(name + 8, &r[i].c, 8);
            memcpy(tid_name[r[i].tid], name, 17);
            learn(r[i].tid, (int)r[i].a);
            if ((int)r[i].a > 0 && (int)r[i].a < MAX_TIDS && !tid_name[r[i].a][0]) {
                memcpy(tid_name[r[i].a], name, 17);
            }
        } else if (r[i].event == VOSTRACE_SWITCH || r[i].event == VOSTRACE_WAKE) {
            learn((uint32_t)r[i].a, (int)r[i].b);
        }
    }

    if (out) fputs("{\"displayTimeUnit\":\"ms\",\"traceEvents\":[", out);
    // Running slices, per hart: from a switch to the next switch on the same hart
    uint32_t running[VOSTRACE_MAX_HARTS];
    uint64_t since[VOSTRACE_MAX_HARTS];
    bool known[VOSTRACE_MAX_HARTS] = {false};
    uint64_t t_end = 0;
    int max_hart = 0;
    for (size_t i = 0; i < n; i++) if (r[i].ts > t_end) t_end = r[i].ts;
    char args[160], nbuf[32];

    for (size_t i = 0; i < n; i++) {
        const struct vos_trace_record *e = &r[i];
        int h = e->hart < VOSTRACE_MAX_HARTS ? e->hart : 0;
        if (h > max_hart) max_hart = h;
        if (e->event < VOSTRACE_EVENTS) event_counts[e->event]++;
        if (!known[h]) {
            known[h] = true;
            running[h] = e->event == VOSTRACE_NAME ? 0 : e->tid;
            since[h] = e->ts;
        }
        switch (e->event) {
        case VOSTRACE_SWITCH: {
            uint32_t prev = e->tid;
            if (prev != 0) {
                if (out) {
                    snprintf(args, sizeof(args), "\"hart\":%d", h);
                    slice(name_of(prev), "running", tgid_of(prev), (int)prev, since[h], e->ts, args);
                    slice(name_of(prev), "hart", PID_HARTS, h, since[h], e->ts, NULL);
                }
                if (prev < MAX_TIDS) run_ns[prev] += e->ts - since[h];
            }
            running[h] = (uint32_t)e->a;
            since[h] = e->ts;
            if (e->a < MAX_TIDS && woken_at[e->a]) {
                uint64_t lat = e->ts - woken_at[e->a];
                wake_n[e->a]++;
                wake_sum[e->a] += lat;
                wake_max[e->a] = lat > wake_max[e->a] ? lat : wake_max[e->a];
                woken_at[e->a] = 0;
            }
            break;
        }
        case VOSTRACE_SYSCALL:
            if (e->tid < MAX_TIDS) pending[e->tid] = (struct pending_call){e->a, e->b, e->ts, true};
            break;
        case VOSTRACE_SYSRET: {
            if (e->tid >= MAX_TIDS) break;
            struct pending_call *pc = &pending[e->tid];
            uint64_t start = pc->open && pc->nr == e->a ? pc->start : e->ts;
            int64_t ret = (int64_t)e->b;
            if (e->a < 512) {
                sys_stats[e->a].calls++;
                sys_stats[e->a].ns += e->ts - start;
                sys_stats[e->a].errors += ret < 0 && ret > -4096;
            }
            if (out) {
                snprintf(args, sizeof(args), "\"nr\":%llu,\"arg0\":\"0x%llx\",\"ret\":%lld", (unsigned long long)e->a,
                         (unsigned long long)(pc->open ? pc->arg : 0), (long long)ret);
                slice(syscall_name(e->a, nbuf, sizeof(nbuf)), "syscall", tgid_of(e->tid), (int)e->tid, start, e->ts, args);
            }
            pc->open = false;
            break;
        }
        case VOSTRACE_WAKE:
            if (e->a < MAX_TIDS && !woken_at[e->a]) woken_at[e->a] = e->ts;
            if (out) {
                snprintf(args, sizeof(args), "\"woken\":%llu,\"woken_name\":\"%s\",\"reason\":%llu",
                         (unsigned long long)e->a, name_of((uint32_t)e->a), (unsigned long long)e->c);
                instant("wake", "sched", tgid_of(e->tid), (int)e->tid, e->ts, args);
            }
            break;
        case VOSTRACE_FAULT:
            if (e->tid < MAX_TIDS) faults_of[e->tid]++;
            if (out) {
                snprintf(args, sizeof(args), "\"addr\":\"0x%llx\",\"access\":%llu,\"signal\":%llu",
                         (unsigned long long)e->a, (unsigned long long)e->b, (unsigned long long)e->c);
                instant(e->c ? "fault (signal)" : "page fault", "mm", tgid_of(e->tid), (int)e->tid, e->ts, args);
            }
            break;
        case VOSTRACE_EXIT:
            if (out) {
                snprintf(args, sizeof(args), "\"status\":%llu", (unsigned long long)e->b);
                instant("exit", "proc", tgid_of(e->tid), (int)e->tid, e->ts, args);
            }
            break;
        case VOSTRACE_BLK_SUBMIT:
            if (out) {
                // The driver serves one request at a time; its completion follows on the same hart
                uint64_t end = e->ts;
                for (size_t j = i + 1; j < n; j++) {
                    if (r[j].event == VOSTRACE_BLK_DONE && r[j].a == e->a) { end = r[j].ts; break; }
                }
                snprintf(args, sizeof(args), "\"sector\":%llu,\"sectors\":%llu", (unsigned long long)e->a,
                         (unsigned long long)e->b);
                slice(e->c ? "write" : "read", "blk", PID_DISK, 0, e->ts, end, args);
            }
            break;
        case VOSTRACE_INPUT_BATCH:
            if (out) instant("input", "display", PID_DISPLAY, 0, e->ts, NULL);
            break;
        case VOSTRACE_FB_SUBMIT:
        case VOSTRACE_FB_DONE:
            if (out) {
                snprintf(args, sizeof(args), "\"seq\":%llu,\"pixels\":%llu",
                         (unsigned long long)e->a, (unsigned long long)(e->b * e->c));
                instant(e->event == VOSTRACE_FB_SUBMIT ? "fb_submit" : "fb_done",
                        "display", PID_DISPLAY, 1, e->ts, args);
            }
            break;
        case VOSTRACE_NET_RX:
        case VOSTRACE_NET_TX:
            if (out) {
                snprintf(args, sizeof(args), "\"bytes\":%llu", (unsigned long long)e->a);
                instant(e->event == VOSTRACE_NET_RX ? "rx" : "tx", "net", PID_NET, 0, e->ts, args);
            }
            break;
        default:
            break;
        }
    }
    // Close what still runs at the end of the trace
    for (int h = 0; h <= max_hart; h++) {
        if (known[h] && running[h] != 0) {
            if (out) {
                snprintf(args, sizeof(args), "\"hart\":%d", h);
                slice(name_of(running[h]), "running", tgid_of(running[h]), (int)running[h], since[h], t_end, args);
                slice(name_of(running[h]), "hart", PID_HARTS, h, since[h], t_end, NULL);
            }
            if (running[h] < MAX_TIDS) run_ns[running[h]] += t_end - since[h];
        }
    }
    if (!out) return;
    // Track names
    meta("process_name", PID_HARTS, 0, "harts");
    for (int h = 0; h < (int)info->harts && h < VOSTRACE_MAX_HARTS; h++) {
        char hn[16];
        snprintf(hn, sizeof(hn), "hart %d", h);
        meta("thread_name", PID_HARTS, h, hn);
    }
    meta("process_name", PID_DISK, 0, "disk");
    meta("process_name", PID_DISPLAY, 0, "display");
    meta("process_name", PID_NET, 0, "network");
    for (int t = 1; t < MAX_TIDS; t++) {
        if (tid_name[t][0] || tid_tgid[t] > 0) {
            char label[40];
            snprintf(label, sizeof(label), "%s %d", name_of((uint32_t)t), t);
            meta("thread_name", tgid_of((uint32_t)t), t, label);
            if (tgid_of((uint32_t)t) == t) {
                meta("process_name", t, t, label);
            }
        }
    }
    fputs("\n]}\n", out);
}

static const char *const event_names[VOSTRACE_EVENTS] = {
    [VOSTRACE_SWITCH] = "switch", [VOSTRACE_WAKE] = "wake", [VOSTRACE_SYSCALL] = "syscall",
    [VOSTRACE_SYSRET] = "sysret", [VOSTRACE_FAULT] = "fault", [VOSTRACE_NAME] = "name",
    [VOSTRACE_EXIT] = "exit", [VOSTRACE_BLK_SUBMIT] = "blk_submit", [VOSTRACE_BLK_DONE] = "blk_done",
    [VOSTRACE_INPUT_BATCH] = "input", [VOSTRACE_FB_SUBMIT] = "fb_submit", [VOSTRACE_FB_DONE] = "fb_done",
    [VOSTRACE_NET_RX] = "net_rx", [VOSTRACE_NET_TX] = "net_tx",
};

static int cmp_desc_u64(uint64_t a, uint64_t b) { return a < b ? 1 : a > b ? -1 : 0; }
static int by_sys_ns(const void *x, const void *y)
{
    return cmp_desc_u64(sys_stats[*(const int *)x].ns, sys_stats[*(const int *)y].ns);
}
static int by_run(const void *x, const void *y)
{
    return cmp_desc_u64(run_ns[*(const int *)x], run_ns[*(const int *)y]);
}

static void print_summary(FILE *f, size_t n, const struct vos_trace_record *r, const struct vos_trace_info *info)
{
    uint64_t lost = 0;
    for (int h = 0; h < VOSTRACE_MAX_HARTS; h++) lost += info->lost[h];
    double span = n ? (double)(r[n - 1].ts - r[0].ts) / 1e6 : 0;
    fprintf(f, "vtrace: %zu records over %.1f ms on %u harts", n, span, info->harts);
    if (lost) fprintf(f, " (%llu older records overwritten)", (unsigned long long)lost);
    fputc('\n', f);
    fputs("events:", f);
    for (int e = 1; e < VOSTRACE_EVENTS; e++) {
        if (event_counts[e]) fprintf(f, " %s=%llu", event_names[e], (unsigned long long)event_counts[e]);
    }
    fputc('\n', f);

    int order[512], m = 0;
    for (int i = 0; i < 512; i++) if (sys_stats[i].calls) order[m++] = i;
    qsort(order, (size_t)m, sizeof(int), by_sys_ns);
    if (m) fputs("system calls by time:      calls     total ms   errors\n", f);
    char nbuf[32];
    for (int k = 0; k < m && k < 10; k++) {
        int i = order[k];
        fprintf(f, "  %-22s %8llu %12.3f %8llu\n", syscall_name((uint64_t)i, nbuf, sizeof(nbuf)),
                (unsigned long long)sys_stats[i].calls, (double)sys_stats[i].ns / 1e6,
                (unsigned long long)sys_stats[i].errors);
    }

    static int tids[MAX_TIDS];
    int t = 0;
    for (int i = 1; i < MAX_TIDS; i++) if (run_ns[i]) tids[t++] = i;
    qsort(tids, (size_t)t, sizeof(int), by_run);
    if (t) fputs("threads by time on a hart: tid      ms  faults  wakes  wait avg  max (us)\n", f);
    for (int k = 0; k < t && k < 10; k++) {
        int i = tids[k];
        fprintf(f, "  %-22s %5d %9.3f %7llu %6llu %9llu %9llu\n", name_of((uint32_t)i), i, (double)run_ns[i] / 1e6,
                (unsigned long long)faults_of[i], (unsigned long long)wake_n[i],
                (unsigned long long)(wake_n[i] ? wake_sum[i] / wake_n[i] / 1000 : 0),
                (unsigned long long)(wake_max[i] / 1000));
    }
}

static void usage(void)
{
    fputs("usage: vtrace record [-o FILE] [-e EVENTS] [-s SECONDS] [-- COMMAND [ARGS...]]\n"
          "       vtrace start [-e EVENTS] | stop [FILE] | dump [-o FILE] | stat | locks\n"
          "       vtrace display start | display stop FILE\n"
          "       vtrace report FILE [--json]\n"
          "EVENTS: switch,wake,syscall,fault,name,exit,blk,net,display or all\n", stderr);
    exit(2);
}

// ---- lock statistics ----

#define MAX_LOCKS 256
static struct vos_trace_lock locks_before[MAX_LOCKS];
static int nlocks_before;

static int read_locks(int fd, struct vos_trace_lock *l)
{
    struct vos_trace_read rd = {(uint64_t)(uintptr_t)l, MAX_LOCKS};
    int n = ioctl(fd, VOSTRACE_LOCKS, &rd);
    return n < 0 ? 0 : n;
}

static int by_wait(const void *a, const void *b)
{
    const struct vos_trace_lock *x = a, *y = b;
    return x->wait_ns < y->wait_ns ? 1 : x->wait_ns > y->wait_ns ? -1 : 0;
}

// Spin locks that waited, since boot or (with `since`) since locks_before was read
static void print_locks(FILE *f, int fd, bool since)
{
    struct vos_trace_lock now[MAX_LOCKS];
    int n = read_locks(fd, now);
    for (int i = 0; i < n && since; i++) {
        for (int k = 0; k < nlocks_before; k++) {
            if (strcmp(now[i].name, locks_before[k].name) == 0 && now[i].holder == locks_before[k].holder) {
                now[i].count -= locks_before[k].count;
                now[i].wait_ns -= locks_before[k].wait_ns;
            }
        }
    }
    qsort(now, (size_t)n, sizeof(now[0]), by_wait);
    int shown = 0;
    for (int i = 0; i < n && shown < 16; i++) {
        if (now[i].count == 0) continue;
        if (!shown) fprintf(f, "locks that waited%s:     waits   total ms  worst us (since boot), holder took it at\n", since ? " here" : "");
        fprintf(f, "  %-22s %8llu %10.3f %9llu  0x%llx\n", now[i].name, (unsigned long long)now[i].count,
                (double)now[i].wait_ns / 1e6, (unsigned long long)(now[i].max_ns / 1000),
                (unsigned long long)now[i].holder);
        shown++;
    }
    if (!shown) fprintf(f, "locks that waited%s: none\n", since ? " here" : "");
}

static void dump(int fd, const char *path, bool summary_only)
{
    struct vos_trace_info info;
    size_t n;
    struct vos_trace_record *recs = read_all(fd, &n, &info);
    qsort(recs, n, sizeof(*recs), by_time);
    out = NULL;
    if (!summary_only) {
        out = strcmp(path, "-") == 0 ? stdout : fopen(path, "w");
        if (!out) {
            fprintf(stderr, "vtrace: %s: %s\n", path, strerror(errno));
            exit(1);
        }
    }
    write_json(recs, n, &info);
    if (out && out != stdout) fclose(out);
    print_summary(stderr, n, recs, &info);
    print_locks(stderr, fd, nlocks_before > 0 || !summary_only);
    if (!summary_only && strcmp(path, "-") != 0) fprintf(stderr, "vtrace: wrote %s\n", path);
    free(recs);
}

#endif // !VTRACE_HOST

// ---- display frame trace control (Phase 31 G0c) ----

#ifndef VTRACE_HOST
#define DISPLAY_OBJ_ID     1U
#define DISPLAY_OP_TRACE   18U
#define DISPLAY_EV_ERROR   0U
#define DISPLAY_PROTO_HDR  8U
#define DISPLAY_PROTO_MAX  4096U

static int send_display_trace(int32_t mode, const char *path)
{
    if (!path) {
        path = "";
    }
    const char *sock = getenv("VOS_DISPLAY");
    if (!sock || !sock[0]) {
        sock = "/run/vos-display";
    }
    size_t plen = strlen(path);
    size_t padded = ((plen + 3U) / 4U) * 4U;
    size_t total = DISPLAY_PROTO_HDR + 4U + 4U + padded;
    if (total > DISPLAY_PROTO_MAX || strlen(sock) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        fprintf(stderr, "vtrace: display trace path too long\n");
        return 2;
    }

    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    uint8_t pkt[DISPLAY_PROTO_MAX];
    memset(pkt, 0, total);
    uint32_t obj = DISPLAY_OBJ_ID;
    uint16_t op = DISPLAY_OP_TRACE;
    uint16_t sz = (uint16_t)total;
    uint32_t m_u = (uint32_t)mode;
    uint32_t n_u = (uint32_t)plen;
    memcpy(pkt + 0, &obj, 4);
    memcpy(pkt + 4, &op, 2);
    memcpy(pkt + 6, &sz, 2);
    memcpy(pkt + 8, &m_u, 4);
    memcpy(pkt + 12, &n_u, 4);
    if (plen > 0) {
        memcpy(pkt + 16, path, plen);
    }

    ssize_t sent = send(fd, pkt, total, MSG_NOSIGNAL);
    if (sent != (ssize_t)total) {
        perror("vtrace: send TRACE");
        close(fd);
        return 1;
    }

    // Briefly poll for any immediate protocol error response.
    struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
    if (poll(&pfd, 1, 50) > 0 && (pfd.revents & POLLIN)) {
        uint8_t rbuf[DISPLAY_PROTO_MAX];
        ssize_t rn = recv(fd, rbuf, sizeof(rbuf), MSG_DONTWAIT);
        if (rn >= (ssize_t)DISPLAY_PROTO_HDR) {
            uint16_t rop = 0;
            memcpy(&rop, rbuf + 4, 2);
            if (rop == DISPLAY_EV_ERROR) {
                fprintf(stderr, "vtrace: vdisplay rejected TRACE request\n");
                close(fd);
                return 1;
            }
        }
    }
    close(fd);
    return 0;
}
#endif // !VTRACE_HOST

// ---- display frame trace report (works on guest and host) ----

struct dframe {
    uint64_t frame;
    uint64_t start_us;
    uint64_t compose_us;
    uint64_t copy_us;
    uint64_t flush_us;
    uint64_t composed_px;
    uint64_t sent_px;
    uint64_t commits;
};

struct dinput {
    uint64_t seq;
    uint64_t time_us;
};

struct dresp {
    uint64_t seq;
    uint64_t frame;
};

struct dkflush {
    uint64_t seq;
    uint64_t submit_us;
    uint64_t done_us;
    uint64_t px;
};

static int cmp_double(const void *a, const void *b)
{
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static double pct_val(double *arr, size_t n, double p)
{
    if (n == 0) {
        return 0.0;
    }
    double idx = (p / 100.0) * (double)(n - 1);
    size_t lo = (size_t)idx;
    size_t hi = (lo + 1 < n) ? lo + 1 : lo;
    double frac = idx - (double)lo;
    return arr[lo] * (1.0 - frac) + arr[hi] * frac;
}

static int cmd_report(const char *path, bool as_json)
{
    FILE *f = (strcmp(path, "-") == 0) ? stdin : fopen(path, "r");
    if (!f) {
        fprintf(stderr, "vtrace: %s: %s\n", path, strerror(errno));
        return 1;
    }

    int width = 0, height = 0, scale = 1, gpu = 0;
    uint64_t period_us = 16667ULL;

    struct dframe *frames = NULL;
    size_t nf = 0, cf = 0;
    struct dinput *inputs = NULL;
    size_t ni = 0, ci = 0;
    struct dresp *resps = NULL;
    size_t nr = 0, cr = 0;
    struct dkflush *kflushes = NULL;
    size_t nk = 0, ck = 0;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!line[0] || line[0] == '#') {
            continue;
        }
        if (line[0] == 'M' && line[1] == ' ') {
            char key[64], val[128];
            if (sscanf(line + 2, "%63s %127s", key, val) == 2) {
                if (strcmp(key, "width") == 0) width = atoi(val);
                else if (strcmp(key, "height") == 0) height = atoi(val);
                else if (strcmp(key, "scale") == 0) scale = atoi(val);
                else if (strcmp(key, "gpu") == 0) gpu = atoi(val);
                else if (strcmp(key, "period_us") == 0) {
                    unsigned long long p = strtoull(val, NULL, 10);
                    if (p > 0) period_us = (uint64_t)p;
                }
            }
        } else if (line[0] == 'F' && line[1] == ' ') {
            unsigned long long fr, st, co, cp, fl, cpx, spx, cm;
            if (sscanf(line + 2, "%llu %llu %llu %llu %llu %llu %llu %llu",
                       &fr, &st, &co, &cp, &fl, &cpx, &spx, &cm) == 8) {
                if (nf == cf) {
                    size_t nc = cf ? cf * 2 : 1024;
                    struct dframe *tmp = realloc(frames, nc * sizeof(*tmp));
                    if (!tmp) { break; }
                    frames = tmp;
                    cf = nc;
                }
                frames[nf++] = (struct dframe){fr, st, co, cp, fl, cpx, spx, cm};
            }
        } else if (line[0] == 'I' && line[1] == ' ') {
            unsigned long long seq, ts;
            char kind[32];
            long long cl;
            if (sscanf(line + 2, "%llu %llu %31s %lld", &seq, &ts, kind, &cl) == 4) {
                if (ni == ci) {
                    size_t nc = ci ? ci * 2 : 1024;
                    struct dinput *tmp = realloc(inputs, nc * sizeof(*tmp));
                    if (!tmp) { break; }
                    inputs = tmp;
                    ci = nc;
                }
                inputs[ni++] = (struct dinput){seq, ts};
            }
        } else if (line[0] == 'R' && line[1] == ' ') {
            unsigned long long seq, fr;
            if (sscanf(line + 2, "%llu %llu", &seq, &fr) == 2) {
                if (nr == cr) {
                    size_t nc = cr ? cr * 2 : 1024;
                    struct dresp *tmp = realloc(resps, nc * sizeof(*tmp));
                    if (!tmp) { break; }
                    resps = tmp;
                    cr = nc;
                }
                resps[nr++] = (struct dresp){seq, fr};
            }
        } else if (line[0] == 'K' && line[1] == ' ') {
            unsigned long long seq, sub, done, px;
            if (sscanf(line + 2, "%llu %llu %llu %llu", &seq, &sub, &done, &px) == 4) {
                if (nk == ck) {
                    size_t nc = ck ? ck * 2 : 1024;
                    struct dkflush *tmp = realloc(kflushes, nc * sizeof(*tmp));
                    if (!tmp) { break; }
                    kflushes = tmp;
                    ck = nc;
                }
                kflushes[nk++] = (struct dkflush){seq, sub, done, px};
            }
        }
    }
    if (f != stdin) {
        fclose(f);
    }

    double *ft = nf ? malloc(nf * sizeof(double)) : NULL;
    double *ct = nf ? malloc(nf * sizeof(double)) : NULL;
    double *cpt = nf ? malloc(nf * sizeof(double)) : NULL;
    double *flt = nf ? malloc(nf * sizeof(double)) : NULL;
    double *cbytes = nf ? malloc(nf * sizeof(double)) : NULL;
    double *sbytes = nf ? malloc(nf * sizeof(double)) : NULL;

    double ft_sum = 0.0, cbytes_sum = 0.0, sbytes_sum = 0.0;
    size_t dropped = 0, active_intervals = 0;
    uint64_t drop_thresh = (period_us * 3ULL) / 2ULL;

    for (size_t i = 0; i < nf; i++) {
        double total_ms = (double)(frames[i].compose_us + frames[i].copy_us + frames[i].flush_us) / 1000.0;
        ft[i] = total_ms;
        ct[i] = (double)frames[i].compose_us / 1000.0;
        cpt[i] = (double)frames[i].copy_us / 1000.0;
        flt[i] = (double)frames[i].flush_us / 1000.0;
        cbytes[i] = (double)(frames[i].composed_px * 4ULL);
        sbytes[i] = (double)(frames[i].sent_px * 4ULL);
        ft_sum += total_ms;
        cbytes_sum += cbytes[i];
        sbytes_sum += sbytes[i];
        if (i > 0 && frames[i].start_us > frames[i - 1].start_us) {
            uint64_t dt = frames[i].start_us - frames[i - 1].start_us;
            if (dt > 0 && dt <= 500000ULL) {
                active_intervals++;
                if (dt > drop_thresh) {
                    dropped++;
                }
            }
        }
    }
    if (nf > 1) {
        qsort(ft, nf, sizeof(double), cmp_double);
        qsort(ct, nf, sizeof(double), cmp_double);
        qsort(cpt, nf, sizeof(double), cmp_double);
        qsort(flt, nf, sizeof(double), cmp_double);
        qsort(cbytes, nf, sizeof(double), cmp_double);
        qsort(sbytes, nf, sizeof(double), cmp_double);
    }

    // Input-to-flush latency
    double *lats = nr ? malloc(nr * sizeof(double)) : NULL;
    size_t nlat = 0;
    for (size_t r = 0; r < nr; r++) {
        uint64_t in_ts = 0;
        bool found_in = false;
        for (size_t j = 0; j < ni; j++) {
            if (inputs[j].seq == resps[r].seq) {
                in_ts = inputs[j].time_us;
                found_in = true;
                break;
            }
        }
        if (!found_in) { continue; }
        for (size_t j = 0; j < nf; j++) {
            if (frames[j].frame == resps[r].frame) {
                uint64_t end_ts = frames[j].start_us + frames[j].compose_us +
                                  frames[j].copy_us + frames[j].flush_us;
                if (end_ts >= in_ts) {
                    lats[nlat++] = (double)(end_ts - in_ts) / 1000.0;
                }
                break;
            }
        }
    }
    if (nlat > 1) {
        qsort(lats, nlat, sizeof(double), cmp_double);
    }

    // Kernel flush times
    double *kdur = nk ? malloc(nk * sizeof(double)) : NULL;
    size_t nk_valid = 0;
    double kpx_sum = 0.0;
    for (size_t i = 0; i < nk; i++) {
        kpx_sum += (double)kflushes[i].px;
        if (kflushes[i].done_us >= kflushes[i].submit_us) {
            kdur[nk_valid++] = (double)(kflushes[i].done_us - kflushes[i].submit_us) / 1000.0;
        }
    }
    if (nk_valid > 1) {
        qsort(kdur, nk_valid, sizeof(double), cmp_double);
    }

    double dropped_pct = active_intervals ? (100.0 * (double)dropped / (double)active_intervals) : 0.0;
    double ft_mean = nf ? ft_sum / (double)nf : 0.0;
    double ft_p50 = pct_val(ft, nf, 50.0);
    double ft_p95 = pct_val(ft, nf, 95.0);
    double ft_p99 = pct_val(ft, nf, 99.0);
    double ft_max = nf ? ft[nf - 1] : 0.0;
    double c_p95 = pct_val(ct, nf, 95.0);
    double cp_p95 = pct_val(cpt, nf, 95.0);
    double fl_p95 = pct_val(flt, nf, 95.0);
    double lat_p50 = pct_val(lats, nlat, 50.0);
    double lat_p95 = pct_val(lats, nlat, 95.0);
    double lat_p99 = pct_val(lats, nlat, 99.0);
    double lat_max = nlat ? lats[nlat - 1] : 0.0;
    double cbytes_avg = nf ? cbytes_sum / (double)nf : 0.0;
    double cbytes_p95 = pct_val(cbytes, nf, 95.0);
    double sbytes_avg = nf ? sbytes_sum / (double)nf : 0.0;
    double sbytes_p95 = pct_val(sbytes, nf, 95.0);
    double k_p50 = pct_val(kdur, nk_valid, 50.0);
    double k_p95 = pct_val(kdur, nk_valid, 95.0);
    double k_px_avg = nk ? kpx_sum / (double)nk : 0.0;

    if (as_json) {
        printf("{\n"
               "  \"frames\": %zu,\n"
               "  \"width\": %d,\n"
               "  \"height\": %d,\n"
               "  \"scale\": %d,\n"
               "  \"gpu\": %d,\n"
               "  \"period_us\": %llu,\n"
               "  \"frame_time_ms\": {\n"
               "    \"mean\": %.3f, \"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f,\n"
               "    \"compose_p95\": %.3f, \"copy_p95\": %.3f, \"flush_submit_p95\": %.3f\n"
               "  },\n"
               "  \"dropped_frames\": %zu,\n"
               "  \"active_intervals\": %zu,\n"
               "  \"dropped_pct\": %.2f,\n"
               "  \"input_responses\": %zu,\n"
               "  \"input_latency_ms\": {\"p50\": %.3f, \"p95\": %.3f, \"p99\": %.3f, \"max\": %.3f},\n"
               "  \"bytes_per_frame\": {\n"
               "    \"composed_avg\": %.0f, \"composed_p95\": %.0f,\n"
               "    \"sent_avg\": %.0f, \"sent_p95\": %.0f\n"
               "  },\n"
               "  \"kernel_flushes\": {\"count\": %zu, \"p50_ms\": %.3f, \"p95_ms\": %.3f, \"pixels_avg\": %.0f}\n"
               "}\n",
               nf, width, height, scale, gpu, (unsigned long long)period_us,
               ft_mean, ft_p50, ft_p95, ft_p99, ft_max, c_p95, cp_p95, fl_p95,
               dropped, active_intervals, dropped_pct,
               nlat, lat_p50, lat_p95, lat_p99, lat_max,
               cbytes_avg, cbytes_p95, sbytes_avg, sbytes_p95,
               nk, k_p50, k_p95, k_px_avg);
    } else {
        printf("vtrace report: %s (%dx%d @%dx, gpu=%d, period=%.2f ms)\n",
               path, width, height, scale, gpu, (double)period_us / 1000.0);
        printf("  frames:        %zu (dropped %zu / %zu intervals, %.2f%%)\n",
               nf, dropped, active_intervals, dropped_pct);
        printf("  frame time:    mean %.2f ms  P50 %.2f ms  P95 %.2f ms  P99 %.2f ms  max %.2f ms\n",
               ft_mean, ft_p50, ft_p95, ft_p99, ft_max);
        printf("  stages (P95):  compose %.2f ms  copy %.2f ms  flush_submit %.2f ms\n",
               c_p95, cp_p95, fl_p95);
        if (nlat > 0) {
            printf("  input latency: %zu samples  P50 %.2f ms  P95 %.2f ms  P99 %.2f ms  max %.2f ms\n",
                   nlat, lat_p50, lat_p95, lat_p99, lat_max);
        } else {
            printf("  input latency: 0 samples\n");
        }
        printf("  bytes/frame:   composed avg %.0f (P95 %.0f)  sent avg %.0f (P95 %.0f)\n",
               cbytes_avg, cbytes_p95, sbytes_avg, sbytes_p95);
        if (nk > 0) {
            printf("  kernel flush:  %zu samples  P50 %.2f ms  P95 %.2f ms  avg %.0f px\n",
                   nk, k_p50, k_p95, k_px_avg);
        }
    }

    free(frames);
    free(inputs);
    free(resps);
    free(kflushes);
    free(ft);
    free(ct);
    free(cpt);
    free(flt);
    free(cbytes);
    free(sbytes);
    free(lats);
    free(kdur);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fputs("usage: vtrace report FILE [--json]\n"
#ifndef VTRACE_HOST
              "       vtrace display start | display stop FILE\n"
              "       vtrace record [-o FILE] [-e EVENTS] [-s SECONDS] [-- COMMAND [ARGS...]]\n"
              "       vtrace start [-e EVENTS] | stop [FILE] | dump [-o FILE] | stat | locks\n"
#endif
              , stderr);
        return 2;
    }
    const char *cmd = argv[1];

    if (strcmp(cmd, "report") == 0) {
        const char *rpath = NULL;
        bool as_json = false;
        for (int j = 2; j < argc; j++) {
            if (strcmp(argv[j], "--json") == 0) as_json = true;
            else if (!rpath) rpath = argv[j];
            else {
                fprintf(stderr, "vtrace: unexpected argument '%s'\n", argv[j]);
                return 2;
            }
        }
        if (!rpath) {
            fprintf(stderr, "usage: vtrace report FILE [--json]\n");
            return 2;
        }
        return cmd_report(rpath, as_json);
    }

#ifdef VTRACE_HOST
    fprintf(stderr, "vtrace: host build supports only 'report'\n");
    return 2;
#else
    if (strcmp(cmd, "display") == 0) {
        if (argc == 3 && strcmp(argv[2], "start") == 0) {
            int rc = send_display_trace(1, "");
            if (rc < 0) {
                fprintf(stderr, "vtrace: cannot connect to display server\n");
                return 1;
            }
            return rc;
        }
        if (argc == 4 && strcmp(argv[2], "stop") == 0) {
            int rc = send_display_trace(0, argv[3]);
            if (rc < 0) {
                fprintf(stderr, "vtrace: cannot connect to display server\n");
                return 1;
            }
            return rc;
        }
        fprintf(stderr, "usage: vtrace display start | display stop FILE\n");
        return 2;
    }

    // Backwards-compatible shortcuts for Phase 31 display tracing:
    // - `vtrace start` (no flags) tries vdisplay first, else falls back to /dev/trace.
    // - `vtrace stop FILE` (positional FILE) writes the display trace via TRACE 0 FILE.
    if (strcmp(cmd, "start") == 0 && argc == 2) {
        int rc = send_display_trace(1, "");
        if (rc >= 0) {
            return rc;
        }
    }
    if (strcmp(cmd, "stop") == 0 && argc == 3 && argv[2][0] != '-') {
        int rc = send_display_trace(0, argv[2]);
        if (rc < 0) {
            fprintf(stderr, "vtrace: cannot connect to display server\n");
            return 1;
        }
        return rc;
    }

    const char *path = "trace.json";
    uint32_t mask = 0;
    double seconds = 1.0;
    int i = 2;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) path = argv[++i];
        else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) mask = parse_events(argv[++i]);
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) seconds = atof(argv[++i]);
        else if (argv[i][0] == '-') usage();
        else break;
    }
    int fd = open_dev();
    if (strcmp(cmd, "start") == 0) {
        if (ioctl(fd, VOSTRACE_START, (unsigned long)mask) < 0) { perror("vtrace: start"); return 1; }
        return 0;
    }
    if (strcmp(cmd, "stop") == 0) return ioctl(fd, VOSTRACE_STOP, 0) < 0 ? 1 : 0;
    if (strcmp(cmd, "dump") == 0) { ioctl(fd, VOSTRACE_STOP, 0); dump(fd, path, false); return 0; }
    if (strcmp(cmd, "stat") == 0) { dump(fd, path, true); return 0; }
    if (strcmp(cmd, "locks") == 0) { print_locks(stdout, fd, false); return 0; }
    if (strcmp(cmd, "record") != 0) usage();

    nlocks_before = read_locks(fd, locks_before);
    if (ioctl(fd, VOSTRACE_START, (unsigned long)mask) < 0) { perror("vtrace: start"); return 1; }
    int status = 0;
    if (i < argc) {
        pid_t pid = fork();
        if (pid < 0) { perror("vtrace: fork"); return 1; }
        if (pid == 0) {
            close(fd);
            execvp(argv[i], argv + i);
            fprintf(stderr, "vtrace: %s: %s\n", argv[i], strerror(errno));
            _exit(127);
        }
        signal(SIGINT, SIG_IGN);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    } else {
        struct timespec ts = {(time_t)seconds, (long)((seconds - (double)(time_t)seconds) * 1e9)};
        nanosleep(&ts, NULL);
    }
    ioctl(fd, VOSTRACE_STOP, 0);
    dump(fd, path, false);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif // !VTRACE_HOST
}
