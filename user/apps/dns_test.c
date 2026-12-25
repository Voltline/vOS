// FILE: user/apps/dns_test.c
// Phase 22 step 2: test /etc/resolv.conf (from DHCP), /etc/hosts, getaddrinfo (including
// a live UDP DNS query against a local mock DNS responder), and /usr/share/terminfo.

#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <curses.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <term.h>
#include <unistd.h>

static int fail(const char *msg)
{
    fprintf(stderr, "[TEST] dns_test: FAIL: %s (errno=%d: %s)\n", msg, errno, strerror(errno));
    return 1;
}

// Minimal RFC 1035 UDP DNS responder on 127.0.0.1:53 that answers any A query with 10.42.0.7.
struct mock_dns_ctx {
    int sock;
    int served;
};

static void *mock_dns_thread(void *arg)
{
    struct mock_dns_ctx *ctx = (struct mock_dns_ctx *)arg;
    unsigned char buf[512];
    struct sockaddr_in from;
    socklen_t fromlen = sizeof(from);

    for (int i = 0; i < 4; i++) {
        ssize_t n = recvfrom(ctx->sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fromlen);
        if (n < 12) {
            break;
        }
        // Find end of QNAME + QTYPE(2) + QCLASS(2)
        ssize_t qend = 12;
        while (qend < n && buf[qend] != 0) {
            qend += 1 + buf[qend];
        }
        if (qend + 5 > n) {
            continue;
        }
        uint16_t qtype = (uint16_t)((buf[qend + 1] << 8) | buf[qend + 2]);
        ssize_t resp_len = qend + 5;

        // Build DNS response header: QR=1, RD=1, RA=1, QDCOUNT=1
        buf[2] = 0x81;
        buf[3] = 0x80;
        buf[6] = 0x00;
        buf[7] = (qtype == 1) ? 0x01 : 0x00; // Answer A queries; NODATA for AAAA
        buf[8] = buf[9] = buf[10] = buf[11] = 0;

        if (qtype == 1 && resp_len + 16 <= (ssize_t)sizeof(buf)) {
            // Name pointer 0xc00c, TYPE A (1), CLASS IN (1), TTL 60, RDLENGTH 4, 10.42.0.7
            unsigned char ans[16] = {
                0xc0, 0x0c, 0x00, 0x01, 0x00, 0x01,
                0x00, 0x00, 0x00, 0x3c, 0x00, 0x04,
                10, 42, 0, 7
            };
            memcpy(buf + resp_len, ans, sizeof(ans));
            resp_len += (ssize_t)sizeof(ans);
            ctx->served++;
        }
        sendto(ctx->sock, buf, (size_t)resp_len, 0, (struct sockaddr *)&from, fromlen);
        if (ctx->served > 0 && qtype == 1) {
            break;
        }
    }
    return NULL;
}

static int check_ipv4(const char *host, const char *serv, int flags, const char *want_ip, uint16_t want_port)
{
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = flags;

    int rc = getaddrinfo(host, serv, &hints, &res);
    if (rc != 0 || !res) {
        fprintf(stderr, "getaddrinfo(%s, %s) failed: %s\n", host, serv, gai_strerror(rc));
        return -1;
    }
    struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
    uint16_t port = ntohs(sin->sin_port);
    freeaddrinfo(res);
    if (strcmp(ip, want_ip) != 0 || port != want_port) {
        fprintf(stderr, "getaddrinfo(%s): got %s:%u, want %s:%u\n", host, ip, port, want_ip, want_port);
        return -1;
    }
    return 0;
}

static int test_terminfo(const char *term_name, int min_colors)
{
    int err = 0;
    if (setupterm(term_name, STDOUT_FILENO, &err) != OK || err != 1) {
        fprintf(stderr, "setupterm(%s) failed: err=%d\n", term_name, err);
        return -1;
    }
    int colors = tigetnum("colors");
    const char *cup = tigetstr("cup");
    const char *sgr0 = tigetstr("sgr0");
    if (colors < min_colors || !cup || cup == (const char *)-1 || !sgr0 || sgr0 == (const char *)-1) {
        fprintf(stderr, "terminfo(%s): colors=%d cup=%p sgr0=%p\n", term_name, colors, (const void *)cup, (const void *)sgr0);
        return -1;
    }
    return 0;
}

int main(void)
{
    // 1. Check /etc/resolv.conf populated by DHCP (udhcpc)
    FILE *f = fopen("/etc/resolv.conf", "r");
    if (!f) {
        return fail("open /etc/resolv.conf");
    }
    char orig_resolv[512];
    size_t orig_len = fread(orig_resolv, 1, sizeof(orig_resolv) - 1, f);
    orig_resolv[orig_len] = '\0';
    fclose(f);
    if (!strstr(orig_resolv, "nameserver ")) {
        return fail("/etc/resolv.conf missing nameserver entry");
    }
    printf("  resolv.conf ok (%.*s)\n", (int)(orig_len > 0 && orig_resolv[orig_len - 1] == '\n' ? orig_len - 1 : orig_len), orig_resolv);

    // 2. Check /etc/hosts and AI_NUMERICHOST resolution via getaddrinfo
    if (check_ipv4("localhost", "80", 0, "127.0.0.1", 80) != 0) {
        return fail("getaddrinfo(localhost)");
    }
    if (check_ipv4("vos", "22", 0, "10.0.2.15", 22) != 0) {
        return fail("getaddrinfo(vos)");
    }
    if (check_ipv4("10.0.2.2", "53", AI_NUMERICHOST, "10.0.2.2", 53) != 0) {
        return fail("getaddrinfo(numeric)");
    }
    printf("  hosts/numeric getaddrinfo ok\n");

    // 3. Live UDP DNS resolution through musl's stub resolver + /etc/resolv.conf
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        return fail("socket(SOCK_DGRAM)");
    }
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(53);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(sock);
        return fail("bind 127.0.0.1:53");
    }

    struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct mock_dns_ctx ctx = {.sock = sock, .served = 0};
    pthread_t th;
    if (pthread_create(&th, NULL, mock_dns_thread, &ctx) != 0) {
        close(sock);
        return fail("pthread_create mock_dns");
    }

    // Temporarily point /etc/resolv.conf to our local mock DNS server
    f = fopen("/etc/resolv.conf", "w");
    if (!f) {
        close(sock);
        return fail("rewrite /etc/resolv.conf");
    }
    fputs("nameserver 127.0.0.1\n", f);
    fclose(f);

    int dns_rc = check_ipv4("test.vos.local", "8080", 0, "10.42.0.7", 8080);

    // Always restore /etc/resolv.conf before checking result
    f = fopen("/etc/resolv.conf", "w");
    if (f) {
        fwrite(orig_resolv, 1, orig_len, f);
        fclose(f);
    }
    pthread_join(th, NULL);
    close(sock);

    if (dns_rc != 0 || ctx.served < 1) {
        return fail("live UDP DNS getaddrinfo");
    }
    printf("  udp dns getaddrinfo ok (served=%d)\n", ctx.served);

    // 4. Terminfo database entries NOT in ncurses's compiled-in fallback list
    if (test_terminfo("alacritty", 256) != 0) {
        return fail("terminfo alacritty");
    }
    if (test_terminfo("rxvt-256color", 256) != 0) {
        return fail("terminfo rxvt-256color");
    }
    if (test_terminfo("foot", 256) != 0) {
        return fail("terminfo foot");
    }
    printf("  terminfo ok (alacritty, rxvt-256color, foot)\n");

    printf("[TEST] dns_test: PASS\n");
    return 0;
}
