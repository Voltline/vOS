// FILE: user/apps/vsntpd.c
// Minimal RFC 4330 SNTPv4 client daemon for vOS (Phase 30 E3).
// Usage:
//   vsntpd                        Run as a daemon configured by /etc/vos/ntp.conf
//   vsntpd --once <host[:port]>   Perform a single SNTP query, set CLOCK_REALTIME, and exit

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define NTP_CONF_PATH  "/etc/vos/ntp.conf"
#define NTP_STATE_PATH "/run/vsntpd.state"
#define NTP_UNIX_DELTA 2208988800ULL

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void trim_inplace(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
    char *p = s;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (p != s) {
        memmove(s, p, strlen(p) + 1);
    }
}

static void write_state(const char *status, const char *server, uint64_t last_sync, int64_t offset_ms)
{
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", NTP_STATE_PATH, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        return;
    }
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(tmp);
        return;
    }
    fprintf(f, "status=%s\nserver=%s\nlast_sync=%llu\noffset_ms=%lld\n",
            status, server, (unsigned long long)last_sync, (long long)offset_ms);
    if (fflush(f) != 0 || fclose(f) != 0 || rename(tmp, NTP_STATE_PATH) != 0) {
        unlink(tmp);
    }
}

static void load_ntp_conf(char *server, size_t server_cap, int *interval_sec)
{
    snprintf(server, server_cap, "%s", "pool.ntp.org");
    *interval_sec = 3600;
    FILE *f = fopen(NTP_CONF_PATH, "r");
    if (!f) {
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        trim_inplace(line);
        if (!line[0] || line[0] == '#') {
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *k = line;
        char *v = eq + 1;
        trim_inplace(k);
        trim_inplace(v);
        if (strcmp(k, "server") == 0 && v[0]) {
            snprintf(server, server_cap, "%s", v);
        } else if (strcmp(k, "interval") == 0 && v[0]) {
            int iv = atoi(v);
            if (iv < 30) {
                iv = 30;
            }
            if (iv > 86400) {
                iv = 86400;
            }
            *interval_sec = iv;
        }
    }
    fclose(f);
}

static int parse_host_port(const char *spec, char *host, size_t host_cap, char *port, size_t port_cap)
{
    if (!spec || !spec[0]) {
        return -1;
    }
    const char *colon = strrchr(spec, ':');
    if (colon && colon != spec && strchr(spec, ':') == colon) {
        size_t hlen = (size_t)(colon - spec);
        if (hlen == 0 || hlen >= host_cap) {
            return -1;
        }
        memcpy(host, spec, hlen);
        host[hlen] = '\0';
        snprintf(port, port_cap, "%s", colon + 1);
        int p = atoi(port);
        if (p <= 0 || p > 65535) {
            return -1;
        }
    } else {
        snprintf(host, host_cap, "%s", spec);
        snprintf(port, port_cap, "%s", "123");
    }
    return 0;
}

static int sntp_sync_once(const char *spec)
{
    char host[128];
    char port[16];
    if (parse_host_port(spec, host, sizeof(host), port, sizeof(port)) != 0) {
        fprintf(stderr, "vsntpd: invalid server '%s'\n", spec);
        return 1;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = NULL;
    int grc = getaddrinfo(host, port, &hints, &res);
    if (grc != 0 || !res) {
        write_state("error", spec, 0, 0);
        return 1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        write_state("error", spec, 0, 0);
        return 1;
    }
    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t req[48];
    memset(req, 0, sizeof(req));
    req[0] = 0x23U; // LI=0, VN=4, Mode=3 (client)

    ssize_t sent = sendto(fd, req, sizeof(req), 0, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (sent != (ssize_t)sizeof(req)) {
        close(fd);
        write_state("error", spec, 0, 0);
        return 1;
    }

    uint8_t rep[128];
    ssize_t got = recvfrom(fd, rep, sizeof(rep), 0, NULL, NULL);
    close(fd);
    if (got < 48) {
        write_state("error", spec, 0, 0);
        return 1;
    }
    uint8_t mode = (uint8_t)(rep[0] & 0x07U);
    uint8_t stratum = rep[1];
    if (mode != 4U || stratum == 0U) {
        write_state("error", spec, 0, 0);
        return 1;
    }
    uint64_t tx_sec = (uint64_t)rd_be32(rep + 40);
    uint64_t tx_frac = (uint64_t)rd_be32(rep + 44);
    if (tx_sec < NTP_UNIX_DELTA) {
        write_state("error", spec, 0, 0);
        return 1;
    }
    uint64_t unix_sec = tx_sec - NTP_UNIX_DELTA;
    if (unix_sec > 0xffffffffULL) {
        write_state("error", spec, 0, 0);
        return 1;
    }
    uint64_t unix_nsec = (tx_frac * 1000000000ULL) >> 32;

    struct timespec before;
    clock_gettime(CLOCK_REALTIME, &before);
    struct timespec target = {
        .tv_sec = (time_t)unix_sec,
        .tv_nsec = (long)unix_nsec,
    };
    if (clock_settime(CLOCK_REALTIME, &target) != 0) {
        perror("vsntpd: clock_settime");
        write_state("error", spec, 0, 0);
        return 1;
    }
    int64_t offset_ms = ((int64_t)target.tv_sec - (int64_t)before.tv_sec) * 1000LL +
                        ((int64_t)target.tv_nsec - (int64_t)before.tv_nsec) / 1000000LL;
    write_state("ok", spec, unix_sec, offset_ms);
    return 0;
}

static void sleep_interruptible(int seconds)
{
    for (int i = 0; i < seconds && !g_stop; i++) {
        sleep(1);
    }
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--once") == 0) {
        if (argc < 3) {
            fprintf(stderr, "usage: vsntpd [--once <host[:port]>]\n");
            return 2;
        }
        return sntp_sync_once(argv[2]);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    int backoff = 30;
    while (!g_stop) {
        char server[128];
        int interval = 3600;
        load_ntp_conf(server, sizeof(server), &interval);
        if (sntp_sync_once(server) == 0) {
            backoff = 30;
            sleep_interruptible(interval);
        } else {
            sleep_interruptible(backoff);
            if (backoff < 300) {
                backoff *= 2;
                if (backoff > 300) {
                    backoff = 300;
                }
            }
        }
    }
    return 0;
}
