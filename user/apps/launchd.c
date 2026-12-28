// FILE: user/apps/launchd.c
// /sbin/launchd and /usr/bin/launchctl: vOS native service manager (Phase 27 N3).
// Manages /etc/launchd/*.conf services, restarts crashed keepalive services,
// holds published Mach-style port receive rights for on-demand activation, and
// serves control commands over /run/launchd.port.

#define _GNU_SOURCE

#include <sys/prctl.h>
#ifndef PR_VOS_SET_OOM_PROTECTED
#define PR_VOS_SET_OOM_PROTECTED 0x564f0001 // never an OOM victim (kept across exec, not by fork)
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "vos_port.h"

#define DEFAULT_CONFIG_DIR "/etc/launchd"
#define DEFAULT_CTRL_PORT  "/run/launchd.port"
#define DEFAULT_READY_FILE "/run/launchd.ready"

#define MAX_SERVICES 64
#define MAX_ARGS     32
#define MAX_ENVS     8
#define MAX_NAME     64
#define MAX_PATH     256
#define MAX_LINE     1024
#define MAX_REPLY    8192

#define CTRL_MAX_FDS 4 // Descriptors a control message may carry, all of them thrown away

#define CMD_LIST    1
#define CMD_STATUS  2
#define CMD_START   3
#define CMD_STOP    4
#define CMD_RESTART 5
#define CMD_RELOAD  6

enum svc_state {
    SVC_DISABLED = 0,
    SVC_STOPPED,
    SVC_WAITING,
    SVC_ARMED,
    SVC_RUNNING,
    SVC_STOPPING,
    SVC_BACKOFF,
};

struct service {
    bool used;
    bool removed;
    char name[MAX_NAME];
    char exec_raw[MAX_LINE];
    char *argv[MAX_ARGS + 1];
    int argc;
    char envs[MAX_ENVS][MAX_PATH];
    int nenvs;
    bool enabled;
    bool keepalive;
    bool on_demand;
    char port_path[MAX_PATH];
    unsigned port_mode;
    char condition_path[MAX_PATH];
    char condition_absent[MAX_PATH];
    char wait_path[MAX_PATH];
    int wait_timeout_ms;
    int restart_delay_ms;
    char stdout_path[MAX_PATH];
    char stderr_path[MAX_PATH];

    enum svc_state state;
    bool admin_stopped;
    bool restart_pending;
    pid_t pid;
    int port_fd;
    int restarts;
    uint64_t last_start_ms;
    uint64_t next_start_ms;
    uint64_t wait_start_ms;
    uint64_t stop_deadline_ms;
};

static struct service services[MAX_SERVICES];
static const char *opt_config_dir = DEFAULT_CONFIG_DIR;
static const char *opt_ctrl_port = DEFAULT_CTRL_PORT;
static const char *opt_ready_file = DEFAULT_READY_FILE;
static bool opt_foreground = false;

static int sig_pipe[2] = {-1, -1};
static int ctrl_fd = -1;
static volatile sig_atomic_t shutting_down = 0;
static volatile sig_atomic_t shutdown_how = RB_POWER_OFF;
static volatile sig_atomic_t reload_flag = 0;
static bool is_pid1 = false;
static bool console_enabled = false;
static bool console_inited = false;
static bool console_have_mode = false;
static struct termios console_tty_mode;
static pid_t console_pid = -1;
static uint64_t console_started_ms = 0;
static uint64_t console_next_start_ms = 0;
static bool ready_written = false;
static uint64_t launchd_start_ms = 0;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static const char *state_name(enum svc_state s)
{
    switch (s) {
    case SVC_DISABLED: return "disabled";
    case SVC_STOPPED:  return "stopped";
    case SVC_WAITING:  return "waiting";
    case SVC_ARMED:    return "armed";
    case SVC_RUNNING:  return "running";
    case SVC_STOPPING: return "stopping";
    case SVC_BACKOFF:  return "backoff";
    }
    return "unknown";
}

static const char *mode_name(const struct service *svc)
{
    if (svc->on_demand) {
        return "on-demand";
    }
    return svc->keepalive ? "keepalive" : "oneshot";
}

static void write_sig_byte(void)
{
    int saved = errno;
    if (sig_pipe[1] >= 0) {
        char b = 1;
        ssize_t n = write(sig_pipe[1], &b, 1);
        (void)n;
    }
    errno = saved;
}

static void on_chld(int sig)
{
    (void)sig;
    write_sig_byte();
}

static void on_term(int sig)
{
    if (is_pid1) {
        if (sig == SIGINT) {
            return;
        }
        shutdown_how = (sig == SIGTERM) ? RB_AUTOBOOT : RB_POWER_OFF;
    }
    shutting_down = 1;
    write_sig_byte();
}

static void set_hostname(void)
{
    char name[65];
    FILE *f = fopen("/etc/hostname", "r");
    if (f && fgets(name, sizeof(name), f)) {
        name[strcspn(name, "\n")] = '\0';
        sethostname(name, strlen(name));
    }
    if (f) {
        fclose(f);
    }
}

static void detect_window_size(void)
{
    struct termios old, raw;
    if (tcgetattr(0, &old) != 0) {
        return;
    }
    raw = old;
    cfmakeraw(&raw);
    tcsetattr(0, TCSANOW, &raw);
    const char query[] = "\0337\033[999;999H\033[6n\0338";
    (void)!write(1, query, sizeof(query) - 1);

    char reply[32];
    size_t len = 0;
    struct pollfd pf = {.fd = 0, .events = POLLIN};
    while (len + 1 < sizeof(reply) && poll(&pf, 1, 100) > 0 && read(0, &reply[len], 1) == 1) {
        if (reply[len++] == 'R') {
            break;
        }
    }
    reply[len] = '\0';
    int rows, cols;
    if (sscanf(reply, "\033[%d;%dR", &rows, &cols) == 2 && rows > 0 && cols > 0) {
        struct winsize ws = {.ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols};
        ioctl(0, TIOCSWINSZ, &ws);
    }
    tcsetattr(0, TCSANOW, &old);
}

static void run_rc(void)
{
    if (access("/etc/rc", R_OK) != 0) {
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGCHLD, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGUSR1, SIG_DFL);
        signal(SIGUSR2, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/vos/bin", 1);
        execl("/bin/sh", "sh", "/etc/rc", (char *)NULL);
        _exit(127);
    }
    while (pid > 0 && waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
    }
}

static void print_issue(void)
{
    int fd = open("/etc/issue", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    char text[4096];
    ssize_t len = read(fd, text, sizeof(text));
    close(fd);
    struct utsname u;
    if (len <= 0 || uname(&u) < 0) {
        return;
    }
    for (ssize_t i = 0; i < len; i++) {
        const char *field = NULL;
        if (text[i] == '\\' && i + 1 < len) {
            switch (text[i + 1]) {
            case 's': field = u.sysname; break;
            case 'n': field = u.nodename; break;
            case 'r': field = u.release; break;
            case 'm': field = u.machine; break;
            case '\\': field = "\\"; break;
            }
        }
        if (field) {
            (void)!write(1, field, strlen(field));
            i++;
        } else {
            (void)!write(1, &text[i], 1);
        }
    }
}

static pid_t start_console_session(const struct termios *tty_mode)
{
    pid_t pid = fork();
    if (pid != 0) {
        return pid;
    }
    signal(SIGCHLD, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    setsid();
    ioctl(0, TIOCSCTTY, 1);
    if (tty_mode) {
        tcsetattr(0, TCSANOW, tty_mode);
    }
    setenv("TERM", "xterm", 1);
    setenv("PATH", "/bin:/sbin:/usr/bin:/usr/vos/bin", 1);
    if (access("/bin/login", X_OK) == 0) {
        print_issue();
        execl("/bin/login", "login", (char *)NULL);
    }

    const struct passwd *pw = getpwuid(0);
    const char *shell = pw && pw->pw_shell[0] ? pw->pw_shell : "/bin/sh";
    setenv("HOME", pw ? pw->pw_dir : "/", 1);
    setenv("USER", "root", 1);
    setenv("LOGNAME", "root", 1);
    setenv("SHELL", shell, 1);
    setenv("TERM", "xterm", 1);
    setenv("PATH", "/bin:/sbin:/usr/bin:/usr/vos/bin", 1);
    if (chdir(getenv("HOME")) != 0) {
        (void)!chdir("/");
    }
    const char *name = strrchr(shell, '/');
    char argv0[64];
    snprintf(argv0, sizeof(argv0), "-%s", name ? name + 1 : shell);
    execl(shell, argv0, (char *)NULL);
    execl("/bin/vsh", "vsh", (char *)NULL);
    perror("launchd: cannot start a shell");
    _exit(1);
}

static void on_hup(int sig)
{
    (void)sig;
    reload_flag = 1;
    write_sig_byte();
}

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s;
}

static bool parse_bool(const char *v, bool def)
{
    if (!v || !*v) {
        return def;
    }
    if (strcasecmp(v, "yes") == 0 || strcasecmp(v, "true") == 0 || strcmp(v, "1") == 0) {
        return true;
    }
    if (strcasecmp(v, "no") == 0 || strcasecmp(v, "false") == 0 || strcmp(v, "0") == 0) {
        return false;
    }
    return def;
}

static void free_argv(struct service *svc)
{
    for (int i = 0; i < svc->argc; i++) {
        free(svc->argv[i]);
        svc->argv[i] = NULL;
    }
    svc->argc = 0;
}

static int parse_exec(const char *line, char *argv[MAX_ARGS + 1])
{
    int argc = 0;
    const char *p = line;
    char buf[MAX_LINE];

    while (*p && argc < MAX_ARGS) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        size_t len = 0;
        char quote = 0;
        while (*p) {
            if (quote) {
                if (*p == quote) {
                    quote = 0;
                    p++;
                    continue;
                }
                if (quote == '"' && *p == '\\' && p[1]) {
                    p++;
                }
            } else {
                if (isspace((unsigned char)*p)) {
                    break;
                }
                if (*p == '\'' || *p == '"') {
                    quote = *p++;
                    continue;
                }
                if (*p == '\\' && p[1]) {
                    p++;
                }
            }
            if (len + 1 < sizeof(buf)) {
                buf[len++] = *p;
            }
            p++;
        }
        buf[len] = '\0';
        char *dup = strdup(buf);
        if (!dup) {
            break;
        }
        argv[argc++] = dup;
    }
    argv[argc] = NULL;
    return argc;
}

static bool parse_service_file(const char *path, const char *filename, struct service *out)
{
    memset(out, 0, sizeof(*out));
    out->used = true;
    out->enabled = true;
    out->port_mode = 0666;
    out->wait_timeout_ms = 10000;
    out->restart_delay_ms = 500;
    out->port_fd = -1;
    out->pid = -1;
    snprintf(out->stdout_path, sizeof(out->stdout_path), "/dev/null");
    snprintf(out->stderr_path, sizeof(out->stderr_path), "/dev/null");

    // Default name is filename stem without ".conf"
    size_t flen = strlen(filename);
    size_t stem = (flen > 5 && strcmp(filename + flen - 5, ".conf") == 0) ? flen - 5 : flen;
    if (stem >= sizeof(out->name)) {
        stem = sizeof(out->name) - 1;
    }
    memcpy(out->name, filename, stem);
    out->name[stem] = '\0';

    FILE *f = fopen(path, "re");
    if (!f) {
        return false;
    }

    bool keepalive_set = false;
    char line[MAX_LINE];
    while (fgets(line, sizeof(line), f)) {
        char *s = trim(line);
        if (*s == '\0' || *s == '#') {
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);

        if (strcmp(key, "name") == 0 && *val) {
            snprintf(out->name, sizeof(out->name), "%s", val);
        } else if (strcmp(key, "exec") == 0) {
            snprintf(out->exec_raw, sizeof(out->exec_raw), "%s", val);
        } else if (strcmp(key, "keepalive") == 0) {
            out->keepalive = parse_bool(val, true);
            keepalive_set = true;
        } else if (strcmp(key, "on_demand") == 0) {
            out->on_demand = parse_bool(val, false);
        } else if (strcmp(key, "port") == 0) {
            snprintf(out->port_path, sizeof(out->port_path), "%s", val);
        } else if (strcmp(key, "port_mode") == 0) {
            unsigned long m = strtoul(val, NULL, 8);
            if (m <= 07777) {
                out->port_mode = (unsigned)m;
            }
        } else if (strcmp(key, "condition_path") == 0) {
            snprintf(out->condition_path, sizeof(out->condition_path), "%s", val);
        } else if (strcmp(key, "condition_absent") == 0) {
            snprintf(out->condition_absent, sizeof(out->condition_absent), "%s", val);
        } else if (strcmp(key, "wait_path") == 0) {
            snprintf(out->wait_path, sizeof(out->wait_path), "%s", val);
        } else if (strcmp(key, "wait_timeout_ms") == 0) {
            int v = atoi(val);
            if (v >= 0 && v <= 120000) {
                out->wait_timeout_ms = v;
            }
        } else if (strcmp(key, "restart_delay_ms") == 0) {
            int v = atoi(val);
            if (v < 50) {
                v = 50;
            }
            if (v > 60000) {
                v = 60000;
            }
            out->restart_delay_ms = v;
        } else if (strcmp(key, "stdout") == 0 && *val) {
            snprintf(out->stdout_path, sizeof(out->stdout_path), "%s", val);
        } else if (strcmp(key, "stderr") == 0 && *val) {
            snprintf(out->stderr_path, sizeof(out->stderr_path), "%s", val);
        } else if (strcmp(key, "env") == 0 && *val && out->nenvs < MAX_ENVS) {
            snprintf(out->envs[out->nenvs++], MAX_PATH, "%s", val);
        } else if (strcmp(key, "enabled") == 0) {
            out->enabled = parse_bool(val, true);
        }
    }
    fclose(f);

    if (!keepalive_set) {
        out->keepalive = !out->on_demand;
    }
    if (out->exec_raw[0] == '\0') {
        return false;
    }
    out->argc = parse_exec(out->exec_raw, out->argv);
    return out->argc > 0;
}

static bool service_conditions_met(const struct service *svc)
{
    if (!svc->enabled) {
        return false;
    }
    if (svc->condition_path[0] && access(svc->condition_path, F_OK) != 0) {
        return false;
    }
    if (svc->condition_absent[0] && access(svc->condition_absent, F_OK) == 0) {
        return false;
    }
    return true;
}

static void close_service_port(struct service *svc)
{
    if (svc->port_fd >= 0) {
        close(svc->port_fd);
        svc->port_fd = -1;
    }
    if (svc->port_path[0]) {
        unlink(svc->port_path);
    }
}

static void release_service(struct service *svc)
{
    close_service_port(svc);
    free_argv(svc);
    memset(svc, 0, sizeof(*svc));
    svc->port_fd = -1;
    svc->pid = -1;
}

static bool ensure_service_port(struct service *svc)
{
    if (!svc->port_path[0]) {
        return true;
    }
    if (svc->port_fd >= 0) {
        return true;
    }
    int fd = port_create(PORT_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    unlink(svc->port_path);
    if (port_publish(fd, svc->port_path, svc->port_mode) != 0) {
        close(fd);
        return false;
    }
    svc->port_fd = fd;
    return true;
}

static void copy_service_config(struct service *dst, const struct service *src)
{
    free_argv(dst);
    snprintf(dst->exec_raw, sizeof(dst->exec_raw), "%s", src->exec_raw);
    dst->argc = parse_exec(dst->exec_raw, dst->argv);
    dst->nenvs = src->nenvs;
    for (int i = 0; i < src->nenvs; i++) {
        snprintf(dst->envs[i], sizeof(dst->envs[i]), "%s", src->envs[i]);
    }
    dst->enabled = src->enabled;
    dst->keepalive = src->keepalive;
    dst->on_demand = src->on_demand;
    snprintf(dst->port_path, sizeof(dst->port_path), "%s", src->port_path);
    dst->port_mode = src->port_mode;
    snprintf(dst->condition_path, sizeof(dst->condition_path), "%s", src->condition_path);
    snprintf(dst->condition_absent, sizeof(dst->condition_absent), "%s", src->condition_absent);
    snprintf(dst->wait_path, sizeof(dst->wait_path), "%s", src->wait_path);
    dst->wait_timeout_ms = src->wait_timeout_ms;
    dst->restart_delay_ms = src->restart_delay_ms;
    snprintf(dst->stdout_path, sizeof(dst->stdout_path), "%s", src->stdout_path);
    snprintf(dst->stderr_path, sizeof(dst->stderr_path), "%s", src->stderr_path);
}

static bool service_config_differs(const struct service *a, const struct service *b)
{
    if (strcmp(a->exec_raw, b->exec_raw) != 0) return true;
    if (a->enabled != b->enabled) return true;
    if (a->keepalive != b->keepalive) return true;
    if (a->on_demand != b->on_demand) return true;
    if (strcmp(a->port_path, b->port_path) != 0) return true;
    if (a->port_mode != b->port_mode) return true;
    if (strcmp(a->condition_path, b->condition_path) != 0) return true;
    if (strcmp(a->condition_absent, b->condition_absent) != 0) return true;
    if (strcmp(a->wait_path, b->wait_path) != 0) return true;
    if (a->wait_timeout_ms != b->wait_timeout_ms) return true;
    if (a->restart_delay_ms != b->restart_delay_ms) return true;
    if (strcmp(a->stdout_path, b->stdout_path) != 0) return true;
    if (strcmp(a->stderr_path, b->stderr_path) != 0) return true;
    if (a->nenvs != b->nenvs) return true;
    for (int i = 0; i < a->nenvs; i++) {
        if (strcmp(a->envs[i], b->envs[i]) != 0) return true;
    }
    return false;
}

static int open_log_fd(const char *path)
{
    if (!path || !*path || strcmp(path, "/dev/null") == 0) {
        return open("/dev/null", O_WRONLY | O_CLOEXEC);
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    }
    return fd;
}

static void spawn_service(struct service *svc)
{
    if (!service_conditions_met(svc)) {
        svc->state = SVC_DISABLED;
        return;
    }
    if (!ensure_service_port(svc)) {
        svc->state = SVC_BACKOFF;
        svc->next_start_ms = now_ms() + (uint64_t)svc->restart_delay_ms;
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        svc->state = SVC_BACKOFF;
        svc->next_start_ms = now_ms() + (uint64_t)svc->restart_delay_ms;
        return;
    }
    if (pid == 0) {
        signal(SIGCHLD, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        setpgid(0, 0);

        int in_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        int out_fd = open_log_fd(svc->stdout_path);
        int err_fd = (strcmp(svc->stderr_path, svc->stdout_path) == 0)
                         ? out_fd
                         : open_log_fd(svc->stderr_path);

        if (in_fd >= 0 && in_fd != 0) {
            dup2(in_fd, 0);
        }
        if (out_fd >= 0 && out_fd != 1) {
            dup2(out_fd, 1);
        }
        if (err_fd >= 0 && err_fd != 2) {
            dup2(err_fd, 2);
        }
        if (in_fd > 2 && in_fd != svc->port_fd) {
            close(in_fd);
        }
        if (out_fd > 2 && out_fd != svc->port_fd) {
            close(out_fd);
        }
        if (err_fd > 2 && err_fd != out_fd && err_fd != svc->port_fd) {
            close(err_fd);
        }

        if (svc->port_fd >= 0) {
            if (svc->port_fd == 3) {
                fcntl(3, F_SETFD, 0);
            } else {
                dup2(svc->port_fd, 3);
            }
            setenv("LAUNCHD_PORT_FD", "3", 1);
            setenv("LAUNCHD_PORT_PATH", svc->port_path, 1);
        }

        setenv("LAUNCHD_SERVICE", svc->name, 1);
        prctl(PR_VOS_SET_OOM_PROTECTED, 1, 0, 0, 0); // a system service: never the OOM victim
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/vos/bin", 1);
        for (int i = 0; i < svc->nenvs; i++) {
            char *eq = strchr(svc->envs[i], '=');
            if (eq) {
                *eq = '\0';
                setenv(svc->envs[i], eq + 1, 1);
                *eq = '=';
            }
        }
        execvp(svc->argv[0], svc->argv);
        _exit(127);
    }

    svc->pid = pid;
    svc->last_start_ms = now_ms();
    svc->state = SVC_RUNNING;
}

static void activate_service(struct service *svc)
{
    if (!service_conditions_met(svc)) {
        close_service_port(svc);
        svc->state = SVC_DISABLED;
        return;
    }
    if (svc->admin_stopped) {
        svc->state = SVC_STOPPED;
        return;
    }
    if (!ensure_service_port(svc)) {
        svc->state = SVC_BACKOFF;
        svc->next_start_ms = now_ms() + (uint64_t)svc->restart_delay_ms;
        return;
    }
    if (svc->on_demand) {
        svc->state = SVC_ARMED;
        return;
    }
    if (svc->wait_path[0] && access(svc->wait_path, F_OK) != 0) {
        svc->state = SVC_WAITING;
        svc->wait_start_ms = now_ms();
        return;
    }
    spawn_service(svc);
}

static void stop_service(struct service *svc, bool restart_after)
{
    svc->restart_pending = restart_after;
    svc->admin_stopped = !restart_after;
    if (svc->pid > 0 && (svc->state == SVC_RUNNING || svc->state == SVC_STOPPING)) {
        if (svc->state != SVC_STOPPING) {
            kill(-svc->pid, SIGTERM);
            svc->state = SVC_STOPPING;
            svc->stop_deadline_ms = now_ms() + 1500ULL;
        }
        return;
    }
    svc->pid = -1;
    if (restart_after) {
        svc->restart_pending = false;
        activate_service(svc);
    } else {
        svc->state = service_conditions_met(svc) ? SVC_STOPPED : SVC_DISABLED;
    }
}

static int cmp_str_ptr(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static struct service *find_service(const char *name)
{
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (services[i].used && !services[i].removed && strcmp(services[i].name, name) == 0) {
            return &services[i];
        }
    }
    return NULL;
}

static struct service *alloc_service(void)
{
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (!services[i].used) {
            memset(&services[i], 0, sizeof(services[i]));
            services[i].used = true;
            services[i].port_fd = -1;
            services[i].pid = -1;
            return &services[i];
        }
    }
    return NULL;
}

static void load_configs(bool is_reload)
{
    DIR *dir = opendir(opt_config_dir);
    if (!dir) {
        if (is_reload) {
            return;
        }
        return;
    }

    char *files[MAX_SERVICES];
    int nfiles = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && nfiles < MAX_SERVICES) {
        size_t len = strlen(de->d_name);
        if (len > 5 && strcmp(de->d_name + len - 5, ".conf") == 0) {
            files[nfiles] = strdup(de->d_name);
            if (files[nfiles]) {
                nfiles++;
            }
        }
    }
    closedir(dir);

    if (nfiles > 1) {
        qsort(files, (size_t)nfiles, sizeof(files[0]), cmp_str_ptr);
    }

    bool seen[MAX_SERVICES];
    memset(seen, 0, sizeof(seen));

    for (int i = 0; i < nfiles; i++) {
        char path[MAX_PATH * 2];
        snprintf(path, sizeof(path), "%s/%s", opt_config_dir, files[i]);
        struct service parsed;
        if (!parse_service_file(path, files[i], &parsed)) {
            free_argv(&parsed);
            free(files[i]);
            continue;
        }
        free(files[i]);

        struct service *existing = find_service(parsed.name);
        if (existing) {
            size_t idx = (size_t)(existing - services);
            seen[idx] = true;
            if (service_config_differs(existing, &parsed)) {
                bool port_changed = strcmp(existing->port_path, parsed.port_path) != 0 ||
                                    existing->port_mode != parsed.port_mode;
                if (port_changed) {
                    close_service_port(existing);
                }
                copy_service_config(existing, &parsed);
                if (!service_conditions_met(existing)) {
                    stop_service(existing, false);
                    close_service_port(existing);
                    existing->state = SVC_DISABLED;
                } else if (existing->pid <= 0 && !existing->admin_stopped) {
                    activate_service(existing);
                } else if (existing->port_path[0]) {
                    ensure_service_port(existing);
                }
            }
            free_argv(&parsed);
        } else {
            struct service *slot = alloc_service();
            if (!slot) {
                free_argv(&parsed);
                continue;
            }
            size_t idx = (size_t)(slot - services);
            seen[idx] = true;
            snprintf(slot->name, sizeof(slot->name), "%s", parsed.name);
            copy_service_config(slot, &parsed);
            free_argv(&parsed);
            activate_service(slot);
        }
    }

    if (is_reload) {
        for (int i = 0; i < MAX_SERVICES; i++) {
            if (services[i].used && !services[i].removed && !seen[i]) {
                services[i].removed = true;
                if (services[i].pid > 0) {
                    stop_service(&services[i], false);
                } else {
                    release_service(&services[i]);
                }
            }
        }
    }
}

static void maybe_write_ready(void)
{
    if (ready_written || !opt_ready_file || !opt_ready_file[0]) {
        return;
    }
    bool waiting = false;
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (services[i].used && !services[i].removed && services[i].state == SVC_WAITING) {
            waiting = true;
            break;
        }
    }
    if (!waiting || now_ms() - launchd_start_ms >= 3000ULL) {
        int fd = open(opt_ready_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            close(fd);
        }
        ready_written = true;
    }
}

static void reap_children(void)
{
    int status = 0;
    pid_t pid;
    uint64_t t = now_ms();

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (is_pid1 && pid == console_pid) {
            console_pid = -1;
            if (!shutting_down) {
                uint64_t ran_ms = t >= console_started_ms ? t - console_started_ms : 0;
                console_next_start_ms = (ran_ms < 1000ULL) ? t + 1000ULL : t;
            }
            continue;
        }
        for (int i = 0; i < MAX_SERVICES; i++) {
            struct service *svc = &services[i];
            if (!svc->used || svc->pid != pid) {
                continue;
            }
            svc->pid = -1;
            bool clean_exit = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            uint64_t ran_ms = t >= svc->last_start_ms ? t - svc->last_start_ms : 0;

            if (svc->removed) {
                release_service(svc);
                break;
            }
            if (svc->restart_pending) {
                svc->restart_pending = false;
                svc->admin_stopped = false;
                activate_service(svc);
                break;
            }
            if (svc->admin_stopped || svc->state == SVC_STOPPING) {
                svc->state = service_conditions_met(svc) ? SVC_STOPPED : SVC_DISABLED;
                break;
            }
            if (!service_conditions_met(svc)) {
                close_service_port(svc);
                svc->state = SVC_DISABLED;
                break;
            }
            if (svc->on_demand) {
                if (clean_exit && ran_ms >= 10) {
                    svc->state = SVC_ARMED;
                } else {
                    svc->restarts++;
                    svc->state = SVC_BACKOFF;
                    svc->next_start_ms = t + (uint64_t)svc->restart_delay_ms;
                }
                break;
            }
            if (svc->keepalive) {
                svc->restarts++;
                svc->state = SVC_BACKOFF;
                svc->next_start_ms = t + (uint64_t)svc->restart_delay_ms;
            } else {
                svc->state = SVC_STOPPED;
            }
            break;
        }
    }
}

static void maybe_start_console(void)
{
    if (!is_pid1 || !console_enabled || !ready_written || shutting_down || console_pid > 0) {
        return;
    }
    uint64_t t = now_ms();
    if (!console_inited) {
        detect_window_size();
        console_have_mode = (tcgetattr(0, &console_tty_mode) == 0);
        console_inited = true;
    }
    if (t < console_next_start_ms) {
        return;
    }
    console_started_ms = t;
    console_pid = start_console_session(console_have_mode ? &console_tty_mode : NULL);
}

static void tick_timers(void)
{
    uint64_t t = now_ms();
    maybe_start_console();
    for (int i = 0; i < MAX_SERVICES; i++) {
        struct service *svc = &services[i];
        if (!svc->used) {
            continue;
        }
        if (svc->state == SVC_WAITING) {
            bool ready = !svc->wait_path[0] || access(svc->wait_path, F_OK) == 0;
            bool timed_out = t >= svc->wait_start_ms + (uint64_t)svc->wait_timeout_ms;
            if (ready || timed_out) {
                spawn_service(svc);
            }
        } else if (svc->state == SVC_BACKOFF) {
            if (t >= svc->next_start_ms) {
                activate_service(svc);
            }
        } else if (svc->state == SVC_STOPPING && svc->pid > 0) {
            if (t >= svc->stop_deadline_ms) {
                kill(-svc->pid, SIGKILL);
                svc->stop_deadline_ms = t + 1000ULL;
            }
        }
    }
}

static int compute_poll_timeout(void)
{
    uint64_t t = now_ms();
    uint64_t best = 5000ULL;
    bool has_deadline = false;

    if (!ready_written) {
        uint64_t rem = (launchd_start_ms + 3000ULL > t) ? (launchd_start_ms + 3000ULL - t) : 0;
        if (rem < best) {
            best = rem;
        }
        has_deadline = true;
    }
    if (is_pid1 && console_enabled && ready_written && console_pid <= 0 && !shutting_down) {
        uint64_t rem = console_next_start_ms > t ? console_next_start_ms - t : 0;
        if (rem < best) {
            best = rem;
        }
        has_deadline = true;
    }

    for (int i = 0; i < MAX_SERVICES; i++) {
        const struct service *svc = &services[i];
        if (!svc->used) {
            continue;
        }
        if (svc->state == SVC_WAITING) {
            if (50ULL < best) {
                best = 50ULL;
            }
            has_deadline = true;
        } else if (svc->state == SVC_BACKOFF) {
            uint64_t rem = svc->next_start_ms > t ? svc->next_start_ms - t : 0;
            if (rem < best) {
                best = rem;
            }
            has_deadline = true;
        } else if (svc->state == SVC_STOPPING) {
            uint64_t rem = svc->stop_deadline_ms > t ? svc->stop_deadline_ms - t : 0;
            if (rem < best) {
                best = rem;
            }
            has_deadline = true;
        }
    }
    return has_deadline ? (int)best : -1;
}

static void send_reply(int reply_fd, uint32_t code, const char *text)
{
    if (reply_fd < 0) {
        return;
    }
    uint32_t len = (uint32_t)strlen(text);
    struct port_msg rep = port_msg_init(code, (void *)text, len);
    (void)port_send(reply_fd, &rep, PORT_NONBLOCK, 0);
    close(reply_fd);
}

// What came with a control message and is not a command: descriptors, and out-of-line memory that
// the kernel has mapped here. Anyone who may write to the control port can send them, so nothing
// of it may be kept.
static void drop_extras(struct port_msg *m, const int32_t *fds)
{
    for (uint32_t i = 0; i < m->nfds && i < CTRL_MAX_FDS; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
        }
    }
    m->nfds = 0;
    if (m->region_len > 0 && m->region != 0) {
        munmap((void *)(uintptr_t)m->region, (size_t)m->region_len);
        m->region = 0;
        m->region_len = 0;
    }
    if (m->reply >= 0) {
        close(m->reply);
        m->reply = -1;
    }
}

// Take a message off the control port. Returns CTRL_GOT with a command to serve, CTRL_DROPPED for
// a message that was thrown away, and CTRL_NONE when the queue holds nothing. A message too large
// for the buffer is read into the larger one and thrown away: left in the queue it would make
// poll() report the port readable for ever, and launchd would spin on it.
#define CTRL_GOT     0
#define CTRL_DROPPED 1
#define CTRL_NONE    2

static int recv_ctrl(struct port_msg *req, char *buf, size_t cap, int32_t *fds)
{
    *req = port_msg_init(0, buf, 0);
    req->capacity = (uint32_t)(cap - 1);
    req->fds = (uint64_t)(uintptr_t)fds;
    req->fd_capacity = CTRL_MAX_FDS;
    if (port_recv(ctrl_fd, req, PORT_NONBLOCK, 0) == 0) {
        return CTRL_GOT;
    }
    if (errno != EMSGSIZE) {
        return CTRL_NONE;
    }
    static char waste[PORT_INLINE_MAX];
    struct port_msg big = port_msg_init(0, waste, 0);
    big.capacity = sizeof(waste);
    big.fds = (uint64_t)(uintptr_t)fds;
    big.fd_capacity = CTRL_MAX_FDS;
    if (port_recv(ctrl_fd, &big, PORT_NONBLOCK, 0) == 0) {
        drop_extras(&big, fds);
    }
    return CTRL_DROPPED;
}

static void handle_ctrl_messages(void)
{
    for (int n = 0; n < 32; n++) {
        char req_buf[256];
        int32_t req_fds[CTRL_MAX_FDS];
        struct port_msg req;
        int got = recv_ctrl(&req, req_buf, sizeof(req_buf), req_fds);
        if (got == CTRL_NONE) {
            break;
        }
        if (got == CTRL_DROPPED) {
            continue;
        }
        if (req.size >= sizeof(req_buf)) {
            req.size = sizeof(req_buf) - 1;
        }
        req_buf[req.size] = '\0';
        char *arg = trim(req_buf);
        for (uint32_t i = 0; i < req.nfds && i < CTRL_MAX_FDS; i++) {
            close(req_fds[i]); // A command carries no descriptors
        }
        if (req.region_len > 0 && req.region != 0) {
            munmap((void *)(uintptr_t)req.region, (size_t)req.region_len);
        }

        char reply[MAX_REPLY];
        reply[0] = '\0';
        uint32_t code = 0;

        bool is_mutating = (req.id == CMD_START || req.id == CMD_STOP ||
                            req.id == CMD_RESTART || req.id == CMD_RELOAD);
        if (is_mutating && req.uid != 0) {
            send_reply(req.reply, EPERM, "permission denied\n");
            continue;
        }

        switch (req.id) {
        case CMD_LIST: {
            bool kv = (strcmp(arg, "kv") == 0 || strcmp(arg, "machine") == 0);
            size_t off = 0;
            if (!kv) {
                off = (size_t)snprintf(reply, sizeof(reply),
                                       "%-16s %-10s %-6s %-8s %s\n",
                                       "NAME", "STATE", "PID", "RESTARTS", "MODE");
            }
            for (int i = 0; i < MAX_SERVICES && off + 192 < sizeof(reply); i++) {
                const struct service *svc = &services[i];
                if (!svc->used || svc->removed) {
                    continue;
                }
                if (kv) {
                    off += (size_t)snprintf(reply + off, sizeof(reply) - off,
                                            "name=%s state=%s pid=%d restarts=%d mode=%s enabled=%s\n",
                                            svc->name, state_name(svc->state),
                                            svc->pid > 0 ? (int)svc->pid : 0,
                                            svc->restarts, mode_name(svc),
                                            svc->enabled ? "true" : "false");
                } else {
                    off += (size_t)snprintf(reply + off, sizeof(reply) - off,
                                            "%-16s %-10s %-6d %-8d %s\n",
                                            svc->name, state_name(svc->state),
                                            svc->pid > 0 ? (int)svc->pid : 0,
                                            svc->restarts, mode_name(svc));
                }
            }
            break;
        }
        case CMD_STATUS: {
            struct service *svc = find_service(arg);
            if (!svc) {
                code = ENOENT;
                snprintf(reply, sizeof(reply), "service not found: %s\n", arg);
            } else {
                snprintf(reply, sizeof(reply),
                         "name=%s state=%s pid=%d restarts=%d mode=%s port=%s\n",
                         svc->name, state_name(svc->state),
                         svc->pid > 0 ? (int)svc->pid : 0,
                         svc->restarts, mode_name(svc),
                         svc->port_path[0] ? svc->port_path : "-");
            }
            break;
        }
        case CMD_START: {
            struct service *svc = find_service(arg);
            if (!svc) {
                code = ENOENT;
                snprintf(reply, sizeof(reply), "service not found: %s\n", arg);
            } else {
                svc->admin_stopped = false;
                svc->restart_pending = false;
                if (!svc->enabled) {
                    svc->enabled = true;
                }
                if (svc->pid <= 0) {
                    activate_service(svc);
                }
                snprintf(reply, sizeof(reply), "started %s (%s)\n", svc->name, state_name(svc->state));
            }
            break;
        }
        case CMD_STOP: {
            struct service *svc = find_service(arg);
            if (!svc) {
                code = ENOENT;
                snprintf(reply, sizeof(reply), "service not found: %s\n", arg);
            } else {
                stop_service(svc, false);
                snprintf(reply, sizeof(reply), "stopping %s (%s)\n", svc->name, state_name(svc->state));
            }
            break;
        }
        case CMD_RESTART: {
            struct service *svc = find_service(arg);
            if (!svc) {
                code = ENOENT;
                snprintf(reply, sizeof(reply), "service not found: %s\n", arg);
            } else {
                stop_service(svc, true);
                snprintf(reply, sizeof(reply), "restarting %s (%s)\n", svc->name, state_name(svc->state));
            }
            break;
        }
        case CMD_RELOAD:
            load_configs(true);
            snprintf(reply, sizeof(reply), "reloaded\n");
            break;
        default:
            code = EINVAL;
            snprintf(reply, sizeof(reply), "unknown command: %u\n", req.id);
            break;
        }

        send_reply(req.reply, code, reply);
    }
}

static void shutdown_all(void)
{
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (services[i].used && services[i].pid > 0) {
            kill(-services[i].pid, SIGTERM);
            services[i].state = SVC_STOPPING;
        }
    }
    if (is_pid1) {
        signal(SIGTERM, SIG_IGN);
        if (console_pid > 0) {
            kill(-console_pid, SIGTERM);
        }
        kill(-1, SIGCONT);
        kill(-1, SIGTERM);
        for (int i = 0; i < 20 && waitpid(-1, NULL, WNOHANG) >= 0; i++) {
            usleep(50000);
        }
        kill(-1, SIGKILL);
    } else {
        uint64_t deadline = now_ms() + 1500ULL;
        while (now_ms() < deadline) {
            int alive = 0;
            int status = 0;
            while (waitpid(-1, &status, WNOHANG) > 0) {
            }
            for (int i = 0; i < MAX_SERVICES; i++) {
                if (services[i].used && services[i].pid > 0 && kill(services[i].pid, 0) == 0) {
                    alive++;
                } else if (services[i].used) {
                    services[i].pid = -1;
                }
            }
            if (alive == 0) {
                break;
            }
            usleep(50000);
        }
    }
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (services[i].used && services[i].pid > 0) {
            kill(-services[i].pid, SIGKILL);
        }
        if (services[i].used) {
            release_service(&services[i]);
        }
    }
    if (ctrl_fd >= 0) {
        close(ctrl_fd);
        ctrl_fd = -1;
    }
    unlink(opt_ctrl_port);
    if (opt_ready_file && opt_ready_file[0]) {
        unlink(opt_ready_file);
    }
    if (sig_pipe[0] >= 0) close(sig_pipe[0]);
    if (sig_pipe[1] >= 0) close(sig_pipe[1]);
    if (is_pid1) {
        sync();
        if (shutdown_how != RB_POWER_OFF) {
            reboot((int)shutdown_how);
        }
    }
}

static int run_daemon(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config-dir") == 0 && i + 1 < argc) {
            opt_config_dir = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            opt_ctrl_port = argv[++i];
        } else if (strcmp(argv[i], "--ready-file") == 0 && i + 1 < argc) {
            opt_ready_file = argv[++i];
        } else if (strcmp(argv[i], "--foreground") == 0) {
            opt_foreground = true;
        } else {
            fprintf(stderr, "usage: launchd [--config-dir DIR] [--port PATH] [--ready-file PATH] [--foreground]\n");
            return 2;
        }
    }

    (void)opt_foreground;
    is_pid1 = (getpid() == 1);
    mkdir("/run", 0755);
    if (!is_pid1) {
        (void)setpgid(0, 0);
    }
    signal(SIGPIPE, SIG_IGN);

    for (int i = 0; i < MAX_SERVICES; i++) {
        services[i].port_fd = -1;
        services[i].pid = -1;
    }

    if (pipe2(sig_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        perror("launchd: pipe2");
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_chld;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);
    sa.sa_handler = on_term;
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    if (is_pid1) {
        sigaction(SIGUSR1, &sa, NULL);
        sigaction(SIGUSR2, &sa, NULL);
        set_hostname();
        run_rc();
        console_enabled = !(access("/dev/fb0", F_OK) == 0 &&
                            access("/etc/vos/no-desktop", F_OK) != 0 &&
                            access("/etc/vos/no-console", F_OK) == 0);
    }
    sa.sa_handler = on_hup;
    sigaction(SIGHUP, &sa, NULL);

    ctrl_fd = port_create(PORT_CLOEXEC | PORT_NONBLOCK);
    if (ctrl_fd < 0) {
        perror("launchd: port_create");
        return 1;
    }
    unlink(opt_ctrl_port);
    if (port_publish(ctrl_fd, opt_ctrl_port, 0666) != 0) {
        perror("launchd: port_publish");
        close(ctrl_fd);
        return 1;
    }
    // port_publish masks mode by umask (022 -> 0644); allow non-root list/status queries.
    (void)chmod(opt_ctrl_port, 0666);

    launchd_start_ms = now_ms();
    load_configs(false);
    maybe_write_ready();
    maybe_start_console();

    while (!shutting_down) {
        struct pollfd fds[MAX_SERVICES + 2];
        int map[MAX_SERVICES + 2];
        nfds_t nfds = 0;

        fds[nfds].fd = sig_pipe[0];
        fds[nfds].events = POLLIN;
        map[nfds++] = -1;

        fds[nfds].fd = ctrl_fd;
        fds[nfds].events = POLLIN;
        map[nfds++] = -2;

        for (int i = 0; i < MAX_SERVICES; i++) {
            const struct service *svc = &services[i];
            if (svc->used && !svc->removed && svc->state == SVC_ARMED && svc->port_fd >= 0) {
                fds[nfds].fd = svc->port_fd;
                fds[nfds].events = POLLIN;
                map[nfds++] = i;
            }
        }

        int timeout = compute_poll_timeout();
        int rc = poll(fds, nfds, timeout);
        if (rc > 0) {
            for (nfds_t k = 0; k < nfds; k++) {
                if (!(fds[k].revents & POLLIN)) {
                    continue;
                }
                if (map[k] == -1) {
                    char drain[64];
                    while (read(sig_pipe[0], drain, sizeof(drain)) > 0) {
                    }
                    reap_children();
                    if (reload_flag) {
                        reload_flag = 0;
                        load_configs(true);
                    }
                } else if (map[k] == -2) {
                    handle_ctrl_messages();
                } else {
                    struct service *svc = &services[map[k]];
                    if (svc->used && !svc->removed && svc->state == SVC_ARMED) {
                        // Do NOT read from svc->port_fd; leave the triggering message queued.
                        spawn_service(svc);
                    }
                }
            }
        }
        reap_children();
        if (reload_flag) {
            reload_flag = 0;
            load_configs(true);
        }
        tick_timers();
        maybe_write_ready();
        maybe_start_console();
    }

    shutdown_all();
    return 0;
}

static int ctl_call(const char *port_path, uint32_t cmd, const char *arg,
                    uint32_t *out_code, char *out_buf, size_t out_cap)
{
    int tx = port_lookup(port_path, PORT_CLOEXEC);
    if (tx < 0) {
        return -1;
    }
    struct port_msg req = port_msg_init(cmd, (void *)arg, arg ? (uint32_t)strlen(arg) : 0);
    struct port_msg rep = port_msg_init(0, out_buf, 0);
    rep.capacity = (uint32_t)(out_cap - 1);
    int rc = port_call(tx, &req, &rep, 5000000000ULL);
    close(tx);
    if (rc != 0) {
        return -1;
    }
    if (rep.size >= out_cap) {
        rep.size = (uint32_t)(out_cap - 1);
    }
    out_buf[rep.size] = '\0';
    if (out_code) {
        *out_code = rep.id;
    }
    return 0;
}

static int run_ctl(int argc, char **argv)
{
    const char *port_path = DEFAULT_CTRL_PORT;
    int idx = 1;
    while (idx < argc && strcmp(argv[idx], "--port") == 0 && idx + 1 < argc) {
        port_path = argv[idx + 1];
        idx += 2;
    }
    if (idx >= argc) {
        fprintf(stderr, "usage: launchctl [--port PATH] <list [--kv|--machine]|status|start|stop|restart|reload> [NAME]\n");
        return 2;
    }

    const char *sub = argv[idx++];
    const char *name = idx < argc ? argv[idx] : "";
    uint32_t cmd = 0;

    if (strcmp(sub, "list") == 0) {
        cmd = CMD_LIST;
        if (strcmp(name, "--kv") == 0 || strcmp(name, "--machine") == 0) {
            name = "kv";
        } else {
            name = "";
        }
    } else if (strcmp(sub, "status") == 0) {
        cmd = CMD_STATUS;
    } else if (strcmp(sub, "start") == 0) {
        cmd = CMD_START;
    } else if (strcmp(sub, "stop") == 0) {
        cmd = CMD_STOP;
    } else if (strcmp(sub, "restart") == 0) {
        cmd = CMD_RESTART;
    } else if (strcmp(sub, "reload") == 0) {
        cmd = CMD_RELOAD;
    } else {
        fprintf(stderr, "launchctl: unknown command '%s'\n", sub);
        return 2;
    }
    if ((cmd == CMD_STATUS || cmd == CMD_START || cmd == CMD_STOP || cmd == CMD_RESTART) && !name[0]) {
        fprintf(stderr, "launchctl: '%s' requires a service name\n", sub);
        return 2;
    }

    char buf[MAX_REPLY];
    uint32_t code = 0;
    if (ctl_call(port_path, cmd, name, &code, buf, sizeof(buf)) != 0) {
        fprintf(stderr, "launchctl: failed to reach launchd at %s: %s\n", port_path, strerror(errno));
        return 1;
    }
    if (code != 0) {
        fputs(buf, stderr);
        return 1;
    }
    fputs(buf, stdout);

    if (cmd == CMD_STOP) {
        uint64_t deadline = now_ms() + 2500ULL;
        while (now_ms() < deadline) {
            char st[512];
            uint32_t st_code = 0;
            if (ctl_call(port_path, CMD_STATUS, name, &st_code, st, sizeof(st)) != 0) {
                break;
            }
            if (st_code != 0 || strstr(st, "state=stopped") || strstr(st, "state=disabled")) {
                break;
            }
            usleep(50000);
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *base = strrchr(argv[0], '/');
    base = base ? base + 1 : argv[0];
    if (strcmp(base, "launchctl") == 0) {
        return run_ctl(argc, argv);
    }
    if (argc >= 2 && strcmp(argv[1], "ctl") == 0) {
        return run_ctl(argc - 1, argv + 1);
    }
    return run_daemon(argc, argv);
}
