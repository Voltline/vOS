// FILE: user/apps/launchd_test.c
// Smoke test for /sbin/launchd (Phase 27 N3): boot services, keepalive crash restart,
// stop/start control over /run/launchd.port, and on-demand port activation via M3 ports.

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "vos_port.h"

#define CTRL_PORT      "/run/launchd.port"
#define KA_CONF        "/etc/launchd/zz_test_keepalive.conf"
#define KA_PIDFILE     "/tmp/ld_ka.pid"
#define ECHO_CONF      "/etc/launchd/zz_test_echo.conf"
#define ECHO_PORT      "/run/zz_test_echo.port"

#define CMD_LIST    1
#define CMD_STATUS  2
#define CMD_START   3
#define CMD_STOP    4
#define CMD_RESTART 5
#define CMD_RELOAD  6

#define CHECK(expr) do {                                                        \
    if (!(expr)) {                                                              \
        fprintf(stderr, "launchd_test: FAIL line %d: %s (errno=%d)\n",          \
                __LINE__, #expr, errno);                                        \
        goto fail;                                                              \
    }                                                                           \
} while (0)

static int worker_keepalive(const char *pidfile)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", pidfile);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        char buf[32];
        int len = snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
        (void)!write(fd, buf, (size_t)len);
        close(fd);
        rename(tmp, pidfile);
    }
    for (;;) {
        pause();
    }
    return 0;
}

static int worker_ondemand(void)
{
    const char *fd_str = getenv("LAUNCHD_PORT_FD");
    if (!fd_str) {
        return 2;
    }
    int fd = atoi(fd_str);
    if (fd < 0) {
        return 3;
    }
    char in_buf[256];
    struct port_msg req = port_msg_init(0, in_buf, 0);
    req.capacity = sizeof(in_buf) - 1;
    if (port_recv(fd, &req, 0, 5000000000ULL) != 0) {
        return 4;
    }
    if (req.size >= sizeof(in_buf)) {
        req.size = sizeof(in_buf) - 1;
    }
    in_buf[req.size] = '\0';

    char out_buf[300];
    int out_len = snprintf(out_buf, sizeof(out_buf), "echo:%s", in_buf);
    if (req.reply >= 0) {
        struct port_msg rep = port_msg_init((uint32_t)getpid(), out_buf, (uint32_t)out_len);
        (void)port_send(req.reply, &rep, PORT_NONBLOCK, 0);
        close(req.reply);
    }
    return 0;
}

static int ctrl_call(uint32_t cmd, const char *arg, uint32_t *out_code, char *out_buf, size_t out_cap)
{
    int tx = port_lookup(CTRL_PORT, PORT_CLOEXEC);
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

// A field of /proc/PID/status in kB, or -1
static long read_status_kb(const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    char line[256];
    long val = -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, strlen(key)) == 0) {
            val = strtol(line + strlen(key), NULL, 10);
            break;
        }
    }
    fclose(f);
    return val;
}

static int write_text_file(const char *path, const char *content)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return -1;
    }
    size_t len = strlen(content);
    ssize_t n = write(fd, content, len);
    close(fd);
    return (n == (ssize_t)len) ? 0 : -1;
}

static pid_t read_pidfile(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    int p = -1;
    if (fscanf(f, "%d", &p) != 1) {
        p = -1;
    }
    fclose(f);
    return (pid_t)p;
}

static pid_t wait_for_pid_change(const char *path, pid_t old_pid, int timeout_ms)
{
    for (int elapsed = 0; elapsed < timeout_ms; elapsed += 25) {
        pid_t p = read_pidfile(path);
        if (p > 0 && p != old_pid && kill(p, 0) == 0) {
            return p;
        }
        usleep(25000);
    }
    return -1;
}

static int parse_kv_int(const char *status, const char *key)
{
    size_t klen = strlen(key);
    const char *p = status;
    while ((p = strstr(p, key)) != NULL) {
        if (p == status || p[-1] == ' ') {
            if (p[klen] == '=') {
                return atoi(p + klen + 1);
            }
        }
        p += klen;
    }
    return -1;
}

static int wait_for_state(const char *name, const char *want_state, int timeout_ms, char *out, size_t cap)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "state=%s", want_state);
    for (int elapsed = 0; elapsed < timeout_ms; elapsed += 25) {
        uint32_t code = 0;
        if (ctrl_call(CMD_STATUS, name, &code, out, cap) == 0 && code == 0 && strstr(out, needle)) {
            return 0;
        }
        usleep(25000);
    }
    return -1;
}

static void cleanup_test_files(void)
{
    unlink(KA_CONF);
    unlink(ECHO_CONF);
    unlink(KA_PIDFILE);
    unlink(KA_PIDFILE ".tmp");
    char buf[1024];
    uint32_t code = 0;
    (void)ctrl_call(CMD_RELOAD, "", &code, buf, sizeof(buf));
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--worker-keepalive") == 0) {
        return worker_keepalive(argv[2]);
    }
    if (argc >= 2 && strcmp(argv[1], "--worker-ondemand") == 0) {
        return worker_ondemand();
    }

    int ret = 1;
    char buf[4096];
    uint32_t code = 0;

    // 0. Verify launchd is PID 1.
    char comm[64] = {0};
    FILE *cf = fopen("/proc/1/comm", "r");
    CHECK(cf != NULL);
    CHECK(fgets(comm, sizeof(comm), cf) != NULL);
    fclose(cf);
    CHECK(strncmp(comm, "launchd", 7) == 0);
    char exe[128] = {0};
    ssize_t elen = readlink("/proc/1/exe", exe, sizeof(exe) - 1);
    CHECK(elen > 0);
    exe[elen] = '\0';
    CHECK(strcmp(exe, "/sbin/launchd") == 0);

    // 1. Verify launchd control port and boot services.
    CHECK(access(CTRL_PORT, F_OK) == 0);
    CHECK(ctrl_call(CMD_LIST, "", &code, buf, sizeof(buf)) == 0 && code == 0);
    CHECK(strstr(buf, "telnetd") != NULL);
    CHECK(strstr(buf, "dropbear") != NULL);

    CHECK(ctrl_call(CMD_STATUS, "telnetd", &code, buf, sizeof(buf)) == 0 && code == 0);
    CHECK(strstr(buf, "state=running") != NULL);
    CHECK(parse_kv_int(buf, "pid") > 0);

    CHECK(ctrl_call(CMD_STATUS, "dropbear", &code, buf, sizeof(buf)) == 0 && code == 0);
    CHECK(strstr(buf, "state=running") != NULL);
    CHECK(parse_kv_int(buf, "pid") > 0);

    // 2. Keepalive + crash-restart + stop/start.
    unlink(KA_PIDFILE);
    unlink(KA_PIDFILE ".tmp");
    char ka_cfg[512];
    snprintf(ka_cfg, sizeof(ka_cfg),
             "name=zz_test_keepalive\n"
             "exec=/usr/vos/bin/launchd_test --worker-keepalive %s\n"
             "keepalive=yes\n"
             "restart_delay_ms=100\n",
             KA_PIDFILE);
    CHECK(write_text_file(KA_CONF, ka_cfg) == 0);
    CHECK(ctrl_call(CMD_RELOAD, "", &code, buf, sizeof(buf)) == 0 && code == 0);

    pid_t pid1 = wait_for_pid_change(KA_PIDFILE, -1, 3000);
    CHECK(pid1 > 0);
    CHECK(ctrl_call(CMD_STATUS, "zz_test_keepalive", &code, buf, sizeof(buf)) == 0 && code == 0);
    CHECK(strstr(buf, "state=running") != NULL);
    CHECK(parse_kv_int(buf, "pid") == (int)pid1);

    CHECK(kill(pid1, SIGKILL) == 0);
    pid_t pid2 = wait_for_pid_change(KA_PIDFILE, pid1, 3000);
    CHECK(pid2 > 0 && pid2 != pid1);
    CHECK(ctrl_call(CMD_STATUS, "zz_test_keepalive", &code, buf, sizeof(buf)) == 0 && code == 0);
    CHECK(parse_kv_int(buf, "restarts") >= 1);

    CHECK(ctrl_call(CMD_STOP, "zz_test_keepalive", &code, buf, sizeof(buf)) == 0 && code == 0);
    CHECK(wait_for_state("zz_test_keepalive", "stopped", 2500, buf, sizeof(buf)) == 0);
    CHECK(kill(pid2, 0) != 0);
    usleep(350000);
    CHECK(ctrl_call(CMD_STATUS, "zz_test_keepalive", &code, buf, sizeof(buf)) == 0 && code == 0);
    CHECK(strstr(buf, "state=stopped") != NULL);

    CHECK(ctrl_call(CMD_START, "zz_test_keepalive", &code, buf, sizeof(buf)) == 0 && code == 0);
    pid_t pid3 = wait_for_pid_change(KA_PIDFILE, pid2, 3000);
    CHECK(pid3 > 0 && pid3 != pid2);

    // 3. On-demand port activation and re-activation on the same send right.
    char echo_cfg[512];
    snprintf(echo_cfg, sizeof(echo_cfg),
             "name=zz_test_echo\n"
             "exec=/usr/vos/bin/launchd_test --worker-ondemand\n"
             "on_demand=yes\n"
             "port=%s\n"
             "port_mode=0666\n"
             "restart_delay_ms=100\n",
             ECHO_PORT);
    CHECK(write_text_file(ECHO_CONF, echo_cfg) == 0);
    CHECK(ctrl_call(CMD_RELOAD, "", &code, buf, sizeof(buf)) == 0 && code == 0);

    CHECK(wait_for_state("zz_test_echo", "armed", 2000, buf, sizeof(buf)) == 0);
    CHECK(parse_kv_int(buf, "pid") == 0);
    CHECK(access(ECHO_PORT, F_OK) == 0);

    int tx = port_lookup(ECHO_PORT, PORT_CLOEXEC);
    CHECK(tx >= 0);

    // First message triggers spawn.
    const char *msg1 = "hello-launchd-1";
    char rep_buf[256];
    struct port_msg req1 = port_msg_init(1, (void *)msg1, (uint32_t)strlen(msg1));
    struct port_msg rep1 = port_msg_init(0, rep_buf, 0);
    rep1.capacity = sizeof(rep_buf) - 1;
    CHECK(port_call(tx, &req1, &rep1, 5000000000ULL) == 0);
    rep_buf[rep1.size < sizeof(rep_buf) ? rep1.size : sizeof(rep_buf) - 1] = '\0';
    CHECK(strcmp(rep_buf, "echo:hello-launchd-1") == 0);
    uint32_t worker1 = rep1.id;
    CHECK(worker1 > 0);

    // Wait for worker exit and port re-arm.
    CHECK(wait_for_state("zz_test_echo", "armed", 2000, buf, sizeof(buf)) == 0);
    CHECK(parse_kv_int(buf, "pid") == 0);

    // Second message on the SAME send right re-activates a new worker.
    const char *msg2 = "hello-launchd-2";
    struct port_msg req2 = port_msg_init(2, (void *)msg2, (uint32_t)strlen(msg2));
    struct port_msg rep2 = port_msg_init(0, rep_buf, 0);
    rep2.capacity = sizeof(rep_buf) - 1;
    CHECK(port_call(tx, &req2, &rep2, 5000000000ULL) == 0);
    rep_buf[rep2.size < sizeof(rep_buf) ? rep2.size : sizeof(rep_buf) - 1] = '\0';
    CHECK(strcmp(rep_buf, "echo:hello-launchd-2") == 0);
    uint32_t worker2 = rep2.id;
    CHECK(worker2 > 0 && worker2 != worker1);
    close(tx);

    // 4. A message the control port cannot deliver is thrown away: anyone may write to that port,
    // and a message left in the queue would keep launchd spinning on a readable port for ever.
    // The same for a message carrying memory or descriptors, which launchd must not keep.
    int ctl = port_lookup(CTRL_PORT, PORT_CLOEXEC);
    CHECK(ctl >= 0);
    char big[PORT_INLINE_MAX / 16];
    memset(big, 'x', sizeof(big));
    struct port_msg over = port_msg_init(CMD_LIST, big, (uint32_t)sizeof(big));
    CHECK(port_send(ctl, &over, 0, 1000000000ULL) == 0);
    size_t region_len = 64 * 1024;
    void *region = mmap(NULL, region_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(region != MAP_FAILED);
    memset(region, 0x5a, region_len);
    struct port_msg with_region = port_msg_init(CMD_LIST, (void *)"", 0);
    with_region.region = (uint64_t)(uintptr_t)region;
    with_region.region_len = region_len;
    with_region.flags = PORT_MSG_MOVE;
    CHECK(port_send(ctl, &with_region, 0, 1000000000ULL) == 0);
    close(ctl);
    // launchd still answers, and its memory has not grown by the region
    CHECK(ctrl_call(CMD_LIST, "", &code, buf, sizeof(buf)) == 0 && code == 0);
    CHECK(strstr(buf, "telnetd") != NULL);
    long rss_kb = read_status_kb("/proc/1/status", "VmRSS:");
    CHECK(rss_kb > 0 && rss_kb < 8 * 1024);

    // 5. Cleanup and verify launchd unloads removed services and unlinks the port.
    cleanup_test_files();
    for (int i = 0; i < 40; i++) {
        if (access(ECHO_PORT, F_OK) != 0 && kill(pid3, 0) != 0) {
            break;
        }
        usleep(50000);
    }
    CHECK(access(ECHO_PORT, F_OK) != 0);
    CHECK(kill(pid3, 0) != 0);

    printf("[TEST] launchd_test: PASS\n");
    return 0;

fail:
    cleanup_test_files();
    return ret;
}
