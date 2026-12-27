// FILE: user/apps/vtrace.c
// vtrace: record the kernel's tracepoints (/dev/trace) and write them as Chrome trace JSON,
// which chrome://tracing, ui.perfetto.dev, and speedscope open as a timeline.
//
//   vtrace record [-o FILE] [-e EVENTS] [-s SECONDS] [-- COMMAND [ARGS...]]
//   vtrace start [-e EVENTS] | stop | dump [-o FILE] | stat
//
// record starts tracing, runs COMMAND (or waits SECONDS, 1 by default), stops, writes FILE
// (trace.json by default), and prints a summary. EVENTS is a comma-separated list of switch,
// wake, syscall, fault, name, exit, blk, net, display, or all (the default).
//
// The timeline has a track per thread (when it ran, and each system call as a slice), a track
// per hart (which thread it ran), and tracks for the disk and the network.

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "vos_trace.h"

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
          "       vtrace start [-e EVENTS] | stop | dump [-o FILE] | stat | locks\n"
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

int main(int argc, char **argv)
{
    if (argc < 2) usage();
    const char *cmd = argv[1];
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
}
