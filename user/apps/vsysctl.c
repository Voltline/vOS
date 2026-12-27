// FILE: user/apps/vsysctl.c
// Root system control helper for vOS System Settings (Phase 30 E3).
// Usage:
//   vsysctl date
//   vsysctl date set <@epoch|epoch|YYYY-MM-DDTHH:MM:SSZ|YYYY-MM-DD HH:MM:SS>
//   vsysctl hostname
//   vsysctl hostname set <NAME>
//   vsysctl ntp
//   vsysctl ntp on [SERVER]
//   vsysctl ntp off
//   vsysctl net show
//   vsysctl net dhcp <IFACE>
//   vsysctl net static <IFACE> <ADDR/PREFIX> [GW]
//   vsysctl net apply
//   vsysctl net dns <A> [B...]
//   vsysctl storage
//
// All stdout output uses key=value lines.

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/route.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HOSTNAME_FILE   "/etc/hostname"
#define RESOLV_FILE     "/etc/resolv.conf"
#define NTP_CONF_FILE   "/etc/vos/ntp.conf"
#define NTP_STATE_FILE  "/run/vsntpd.state"
#define VSNTPD_UNIT     "/etc/launchd/vsntpd.conf"
#define NET_CONF_FILE   "/etc/vos/net.conf"
#define ROUTE_PROC_FILE "/proc/net/route"
#define LAUNCHCTL_BIN   "/usr/bin/launchctl"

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

static void mkdir_p_parent(const char *path)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp) {
        return;
    }
    *slash = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static int atomic_write_text(const char *path, const char *content, mode_t mode)
{
    mkdir_p_parent(path);
    char tmp[320];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) {
        perror(path);
        return -1;
    }
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    if (fputs(content, f) == EOF || fflush(f) != 0 || fclose(f) != 0 || rename(tmp, path) != 0) {
        perror(path);
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int require_root(const char *action)
{
    if (geteuid() != 0) {
        fprintf(stderr, "vsysctl: %s requires root\n", action);
        return 1;
    }
    return 0;
}

static int run_cmd(char *const argv[], int quiet)
{
    pid_t pid = fork();
    if (pid < 0) {
        perror("vsysctl: fork");
        return -1;
    }
    if (pid == 0) {
        if (quiet) {
            int dn = open("/dev/null", O_WRONLY | O_CLOEXEC);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                dup2(dn, STDERR_FILENO);
                close(dn);
            }
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

static int run_cmd_capture(char *const argv[], char *out, size_t cap)
{
    out[0] = '\0';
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
        execv(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    size_t off = 0;
    while (off + 1 < cap) {
        ssize_t r = read(pfd[0], out + off, cap - off - 1);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (r == 0) {
            break;
        }
        off += (size_t)r;
    }
    out[off] = '\0';
    close(pfd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void read_kv_file(const char *path, const char *key, char *out, size_t cap)
{
    out[0] = '\0';
    FILE *f = fopen(path, "r");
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
        if (strcmp(k, key) == 0) {
            snprintf(out, cap, "%s", v);
            break;
        }
    }
    fclose(f);
}

static void format_iso_utc(time_t sec, char *out, size_t cap)
{
    struct tm tm;
    if (!gmtime_r(&sec, &tm)) {
        snprintf(out, cap, "%s", "1970-01-01T00:00:00Z");
        return;
    }
    strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static int parse_time_spec(const char *spec, time_t *out)
{
    if (!spec || !spec[0]) {
        return -1;
    }
    const char *num = spec[0] == '@' ? spec + 1 : spec;
    int all_digits = num[0] != '\0';
    for (const char *p = num; *p; p++) {
        if (!isdigit((unsigned char)*p)) {
            all_digits = 0;
            break;
        }
    }
    if (all_digits) {
        char *end = NULL;
        errno = 0;
        unsigned long long v = strtoull(num, &end, 10);
        if (errno != 0 || !end || *end != '\0' || v < 1000000000ULL || v > 0xffffffffULL) {
            return -1;
        }
        *out = (time_t)v;
        return 0;
    }
    int year = 0, mon = 0, day = 0, hour = 0, min = 0, sec = 0;
    char extra = 0;
    if (sscanf(spec, "%4d-%2d-%2dT%2d:%2d:%2dZ%c", &year, &mon, &day, &hour, &min, &sec, &extra) != 6 &&
        sscanf(spec, "%4d-%2d-%2d %2d:%2d:%2d%c", &year, &mon, &day, &hour, &min, &sec, &extra) != 6) {
        return -1;
    }
    if (year < 2001 || year > 2106 || mon < 1 || mon > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 59) {
        return -1;
    }
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = year - 1900;
    tm.tm_mon = mon - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = min;
    tm.tm_sec = sec;
    time_t t = timegm(&tm);
    if (t < (time_t)1000000000 || (uint64_t)t > 0xffffffffULL) {
        return -1;
    }
    *out = t;
    return 0;
}

static int cmd_date(int argc, char **argv)
{
    if (argc == 0) {
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
            perror("vsysctl: clock_gettime");
            return 1;
        }
        char iso[32];
        format_iso_utc(ts.tv_sec, iso, sizeof(iso));
        printf("epoch=%lld\niso=%s\n", (long long)ts.tv_sec, iso);
        return 0;
    }
    if (strcmp(argv[0], "set") == 0 && argc >= 2) {
        if (require_root("date set") != 0) {
            return 1;
        }
        time_t sec = 0;
        if (parse_time_spec(argv[1], &sec) != 0) {
            fprintf(stderr, "vsysctl: invalid date '%s'\n", argv[1]);
            return 2;
        }
        struct timespec ts = {.tv_sec = sec, .tv_nsec = 0};
        if (clock_settime(CLOCK_REALTIME, &ts) != 0) {
            perror("vsysctl: clock_settime");
            return 1;
        }
        char iso[32];
        format_iso_utc(sec, iso, sizeof(iso));
        printf("epoch=%lld\niso=%s\n", (long long)sec, iso);
        return 0;
    }
    fprintf(stderr, "usage: vsysctl date [set <SPEC>]\n");
    return 2;
}

static int valid_hostname(const char *name)
{
    if (!name || !name[0]) {
        return 0;
    }
    size_t len = strlen(name);
    if (len == 0 || len > 63 || name[0] == '-' || name[len - 1] == '-') {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '-') {
            return 0;
        }
    }
    return 1;
}

static int cmd_hostname(int argc, char **argv)
{
    if (argc == 0) {
        struct utsname u;
        if (uname(&u) != 0) {
            perror("vsysctl: uname");
            return 1;
        }
        printf("hostname=%s\n", u.nodename);
        return 0;
    }
    if (strcmp(argv[0], "set") == 0 && argc >= 2) {
        if (require_root("hostname set") != 0) {
            return 1;
        }
        if (!valid_hostname(argv[1])) {
            fprintf(stderr, "vsysctl: invalid hostname '%s'\n", argv[1]);
            return 2;
        }
        if (sethostname(argv[1], strlen(argv[1])) != 0) {
            perror("vsysctl: sethostname");
            return 1;
        }
        char content[80];
        snprintf(content, sizeof(content), "%s\n", argv[1]);
        if (atomic_write_text(HOSTNAME_FILE, content, 0644) != 0) {
            return 1;
        }
        printf("hostname=%s\n", argv[1]);
        return 0;
    }
    fprintf(stderr, "usage: vsysctl hostname [set <NAME>]\n");
    return 2;
}

static int valid_ntp_server(const char *s)
{
    if (!s || !s[0]) {
        return 0;
    }
    size_t len = strlen(s);
    if (len > 128) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '.' && c != '-' && c != ':') {
            return 0;
        }
    }
    return 1;
}

static void extract_token(const char *line, const char *key, char *out, size_t cap)
{
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = line;
    while (*p) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t i = 0;
            while (v[i] && v[i] != ' ' && v[i] != '\t' && v[i] != '\n' && v[i] != '\r' &&
                   i + 1 < cap) {
                out[i] = v[i];
                i++;
            }
            out[i] = '\0';
            return;
        }
        while (*p && *p != ' ' && *p != '\t') {
            p++;
        }
    }
}

static int cmd_ntp(int argc, char **argv)
{
    if (argc == 0) {
        char enabled[16], server[128], last_sync[32];
        read_kv_file(NTP_CONF_FILE, "enabled", enabled, sizeof(enabled));
        read_kv_file(NTP_CONF_FILE, "server", server, sizeof(server));
        read_kv_file(NTP_STATE_FILE, "last_sync", last_sync, sizeof(last_sync));
        if (!enabled[0]) {
            snprintf(enabled, sizeof(enabled), "%s", "false");
        }
        if (!server[0]) {
            snprintf(server, sizeof(server), "%s", "pool.ntp.org");
        }
        if (!last_sync[0]) {
            snprintf(last_sync, sizeof(last_sync), "%s", "0");
        }
        char st_buf[512];
        char state[32] = "unknown";
        char *largv[] = {LAUNCHCTL_BIN, "status", "vsntpd", NULL};
        if (run_cmd_capture(largv, st_buf, sizeof(st_buf)) == 0) {
            char tmp[32];
            extract_token(st_buf, "state", tmp, sizeof(tmp));
            if (tmp[0]) {
                snprintf(state, sizeof(state), "%s", tmp);
            }
        }
        printf("enabled=%s\nserver=%s\nstate=%s\nlast_sync=%s\n",
               enabled, server, state, last_sync);
        return 0;
    }

    if (strcmp(argv[0], "on") == 0) {
        if (require_root("ntp on") != 0) {
            return 1;
        }
        char server[128];
        if (argc >= 2) {
            if (!valid_ntp_server(argv[1])) {
                fprintf(stderr, "vsysctl: invalid NTP server '%s'\n", argv[1]);
                return 2;
            }
            snprintf(server, sizeof(server), "%s", argv[1]);
        } else {
            read_kv_file(NTP_CONF_FILE, "server", server, sizeof(server));
            if (!server[0]) {
                snprintf(server, sizeof(server), "%s", "pool.ntp.org");
            }
        }
        char conf[256];
        snprintf(conf, sizeof(conf), "enabled=true\nserver=%s\ninterval=3600\n", server);
        if (atomic_write_text(NTP_CONF_FILE, conf, 0644) != 0) {
            return 1;
        }
        if (atomic_write_text(VSNTPD_UNIT,
                              "name=vsntpd\nexec=/usr/sbin/vsntpd\nkeepalive=yes\nenabled=yes\n",
                              0644) != 0) {
            return 1;
        }
        char *rargv[] = {LAUNCHCTL_BIN, "reload", NULL};
        char *sargv[] = {LAUNCHCTL_BIN, "start", "vsntpd", NULL};
        (void)run_cmd(rargv, 1);
        (void)run_cmd(sargv, 1);
        printf("enabled=true\nserver=%s\n", server);
        return 0;
    }

    if (strcmp(argv[0], "off") == 0) {
        if (require_root("ntp off") != 0) {
            return 1;
        }
        char server[128];
        read_kv_file(NTP_CONF_FILE, "server", server, sizeof(server));
        if (!server[0]) {
            snprintf(server, sizeof(server), "%s", "pool.ntp.org");
        }
        char conf[256];
        snprintf(conf, sizeof(conf), "enabled=false\nserver=%s\ninterval=3600\n", server);
        if (atomic_write_text(NTP_CONF_FILE, conf, 0644) != 0) {
            return 1;
        }
        if (atomic_write_text(VSNTPD_UNIT,
                              "name=vsntpd\nexec=/usr/sbin/vsntpd\nkeepalive=yes\nenabled=no\n",
                              0644) != 0) {
            return 1;
        }
        char *targv[] = {LAUNCHCTL_BIN, "stop", "vsntpd", NULL};
        char *rargv[] = {LAUNCHCTL_BIN, "reload", NULL};
        (void)run_cmd(targv, 1);
        (void)run_cmd(rargv, 1);
        printf("enabled=false\nserver=%s\n", server);
        return 0;
    }

    fprintf(stderr, "usage: vsysctl ntp [on [SERVER] | off]\n");
    return 2;
}

static int mask_to_prefix(uint32_t mask_net)
{
    uint32_t m = ntohl(mask_net);
    int prefix = 0;
    for (int i = 31; i >= 0; i--) {
        if (m & (1U << i)) {
            prefix++;
        } else {
            break;
        }
    }
    return prefix;
}

static void read_default_gateway(char *out, size_t cap)
{
    out[0] = '\0';
    FILE *f = fopen(ROUTE_PROC_FILE, "r");
    if (!f) {
        return;
    }
    char line[256];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        char iface[32];
        unsigned long dst = 0, gw = 0;
        if (sscanf(line, "%31s %lx %lx", iface, &dst, &gw) == 3 && dst == 0 && gw != 0) {
            struct in_addr addr;
            addr.s_addr = (in_addr_t)gw;
            inet_ntop(AF_INET, &addr, out, (socklen_t)cap);
            break;
        }
    }
    fclose(f);
}

static void read_dns_list(char *out, size_t cap)
{
    out[0] = '\0';
    FILE *f = fopen(RESOLV_FILE, "r");
    if (!f) {
        return;
    }
    char line[256];
    size_t off = 0;
    while (fgets(line, sizeof(line), f)) {
        trim_inplace(line);
        if (strncmp(line, "nameserver", 10) != 0 ||
            (line[10] != ' ' && line[10] != '\t')) {
            continue;
        }
        char *ip = line + 10;
        trim_inplace(ip);
        if (!ip[0]) {
            continue;
        }
        off += (size_t)snprintf(out + off, cap - off, "%s%s", off > 0 ? "," : "", ip);
        if (off + 1 >= cap) {
            break;
        }
    }
    fclose(f);
}

static void print_iface_info(int sock, const char *ifname, int is_primary)
{
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);

    int up = 0;
    if (ioctl(sock, SIOCGIFFLAGS, &ifr) == 0) {
        up = (ifr.ifr_flags & IFF_UP) != 0;
    }
    printf("%s.up=%s\n", ifname, up ? "true" : "false");

    if (is_primary) {
        char mode[32];
        read_kv_file(NET_CONF_FILE, "mode", mode, sizeof(mode));
        printf("%s.mode=%s\n", ifname, mode[0] ? mode : "dhcp");
    }

    char addr_s[INET_ADDRSTRLEN] = "";
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    if (ioctl(sock, SIOCGIFADDR, &ifr) == 0) {
        struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
        inet_ntop(AF_INET, &sin->sin_addr, addr_s, sizeof(addr_s));
    }
    printf("%s.addr=%s\n", ifname, addr_s);

    char mask_s[INET_ADDRSTRLEN] = "";
    int prefix = 0;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    if (ioctl(sock, SIOCGIFNETMASK, &ifr) == 0) {
        struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_netmask;
        inet_ntop(AF_INET, &sin->sin_addr, mask_s, sizeof(mask_s));
        prefix = mask_to_prefix(sin->sin_addr.s_addr);
    }
    if (is_primary) {
        printf("%s.netmask=%s\n", ifname, mask_s);
    }
    printf("%s.prefix=%d\n", ifname, prefix);

    if (is_primary) {
        char gw[INET_ADDRSTRLEN];
        read_default_gateway(gw, sizeof(gw));
        printf("%s.gateway=%s\n", ifname, gw);

        memset(&ifr, 0, sizeof(ifr));
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
        if (ioctl(sock, SIOCGIFHWADDR, &ifr) == 0) {
            const unsigned char *m = (const unsigned char *)ifr.ifr_hwaddr.sa_data;
            printf("%s.mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
                   ifname, m[0], m[1], m[2], m[3], m[4], m[5]);
        }
        memset(&ifr, 0, sizeof(ifr));
        snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
        if (ioctl(sock, SIOCGIFMTU, &ifr) == 0) {
            printf("%s.mtu=%d\n", ifname, ifr.ifr_mtu);
        }
    }
}

static int cmd_net_show(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0) {
        perror("vsysctl: socket");
        return 1;
    }
    printf("iface=eth0\n");
    print_iface_info(sock, "eth0", 1);
    print_iface_info(sock, "lo", 0);
    close(sock);
    char dns[256];
    read_dns_list(dns, sizeof(dns));
    printf("dns=%s\n", dns);
    return 0;
}

static int apply_static_net(const char *iface, const char *ip_str, int prefix, const char *gw_str)
{
    struct in_addr addr, mask, gw;
    if (inet_pton(AF_INET, ip_str, &addr) != 1 || prefix < 1 || prefix > 32) {
        fprintf(stderr, "vsysctl: invalid static address '%s/%d'\n", ip_str, prefix);
        return 2;
    }
    mask.s_addr = htonl(prefix == 32 ? 0xffffffffU : (~0U << (32 - prefix)));
    int has_gw = (gw_str && gw_str[0] != '\0');
    if (has_gw) {
        if (inet_pton(AF_INET, gw_str, &gw) != 1) {
            fprintf(stderr, "vsysctl: invalid gateway '%s'\n", gw_str);
            return 2;
        }
        if ((addr.s_addr & mask.s_addr) != (gw.s_addr & mask.s_addr)) {
            fprintf(stderr, "vsysctl: gateway '%s' is not on subnet '%s/%d'\n",
                    gw_str, ip_str, prefix);
            return 2;
        }
    }

    int sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0) {
        perror("vsysctl: socket");
        return 1;
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", iface);
    ifr.ifr_flags = IFF_UP;
    if (ioctl(sock, SIOCSIFFLAGS, &ifr) != 0) {
        perror("vsysctl: SIOCSIFFLAGS");
        close(sock);
        return 1;
    }

    // Set address FIRST, then netmask: kernel/net/net.c resets netmask on SIOCSIFADDR.
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", iface);
    struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
    sin->sin_family = AF_INET;
    sin->sin_addr = addr;
    if (ioctl(sock, SIOCSIFADDR, &ifr) != 0) {
        perror("vsysctl: SIOCSIFADDR");
        close(sock);
        return 1;
    }

    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", iface);
    sin = (struct sockaddr_in *)&ifr.ifr_netmask;
    sin->sin_family = AF_INET;
    sin->sin_addr = mask;
    if (ioctl(sock, SIOCSIFNETMASK, &ifr) != 0) {
        perror("vsysctl: SIOCSIFNETMASK");
        close(sock);
        return 1;
    }

    struct rtentry rt;
    memset(&rt, 0, sizeof(rt));
    ((struct sockaddr_in *)&rt.rt_dst)->sin_family = AF_INET;
    ((struct sockaddr_in *)&rt.rt_genmask)->sin_family = AF_INET;
    ((struct sockaddr_in *)&rt.rt_gateway)->sin_family = AF_INET;
    rt.rt_flags = RTF_UP;
    (void)ioctl(sock, SIOCDELRT, &rt); // Ignore ESRCH if no default route existed.

    if (has_gw) {
        memset(&rt, 0, sizeof(rt));
        ((struct sockaddr_in *)&rt.rt_dst)->sin_family = AF_INET;
        ((struct sockaddr_in *)&rt.rt_genmask)->sin_family = AF_INET;
        struct sockaddr_in *gwin = (struct sockaddr_in *)&rt.rt_gateway;
        gwin->sin_family = AF_INET;
        gwin->sin_addr = gw;
        rt.rt_flags = RTF_UP | RTF_GATEWAY;
        if (ioctl(sock, SIOCADDRT, &rt) != 0) {
            perror("vsysctl: SIOCADDRT");
            close(sock);
            return 1;
        }
    }
    close(sock);
    return 0;
}

static int parse_cidr(const char *cidr, char *ip_out, size_t ip_cap, int *prefix_out)
{
    const char *slash = strchr(cidr, '/');
    if (!slash) {
        return -1;
    }
    size_t len = (size_t)(slash - cidr);
    if (len == 0 || len >= ip_cap) {
        return -1;
    }
    memcpy(ip_out, cidr, len);
    ip_out[len] = '\0';
    char *end = NULL;
    long p = strtol(slash + 1, &end, 10);
    if (!end || *end != '\0' || p < 1 || p > 32) {
        return -1;
    }
    *prefix_out = (int)p;
    return 0;
}

static int cmd_net(int argc, char **argv)
{
    if (argc == 0 || strcmp(argv[0], "show") == 0) {
        return cmd_net_show();
    }
    if (strcmp(argv[0], "dhcp") == 0 && argc >= 2) {
        if (require_root("net dhcp") != 0) {
            return 1;
        }
        if (strcmp(argv[1], "eth0") != 0) {
            fprintf(stderr, "vsysctl: unsupported interface '%s' (expected eth0)\n", argv[1]);
            return 2;
        }
        char *uargv[] = {"udhcpc", "-i", "eth0", "-q", "-n", "-t", "3", "-T", "1", NULL};
        int rc = run_cmd(uargv, 1);
        if (rc != 0) {
            fprintf(stderr, "vsysctl: udhcpc failed (rc=%d)\n", rc);
            return 1;
        }
        if (atomic_write_text(NET_CONF_FILE, "mode=dhcp\niface=eth0\n", 0644) != 0) {
            return 1;
        }
        return cmd_net_show();
    }
    if (strcmp(argv[0], "static") == 0 && argc >= 3) {
        if (require_root("net static") != 0) {
            return 1;
        }
        if (strcmp(argv[1], "eth0") != 0) {
            fprintf(stderr, "vsysctl: unsupported interface '%s' (expected eth0)\n", argv[1]);
            return 2;
        }
        char ip_str[INET_ADDRSTRLEN];
        int prefix = 0;
        if (parse_cidr(argv[2], ip_str, sizeof(ip_str), &prefix) != 0) {
            fprintf(stderr, "vsysctl: invalid CIDR '%s' (expected ADDR/PREFIX)\n", argv[2]);
            return 2;
        }
        const char *gw = argc >= 4 ? argv[3] : "";
        int rc = apply_static_net("eth0", ip_str, prefix, gw);
        if (rc != 0) {
            return rc;
        }
        char conf[256];
        snprintf(conf, sizeof(conf), "mode=static\niface=eth0\naddr=%s\nprefix=%d\ngateway=%s\n",
                 ip_str, prefix, gw);
        if (atomic_write_text(NET_CONF_FILE, conf, 0644) != 0) {
            return 1;
        }
        return cmd_net_show();
    }
    if (strcmp(argv[0], "apply") == 0) {
        if (require_root("net apply") != 0) {
            return 1;
        }
        char mode[32];
        read_kv_file(NET_CONF_FILE, "mode", mode, sizeof(mode));
        if (strcmp(mode, "static") == 0) {
            char addr[INET_ADDRSTRLEN], prefix_s[16], gw[INET_ADDRSTRLEN];
            read_kv_file(NET_CONF_FILE, "addr", addr, sizeof(addr));
            read_kv_file(NET_CONF_FILE, "prefix", prefix_s, sizeof(prefix_s));
            read_kv_file(NET_CONF_FILE, "gateway", gw, sizeof(gw));
            int prefix = atoi(prefix_s);
            return apply_static_net("eth0", addr, prefix, gw);
        }
        char *uargv[] = {"udhcpc", "-i", "eth0", "-q", "-n", "-t", "3", "-T", "1", NULL};
        return run_cmd(uargv, 1) == 0 ? 0 : 1;
    }
    if (strcmp(argv[0], "dns") == 0 && argc >= 2) {
        if (require_root("net dns") != 0) {
            return 1;
        }
        int count = argc - 1;
        if (count > 4) {
            fprintf(stderr, "vsysctl: at most 4 DNS servers supported\n");
            return 2;
        }
        char content[256];
        char csv[256];
        content[0] = '\0';
        csv[0] = '\0';
        size_t coff = 0, voff = 0;
        for (int i = 0; i < count; i++) {
            struct in_addr check;
            if (inet_pton(AF_INET, argv[1 + i], &check) != 1) {
                fprintf(stderr, "vsysctl: invalid DNS IPv4 '%s'\n", argv[1 + i]);
                return 2;
            }
            coff += (size_t)snprintf(content + coff, sizeof(content) - coff,
                                     "nameserver %s\n", argv[1 + i]);
            voff += (size_t)snprintf(csv + voff, sizeof(csv) - voff,
                                     "%s%s", i > 0 ? "," : "", argv[1 + i]);
        }
        if (atomic_write_text(RESOLV_FILE, content, 0644) != 0) {
            return 1;
        }
        printf("dns=%s\n", csv);
        return 0;
    }
    fprintf(stderr, "usage: vsysctl net <show | dhcp IFACE | static IFACE ADDR/PREFIX [GW] | apply | dns A [B...]>\n");
    return 2;
}

static uint64_t blocks_to_kb(fsblkcnt_t blocks, unsigned long frsize)
{
    uint64_t b = (uint64_t)blocks;
    uint64_t f = (uint64_t)frsize;
    if (f >= 1024ULL) {
        return b * (f / 1024ULL);
    }
    return (b * f) / 1024ULL;
}

struct mount_entry {
    char device[128];
    char target[128];
    char fstype[64];
    uint64_t total_kb;
    uint64_t used_kb;
    uint64_t avail_kb;
    uint64_t files;
    uint64_t files_free;
};

static int cmd_storage(void)
{
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) {
        perror("/proc/mounts");
        return 1;
    }
    struct mount_entry entries[32];
    int count = 0;
    char line[512];
    while (fgets(line, sizeof(line), f) && count < 32) {
        struct mount_entry *e = &entries[count];
        if (sscanf(line, "%127s %127s %63s", e->device, e->target, e->fstype) != 3) {
            continue;
        }
        struct statvfs st;
        memset(&st, 0, sizeof(st));
        if (statvfs(e->target, &st) == 0) {
            unsigned long frsize = st.f_frsize ? st.f_frsize : st.f_bsize;
            e->total_kb = blocks_to_kb(st.f_blocks, frsize);
            uint64_t free_kb = blocks_to_kb(st.f_bfree, frsize);
            e->used_kb = e->total_kb >= free_kb ? (e->total_kb - free_kb) : 0ULL;
            e->avail_kb = blocks_to_kb(st.f_bavail, frsize);
            e->files = (uint64_t)st.f_files;
            e->files_free = (uint64_t)st.f_ffree;
        } else {
            e->total_kb = 0;
            e->used_kb = 0;
            e->avail_kb = 0;
            e->files = 0;
            e->files_free = 0;
        }
        count++;
    }
    fclose(f);

    printf("mount.count=%d\n", count);
    for (int i = 0; i < count; i++) {
        const struct mount_entry *e = &entries[i];
        printf("mount.%d.target=%s\n", i, e->target);
        printf("mount.%d.device=%s\n", i, e->device);
        printf("mount.%d.fstype=%s\n", i, e->fstype);
        printf("mount.%d.total_kb=%llu\n", i, (unsigned long long)e->total_kb);
        printf("mount.%d.used_kb=%llu\n", i, (unsigned long long)e->used_kb);
        printf("mount.%d.avail_kb=%llu\n", i, (unsigned long long)e->avail_kb);
        printf("mount.%d.files=%llu\n", i, (unsigned long long)e->files);
        printf("mount.%d.files_free=%llu\n", i, (unsigned long long)e->files_free);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: vsysctl <date|hostname|ntp|net|storage> ...\n");
        return 2;
    }
    if (strcmp(argv[1], "date") == 0) {
        return cmd_date(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "hostname") == 0) {
        return cmd_hostname(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "ntp") == 0) {
        return cmd_ntp(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "net") == 0) {
        return cmd_net(argc - 2, argv + 2);
    }
    if (strcmp(argv[1], "storage") == 0) {
        return cmd_storage();
    }
    fprintf(stderr, "usage: vsysctl <date|hostname|ntp|net|storage> ...\n");
    return 2;
}
