// FILE: user/apps/sysctl_test.c
// Smoke test for vsysctl and vsntpd (Phase 30 E3).

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "sysctl_test:%d: FAIL: %s (errno=%d)\n", __LINE__, #cond,    \
                    errno);                                                              \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

static int run_capture(char *const argv[], uid_t run_uid, char *out, size_t cap, int *exit_code)
{
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        int dn = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (dn >= 0) {
            dup2(dn, STDERR_FILENO);
            close(dn);
        }
        close(pfd[0]);
        close(pfd[1]);
        if (run_uid != 0 && setuid(run_uid) != 0) {
            _exit(126);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    size_t off = 0;
    while (off + 1 < cap) {
        ssize_t n = read(pfd[0], out + off, cap - off - 1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        off += (size_t)n;
    }
    out[off] = '\0';
    close(pfd[0]);
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) {
        return -1;
    }
    *exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return 0;
}

static void wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xffU);
    p[1] = (uint8_t)((v >> 16) & 0xffU);
    p[2] = (uint8_t)((v >> 8) & 0xffU);
    p[3] = (uint8_t)(v & 0xffU);
}

static int test_sntp_once(time_t target_unix)
{
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    CHECK(s >= 0);
    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_addr.sin_port = 0;
    CHECK(bind(s, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) == 0);
    socklen_t alen = sizeof(bind_addr);
    CHECK(getsockname(s, (struct sockaddr *)&bind_addr, &alen) == 0);
    uint16_t port = ntohs(bind_addr.sin_port);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        char spec[64];
        snprintf(spec, sizeof(spec), "127.0.0.1:%u", (unsigned)port);
        execl("/usr/sbin/vsntpd", "vsntpd", "--once", spec, (char *)NULL);
        _exit(127);
    }

    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t req[64];
    struct sockaddr_in cli;
    socklen_t clen = sizeof(cli);
    ssize_t n = recvfrom(s, req, sizeof(req), 0, (struct sockaddr *)&cli, &clen);
    CHECK(n >= 48 && (req[0] & 0x07U) == 3U);

    uint8_t rep[48];
    memset(rep, 0, sizeof(rep));
    rep[0] = 0x24U; // LI=0, VN=4, Mode=4 (server)
    rep[1] = 2U;    // Stratum 2
    wr_be32(rep + 40, (uint32_t)((uint64_t)target_unix + 2208988800ULL));
    wr_be32(rep + 44, 0U);
    CHECK(sendto(s, rep, sizeof(rep), 0, (struct sockaddr *)&cli, clen) == (ssize_t)sizeof(rep));
    close(s);

    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    struct timespec now;
    CHECK(clock_gettime(CLOCK_REALTIME, &now) == 0);
    CHECK(now.tv_sec >= target_unix && now.tv_sec <= target_unix + 5);
    return 0;
}

int main(void)
{
    char buf[2048];
    int rc = 0;

    // Save original wall clock and hostname so we restore cleanly.
    struct timespec orig_ts;
    CHECK(clock_gettime(CLOCK_REALTIME, &orig_ts) == 0);
    struct utsname orig_u;
    CHECK(uname(&orig_u) == 0);

    // 1. date read / set / non-root deny / restore
    char *date_get[] = {"/usr/bin/vsysctl", "date", NULL};
    CHECK(run_capture(date_get, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "epoch=") != NULL && strstr(buf, "iso=") != NULL);

    char *date_set[] = {"/usr/bin/vsysctl", "date", "set", "2026-06-15T12:34:56Z", NULL};
    CHECK(run_capture(date_set, 1000, buf, sizeof(buf), &rc) == 0 && rc != 0);
    CHECK(run_capture(date_set, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "iso=2026-06-15T12:34:56Z") != NULL);

    char spec_epoch[32];
    snprintf(spec_epoch, sizeof(spec_epoch), "@%lld", (long long)(orig_ts.tv_sec < 1000000000 ? 1700000000 : orig_ts.tv_sec));
    char *date_restore[] = {"/usr/bin/vsysctl", "date", "set", spec_epoch, NULL};
    CHECK(run_capture(date_restore, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);

    // 2. hostname read / invalid / set / restore
    char *hn_get[] = {"/usr/bin/vsysctl", "hostname", NULL};
    CHECK(run_capture(hn_get, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "hostname=") != NULL);

    char *hn_bad[] = {"/usr/bin/vsysctl", "hostname", "set", "-bad", NULL};
    CHECK(run_capture(hn_bad, 0, buf, sizeof(buf), &rc) == 0 && rc == 2);

    char *hn_set[] = {"/usr/bin/vsysctl", "hostname", "set", "vos-test", NULL};
    CHECK(run_capture(hn_set, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "hostname=vos-test") != NULL);
    struct utsname u2;
    CHECK(uname(&u2) == 0 && strcmp(u2.nodename, "vos-test") == 0);

    char *hn_restore[] = {"/usr/bin/vsysctl", "hostname", "set", orig_u.nodename, NULL};
    CHECK(run_capture(hn_restore, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);

    // 3. SNTPv4 loopback sync
    CHECK(test_sntp_once((time_t)1750000000) == 0);
    CHECK(run_capture(date_restore, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);

    // 4. NTP toggle via launchd
    char *ntp_on[] = {"/usr/bin/vsysctl", "ntp", "on", "127.0.0.1", NULL};
    CHECK(run_capture(ntp_on, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "enabled=true") != NULL);

    char *ntp_get[] = {"/usr/bin/vsysctl", "ntp", NULL};
    CHECK(run_capture(ntp_get, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "enabled=true") != NULL && strstr(buf, "server=127.0.0.1") != NULL);

    char *ntp_off[] = {"/usr/bin/vsysctl", "ntp", "off", NULL};
    CHECK(run_capture(ntp_off, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "enabled=false") != NULL);

    // 5. net show / static / dns / dhcp restore
    char *net_show[] = {"/usr/bin/vsysctl", "net", "show", NULL};
    CHECK(run_capture(net_show, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "eth0.addr=") != NULL && strstr(buf, "lo.addr=127.0.0.1") != NULL);

    char *net_static[] = {"/usr/bin/vsysctl", "net", "static", "eth0", "10.0.2.20/24", "10.0.2.2", NULL};
    CHECK(run_capture(net_static, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "eth0.mode=static") != NULL &&
          strstr(buf, "eth0.addr=10.0.2.20") != NULL &&
          strstr(buf, "eth0.prefix=24") != NULL &&
          strstr(buf, "eth0.gateway=10.0.2.2") != NULL);

    char *net_dns[] = {"/usr/bin/vsysctl", "net", "dns", "1.1.1.1", "8.8.8.8", NULL};
    CHECK(run_capture(net_dns, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "dns=1.1.1.1,8.8.8.8") != NULL);

    char *net_dhcp[] = {"/usr/bin/vsysctl", "net", "dhcp", "eth0", NULL};
    CHECK(run_capture(net_dhcp, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "eth0.mode=dhcp") != NULL && strstr(buf, "eth0.addr=10.0.2.15") != NULL);

    // 6. E5: storage mount usage
    char *storage[] = {"/usr/bin/vsysctl", "storage", NULL};
    CHECK(run_capture(storage, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "mount.count=") != NULL && strstr(buf, "mount.0.target=/\n") != NULL &&
          strstr(buf, "fstype=vfs") != NULL);

    // 7. E5: launchctl list --kv (root & non-root) and root-only start/stop
    char *lc_kv[] = {"/usr/bin/launchctl", "list", "--kv", NULL};
    CHECK(run_capture(lc_kv, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "name=telnetd state=") != NULL && strstr(buf, "enabled=") != NULL);
    CHECK(run_capture(lc_kv, 1000, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "name=telnetd state=") != NULL);

    char *lc_stop[] = {"/usr/bin/launchctl", "stop", "telnetd", NULL};
    char *lc_start[] = {"/usr/bin/launchctl", "start", "telnetd", NULL};
    char *lc_status[] = {"/usr/bin/launchctl", "status", "telnetd", NULL};
    CHECK(run_capture(lc_stop, 1000, buf, sizeof(buf), &rc) == 0 && rc != 0);
    CHECK(run_capture(lc_stop, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(run_capture(lc_status, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "state=stopped") != NULL);
    CHECK(run_capture(lc_start, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(run_capture(lc_status, 0, buf, sizeof(buf), &rc) == 0 && rc == 0);
    CHECK(strstr(buf, "state=running") != NULL);

    printf("[TEST] sysctl_test: PASS\n");
    return 0;
}
