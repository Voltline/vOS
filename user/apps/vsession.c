// FILE: user/apps/vsession.c
// vOS session daemon (Phase 23 step G1).
// Listens on /run/vos-session (SOCK_SEQPACKET, 0666) using the same framing as /run/vos-display.
// Authenticates users against /etc/shadow, manages per-user sessions (/run/user/<uid>, vshell,
// ~/.config/vos/autostart), switches the active session on vdisplay via SO_PEERCRED-authorized
// SET_ACTIVE_SESSION / END_SESSION requests, and handles lock, logout, user switching, restart,
// and shutdown.

#define _GNU_SOURCE

#include <sys/prctl.h>
#ifndef PR_VOS_SET_OOM_PROTECTED
#define PR_VOS_SET_OOM_PROTECTED 0x564f0001 // never an OOM victim (kept across exec, not by fork)
#endif
#include <crypt.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <shadow.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SO_PEERCRED
#define SO_PEERCRED 17
#endif

// Wire protocol constants (docs/display-protocol.md).
#define PROTO_HEADER          8
#define PROTO_MAX_MESSAGE     4096
#define PROTO_DISPLAY_OBJ     1

// Display server requests sent by vsession (root only).
#define DP_HELLO              0
#define DP_SET_ACTIVE_SESSION 8
#define DP_END_SESSION        9
#define DP_MEMORY_PRESSURE    17
#define DP_VERSION            1

// Session requests (client -> vsession).
#define SESS_LIST_USERS       0
#define SESS_AUTHENTICATE     1
#define SESS_LOCK             2
#define SESS_LOG_OUT          3
#define SESS_SWITCH_USER      4
#define SESS_RESTART          5
#define SESS_SHUT_DOWN        6
#define SESS_GREETER_HELLO    7
#define SESS_CHANGE_PASSWORD  8
#define SESS_ADD_USER         9
#define SESS_KILL_APP         10
#define SESS_DELETE_USER      11
#define SESS_SET_FULL_NAME    12
#define SESS_SET_USER_PICTURE 13
#define SESS_SET_ADMIN        14

#define USER_PIC_DIR          "/var/lib/vos/users"
#define MAX_PIC_PNG_BYTES     (4 * 1024 * 1024)
#define MAX_PIC_VICON_BYTES   (256 * 1024)

// Session events (vsession -> client).
#define EV_USER               0
#define EV_AUTH_OK            1
#define EV_AUTH_FAILED        2
#define EV_SHOW_LOGIN         3
#define EV_SHOW_LOCK          4
#define EV_USERS_DONE         5
#define EV_SESSION_ERROR      6
#define EV_OP_OK              7

#define MAX_CLIENTS           32
#define MAX_SESSIONS          16

struct msg_buf {
    uint8_t data[PROTO_MAX_MESSAGE];
    size_t len;
};

struct client {
    int fd;
    uid_t uid;
    pid_t pid;
    bool is_greeter;
};

struct session {
    bool active;
    uid_t uid;
    gid_t gid;
    char name[64];
    pid_t shell_pid;
};

static const char *opt_socket = "/run/vos-session";
static const char *opt_display = "/run/vos-display";
static const char *opt_desktop_conf = "/etc/vos/desktop.conf";
static const char *opt_autologin = NULL;
static bool opt_no_display = false;
static bool opt_no_spawn = false;

static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t child_exited = 0;

static int listen_fd = -1;
static int display_fd = -1;
static int mempressure_fd = -1;
static int last_pressure_level = 0;
static uint64_t last_pressure_notify_ms = 0;
static struct client clients[MAX_CLIENTS];
static struct session sessions[MAX_SESSIONS];
static int32_t active_uid = -1;   // -1 = locked / login screen
static int32_t locked_uid = -1;   // >= 0 when locked for a specific user
static pid_t greeter_pid = -1;

static void on_term(int sig)
{
    (void)sig;
    running = 0;
}

static void on_chld(int sig)
{
    (void)sig;
    child_exited = 1;
}

static void write_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void write_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static uint16_t read_u16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void msg_init(struct msg_buf *m, uint32_t obj, uint16_t op)
{
    memset(m->data, 0, PROTO_HEADER);
    write_u32_le(m->data, obj);
    write_u16_le(m->data + 4, op);
    m->len = PROTO_HEADER;
}

static bool msg_i32(struct msg_buf *m, int32_t v)
{
    if (m->len + 4 > PROTO_MAX_MESSAGE) {
        return false;
    }
    write_u32_le(m->data + m->len, (uint32_t)v);
    m->len += 4;
    return true;
}

static bool msg_str(struct msg_buf *m, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    size_t padded = ((n + 3) / 4) * 4;
    if (m->len + 4 + padded > PROTO_MAX_MESSAGE) {
        return false;
    }
    write_u32_le(m->data + m->len, (uint32_t)n);
    m->len += 4;
    if (n > 0) {
        memcpy(m->data + m->len, s, n);
    }
    if (padded > n) {
        memset(m->data + m->len + n, 0, padded - n);
    }
    m->len += padded;
    return true;
}

static int msg_send(int fd, struct msg_buf *m)
{
    if (fd < 0) {
        return -1;
    }
    write_u16_le(m->data + 6, (uint16_t)m->len);
    ssize_t n = send(fd, m->data, m->len, MSG_NOSIGNAL);
    return n == (ssize_t)m->len ? 0 : -1;
}

static void secure_wipe(void *p, size_t n)
{
    volatile unsigned char *v = (volatile unsigned char *)p;
    while (n-- > 0) {
        *v++ = 0;
    }
}

#define AUTH_LIMIT_SLOTS 16
#define AUTH_MAX_FAILS   5
#define AUTH_COOLDOWN_S  2

struct auth_fail_entry {
    char user[64];
    int fails;
    time_t last_fail;
};
static struct auth_fail_entry auth_fails[AUTH_LIMIT_SLOTS];

static bool auth_is_limited(const char *user)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return false;
    }
    for (int i = 0; i < AUTH_LIMIT_SLOTS; i++) {
        if (auth_fails[i].user[0] && strcmp(auth_fails[i].user, user) == 0) {
            if (auth_fails[i].fails >= AUTH_MAX_FAILS &&
                ts.tv_sec - auth_fails[i].last_fail < AUTH_COOLDOWN_S) {
                return true;
            }
            return false;
        }
    }
    return false;
}

static void auth_record_result(const char *user, bool ok)
{
    struct timespec ts;
    time_t now = (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) ? ts.tv_sec : 0;
    int empty = -1;
    for (int i = 0; i < AUTH_LIMIT_SLOTS; i++) {
        if (auth_fails[i].user[0] && strcmp(auth_fails[i].user, user) == 0) {
            if (ok) {
                auth_fails[i].fails = 0;
                auth_fails[i].user[0] = '\0';
            } else {
                auth_fails[i].fails++;
                auth_fails[i].last_fail = now;
            }
            return;
        }
        if (empty < 0 && !auth_fails[i].user[0]) {
            empty = i;
        }
    }
    if (!ok && empty >= 0) {
        snprintf(auth_fails[empty].user, sizeof(auth_fails[empty].user), "%s", user);
        auth_fails[empty].fails = 1;
        auth_fails[empty].last_fail = now;
    }
}

static bool read_str(const uint8_t *data, size_t size, size_t *off, char *out, size_t out_cap)
{
    if (*off + 4 > size) {
        return false;
    }
    uint32_t n = read_u32_le(data + *off);
    *off += 4;
    if (n >= out_cap || n > size - *off) {
        return false;
    }
    size_t padded = (((size_t)n + 3) / 4) * 4;
    if (padded > size - *off) {
        return false;
    }
    if (n > 0) {
        memcpy(out, data + *off, n);
    }
    out[n] = '\0';
    *off += padded;
    return true;
}

static bool const_time_eq(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb) {
        return false;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < la; i++) {
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return diff == 0;
}

static bool verify_password(const char *user, const char *password)
{
    if (!user || !user[0] || !password) {
        return false;
    }
    const struct spwd *sp = getspnam(user);
    if (!sp || !sp->sp_pwdp || !sp->sp_pwdp[0] || sp->sp_pwdp[0] == '!' || sp->sp_pwdp[0] == '*') {
        return false;
    }
    const char *hash = crypt(password, sp->sp_pwdp);
    if (!hash) {
        return false;
    }
    return const_time_eq(hash, sp->sp_pwdp);
}

static uint32_t temp_seq = 0;

static FILE *open_unique_temp(const char *prefix, mode_t mode, char *tmp_path, size_t cap)
{
    for (int attempt = 0; attempt < 8; attempt++) {
        int n = snprintf(tmp_path, cap, "%s.tmp.%ld.%u", prefix, (long)getpid(), ++temp_seq);
        if (n < 0 || (size_t)n >= cap) {
            return NULL;
        }
        int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
        if (fd < 0) {
            if (errno == EEXIST) {
                continue;
            }
            return NULL;
        }
        FILE *f = fdopen(fd, "w");
        if (!f) {
            close(fd);
            unlink(tmp_path);
            return NULL;
        }
        return f;
    }
    return NULL;
}

static bool hash_password_sha256(const char *plain, char *out, size_t cap)
{
    static const char alpha[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789./";
    uint8_t rnd[16];
    int ufd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (ufd < 0) {
        return false;
    }
    size_t got = 0;
    while (got < sizeof(rnd)) {
        ssize_t n = read(ufd, rnd + got, sizeof(rnd) - got);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(ufd);
            return false;
        }
        if (n == 0) {
            close(ufd);
            return false;
        }
        got += (size_t)n;
    }
    close(ufd);
    char setting[24];
    setting[0] = '$';
    setting[1] = '5';
    setting[2] = '$';
    for (int i = 0; i < 16; i++) {
        setting[3 + i] = alpha[rnd[i] & 63];
    }
    setting[19] = '$';
    setting[20] = '\0';
    secure_wipe(rnd, sizeof(rnd));
    const char *h = crypt(plain, setting);
    secure_wipe(setting, sizeof(setting));
    if (!h || h[0] == '*' || strlen(h) + 1 > cap) {
        return false;
    }
    strcpy(out, h);
    return true;
}

static bool update_shadow_hash(const char *username, const char *hash)
{
    char tmp[128];
    FILE *in = fopen("/etc/shadow", "r");
    FILE *out = open_unique_temp("/etc/shadow", 0600, tmp, sizeof(tmp));
    if (!out) {
        if (in) {
            fclose(in);
        }
        return false;
    }
    size_t ulen = strlen(username);
    bool replaced = false;
    char line[512];
    if (in) {
        while (fgets(line, sizeof(line), in)) {
            if (strncmp(line, username, ulen) == 0 && line[ulen] == ':') {
                char *second = strchr(line + ulen + 1, ':');
                if (second) {
                    fprintf(out, "%s:%s%s", username, hash, second);
                } else {
                    fprintf(out, "%s:%s:20000:0:99999:7:::\n", username, hash);
                }
                replaced = true;
            } else {
                fputs(line, out);
            }
        }
        fclose(in);
    }
    if (!replaced) {
        fprintf(out, "%s:%s:20000:0:99999:7:::\n", username, hash);
    }
    if (fflush(out) != 0 || fclose(out) != 0 || rename(tmp, "/etc/shadow") != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static bool valid_username(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n > 31) {
        return false;
    }
    if (!((s[0] >= 'a' && s[0] <= 'z') || s[0] == '_')) {
        return false;
    }
    for (size_t i = 1; i < n; i++) {
        char ch = s[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) {
            return false;
        }
    }
    return true;
}

static bool append_user_to_groups(const char *username)
{
    char tmp[128];
    FILE *in = fopen("/etc/group", "r");
    if (!in) {
        return false;
    }
    FILE *out = open_unique_temp("/etc/group", 0644, tmp, sizeof(tmp));
    if (!out) {
        fclose(in);
        return false;
    }
    char line[512];
    while (fgets(line, sizeof(line), in)) {
        line[strcspn(line, "\r\n")] = '\0';
        bool match = strncmp(line, "video:", 6) == 0 ||
                     strncmp(line, "input:", 6) == 0 ||
                     strncmp(line, "users:", 6) == 0;
        if (match) {
            char *last = strrchr(line, ':');
            if (last && *(last + 1) == '\0') {
                fprintf(out, "%s%s\n", line, username);
            } else {
                fprintf(out, "%s,%s\n", line, username);
            }
        } else {
            fprintf(out, "%s\n", line);
        }
    }
    fclose(in);
    if (fflush(out) != 0 || fclose(out) != 0 || rename(tmp, "/etc/group") != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static uid_t next_free_uid(void)
{
    uid_t max_uid = 999;
    setpwent();
    const struct passwd *pw;
    while ((pw = getpwent()) != NULL) {
        if (pw->pw_uid >= 1000 && pw->pw_uid < 60000 && pw->pw_uid > max_uid) {
            max_uid = pw->pw_uid;
        }
    }
    endpwent();
    return max_uid + 1;
}

static bool mkdir_p(const char *path, mode_t mode)
{
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    return mkdir(tmp, mode) == 0 || errno == EEXIST;
}

static bool remove_tree_nofollow(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        return errno == ENOENT;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path) == 0 || errno == ENOENT;
    }
    DIR *d = opendir(path);
    if (!d) {
        return false;
    }
    struct dirent *de;
    bool ok = true;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[512];
        int n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) {
            ok = false;
            continue;
        }
        if (!remove_tree_nofollow(child)) {
            ok = false;
        }
    }
    closedir(d);
    if (rmdir(path) != 0 && errno != ENOENT) {
        ok = false;
    }
    return ok;
}

static bool remove_user_from_passwd(const char *username)
{
    char tmp[128];
    FILE *in = fopen("/etc/passwd", "r");
    if (!in) {
        return false;
    }
    FILE *out = open_unique_temp("/etc/passwd", 0644, tmp, sizeof(tmp));
    if (!out) {
        fclose(in);
        return false;
    }
    size_t ulen = strlen(username);
    bool found = false;
    char line[512];
    while (fgets(line, sizeof(line), in)) {
        if (strncmp(line, username, ulen) == 0 && line[ulen] == ':') {
            found = true;
            continue;
        }
        fputs(line, out);
    }
    fclose(in);
    if (!found || fflush(out) != 0 || fclose(out) != 0 || rename(tmp, "/etc/passwd") != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static bool remove_user_from_shadow(const char *username)
{
    char tmp[128];
    FILE *in = fopen("/etc/shadow", "r");
    if (!in) {
        return true;
    }
    FILE *out = open_unique_temp("/etc/shadow", 0600, tmp, sizeof(tmp));
    if (!out) {
        fclose(in);
        return false;
    }
    size_t ulen = strlen(username);
    char line[512];
    while (fgets(line, sizeof(line), in)) {
        if (strncmp(line, username, ulen) == 0 && line[ulen] == ':') {
            continue;
        }
        fputs(line, out);
    }
    fclose(in);
    if (fflush(out) != 0 || fclose(out) != 0 || rename(tmp, "/etc/shadow") != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static bool user_in_group(const char *group_name, const char *username)
{
    FILE *in = fopen("/etc/group", "r");
    if (!in) {
        return false;
    }
    size_t glen = strlen(group_name);
    char line[512];
    bool found = false;
    while (fgets(line, sizeof(line), in)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, group_name, glen) != 0 || line[glen] != ':') {
            continue;
        }
        char *last = strrchr(line, ':');
        if (!last || !last[1]) {
            break;
        }
        char *save = NULL;
        for (char *tok = strtok_r(last + 1, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            if (strcmp(tok, username) == 0) {
                found = true;
                break;
            }
        }
        break;
    }
    fclose(in);
    return found;
}

static int count_group_members(const char *group_name)
{
    FILE *in = fopen("/etc/group", "r");
    if (!in) {
        return 0;
    }
    size_t glen = strlen(group_name);
    char line[512];
    char seen[64][64];
    int count = 0;
    while (fgets(line, sizeof(line), in)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, group_name, glen) != 0 || line[glen] != ':') {
            continue;
        }
        char *last = strrchr(line, ':');
        if (!last || !last[1]) {
            break;
        }
        char *save = NULL;
        for (char *tok = strtok_r(last + 1, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            if (!tok[0] || !getpwnam(tok)) {
                continue;
            }
            bool dup = false;
            for (int i = 0; i < count; i++) {
                if (strcmp(seen[i], tok) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup && count < 64) {
                snprintf(seen[count], sizeof(seen[count]), "%s", tok);
                count++;
            }
        }
        break;
    }
    fclose(in);
    return count;
}

static bool set_user_in_group(const char *group_name, int gid, const char *username, bool add)
{
    char tmp[128];
    FILE *in = fopen("/etc/group", "r");
    if (!in) {
        return false;
    }
    FILE *out = open_unique_temp("/etc/group", 0644, tmp, sizeof(tmp));
    if (!out) {
        fclose(in);
        return false;
    }
    size_t glen = strlen(group_name);
    bool seen_group = false;
    char line[512];
    while (fgets(line, sizeof(line), in)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, group_name, glen) == 0 && line[glen] == ':') {
            seen_group = true;
            char *last = strrchr(line, ':');
            if (!last) {
                fprintf(out, "%s\n", line);
                continue;
            }
            *last = '\0';
            char members[512];
            snprintf(members, sizeof(members), "%s", last + 1);
            fprintf(out, "%s:", line);
            bool first = true;
            bool present = false;
            char *save = NULL;
            for (char *tok = strtok_r(members, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
                if (!tok[0]) {
                    continue;
                }
                if (strcmp(tok, username) == 0) {
                    present = true;
                    if (!add) {
                        continue;
                    }
                }
                fprintf(out, "%s%s", first ? "" : ",", tok);
                first = false;
            }
            if (add && !present) {
                fprintf(out, "%s%s", first ? "" : ",", username);
            }
            fprintf(out, "\n");
            continue;
        }
        fprintf(out, "%s\n", line);
    }
    fclose(in);
    if (!seen_group && add) {
        fprintf(out, "%s:x:%d:%s\n", group_name, gid, username);
    }
    if (fflush(out) != 0 || fclose(out) != 0 || rename(tmp, "/etc/group") != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static bool remove_user_from_groups(const char *username)
{
    char tmp[128];
    FILE *in = fopen("/etc/group", "r");
    if (!in) {
        return true;
    }
    FILE *out = open_unique_temp("/etc/group", 0644, tmp, sizeof(tmp));
    if (!out) {
        fclose(in);
        return false;
    }
    char line[512];
    while (fgets(line, sizeof(line), in)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *last = strrchr(line, ':');
        if (!last || *(last + 1) == '\0') {
            fprintf(out, "%s\n", line);
            continue;
        }
        char members[512];
        snprintf(members, sizeof(members), "%s", last + 1);
        *(last + 1) = '\0';
        char rebuilt[512];
        rebuilt[0] = '\0';
        size_t off = 0;
        char *save = NULL;
        for (char *tok = strtok_r(members, ",", &save); tok != NULL;
             tok = strtok_r(NULL, ",", &save)) {
            if (strcmp(tok, username) == 0) {
                continue;
            }
            off += (size_t)snprintf(rebuilt + off, sizeof(rebuilt) - off,
                                    "%s%s", off > 0 ? "," : "", tok);
        }
        fprintf(out, "%s%s\n", line, rebuilt);
    }
    fclose(in);
    if (fflush(out) != 0 || fclose(out) != 0 || rename(tmp, "/etc/group") != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static bool update_passwd_full_name(const char *username, const char *full_name)
{
    char tmp[128];
    FILE *in = fopen("/etc/passwd", "r");
    if (!in) {
        return false;
    }
    FILE *out = open_unique_temp("/etc/passwd", 0644, tmp, sizeof(tmp));
    if (!out) {
        fclose(in);
        return false;
    }
    size_t ulen = strlen(username);
    bool updated = false;
    char line[512];
    while (fgets(line, sizeof(line), in)) {
        if (strncmp(line, username, ulen) == 0 && line[ulen] == ':') {
            char copy[512];
            snprintf(copy, sizeof(copy), "%s", line);
            copy[strcspn(copy, "\r\n")] = '\0';
            char *fields[7];
            int nf = 0;
            char *p = copy;
            fields[nf++] = p;
            while (nf < 7 && (p = strchr(p, ':')) != NULL) {
                *p++ = '\0';
                fields[nf++] = p;
            }
            if (nf == 7) {
                fprintf(out, "%s:%s:%s:%s:%s:%s:%s\n",
                        fields[0], fields[1], fields[2], fields[3],
                        full_name, fields[5], fields[6]);
                updated = true;
                continue;
            }
        }
        fputs(line, out);
    }
    fclose(in);
    if (!updated || fflush(out) != 0 || fclose(out) != 0 || rename(tmp, "/etc/passwd") != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static void read_desktop_autologin(const char *path, char *out, size_t cap)
{
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) {
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p || *p == '#') {
            continue;
        }
        if (strncmp(p, "autologin", 9) == 0) {
            char *q = p + 9;
            while (*q == ' ' || *q == '\t') {
                q++;
            }
            if (*q != '=') {
                continue;
            }
            q++;
            while (*q == ' ' || *q == '\t') {
                q++;
            }
            size_t len = strlen(q);
            while (len > 0 && (q[len - 1] == ' ' || q[len - 1] == '\t')) {
                q[--len] = '\0';
            }
            snprintf(out, cap, "%s", q);
        }
    }
    fclose(f);
}

static void clear_desktop_autologin_if_user(const char *path, const char *username)
{
    char cur[64];
    read_desktop_autologin(path, cur, sizeof(cur));
    if (strcmp(cur, username) != 0) {
        return;
    }
    char tmp[256];
    FILE *in = fopen(path, "r");
    if (!in) {
        return;
    }
    FILE *out = open_unique_temp(path, 0644, tmp, sizeof(tmp));
    if (!out) {
        fclose(in);
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), in)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, "autologin=", 10) == 0) {
            fprintf(out, "autologin=\n");
        } else {
            fputs(line, out);
        }
    }
    fclose(in);
    if (fflush(out) != 0 || fclose(out) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
    }
}

static void unlink_user_pictures(const char *username)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/%s.png", USER_PIC_DIR, username);
    (void)unlink(path);
    snprintf(path, sizeof(path), "%s/%s.vicon", USER_PIC_DIR, username);
    (void)unlink(path);
}

static bool copy_fd_to_file_atomic(int sfd, const char *dst_path, mode_t mode)
{
    char tmp[256];
    FILE *out = open_unique_temp(dst_path, mode, tmp, sizeof(tmp));
    if (!out) {
        return false;
    }
    if (lseek(sfd, 0, SEEK_SET) < 0) {
        fclose(out);
        unlink(tmp);
        return false;
    }
    uint8_t buf[4096];
    ssize_t n;
    bool ok = true;
    while ((n = read(sfd, buf, sizeof(buf))) > 0) {
        if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) {
            ok = false;
            break;
        }
    }
    if (n < 0) {
        ok = false;
    }
    if (!ok || fflush(out) != 0 || fclose(out) != 0 || rename(tmp, dst_path) != 0) {
        if (!ok) {
            fclose(out);
        }
        unlink(tmp);
        return false;
    }
    return true;
}

static void display_disconnect(void)
{
    if (display_fd >= 0) {
        close(display_fd);
        display_fd = -1;
    }
}

static bool display_connect(void)
{
    if (opt_no_display) {
        return false;
    }
    if (display_fd >= 0) {
        return true;
    }
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", opt_display);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    struct msg_buf m;
    msg_init(&m, PROTO_DISPLAY_OBJ, DP_HELLO);
    msg_i32(&m, DP_VERSION);
    if (msg_send(fd, &m) != 0) {
        close(fd);
        return false;
    }
    uint8_t reply[PROTO_MAX_MESSAGE];
    struct pollfd pf = {.fd = fd, .events = POLLIN};
    if (poll(&pf, 1, 500) <= 0 || recv(fd, reply, sizeof(reply), 0) < PROTO_HEADER) {
        close(fd);
        return false;
    }
    display_fd = fd;
    return true;
}

static void display_drain(void)
{
    if (display_fd < 0) {
        return;
    }
    uint8_t buf[PROTO_MAX_MESSAGE];
    for (;;) {
        ssize_t n = recv(display_fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n == 0) {
            display_disconnect();
            return;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            display_disconnect();
            return;
        }
        // Ignore older vdisplay ERROR replies before C5 implements opcodes 8/9.
    }
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool is_protected_comm(const char *comm)
{
    static const char *const keep[] = {
        "init", "login", "vdisplay", "vsession", "vgreeter", "vshell",
        "launchd", "dropbear", "telnetd", "vsh", "bash", "fish", "sh", "ash",
    };
    for (size_t i = 0; i < sizeof(keep) / sizeof(keep[0]); i++) {
        if (strcmp(comm, keep[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool read_proc_status_info(pid_t pid, char comm_out[32], long *rss_kb_out, uid_t *uid_out)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) {
        return false;
    }
    comm_out[0] = '\0';
    *rss_kb_out = 0;
    *uid_out = (uid_t)-1;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "Name:", 5) == 0) {
            const char *p = line + 5;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            size_t len = strcspn(p, "\r\n");
            if (len >= 32) {
                len = 31;
            }
            memcpy(comm_out, p, len);
            comm_out[len] = '\0';
        } else if (strncmp(line, "VmRSS:", 6) == 0) {
            *rss_kb_out = strtol(line + 6, NULL, 10);
        } else if (strncmp(line, "Uid:", 4) == 0) {
            *uid_out = (uid_t)strtoul(line + 4, NULL, 10);
        }
    }
    fclose(f);
    return comm_out[0] != '\0';
}

static void find_top_app(int32_t *out_pid, int32_t *out_rss_kb, char out_comm[32])
{
    *out_pid = 0;
    *out_rss_kb = 0;
    snprintf(out_comm, 32, "-");
    DIR *d = opendir("/proc");
    if (!d) {
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] < '1' || de->d_name[0] > '9') {
            continue;
        }
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid <= 1) {
            continue;
        }
        char comm[32];
        long rss_kb = 0;
        uid_t uid = (uid_t)-1;
        if (!read_proc_status_info(pid, comm, &rss_kb, &uid)) {
            continue;
        }
        if (is_protected_comm(comm)) {
            continue;
        }
        if (rss_kb > *out_rss_kb) {
            *out_pid = (int32_t)pid;
            *out_rss_kb = (int32_t)(rss_kb > 0x7fffffffL ? 0x7fffffffL : rss_kb);
            snprintf(out_comm, 32, "%s", comm);
        }
    }
    closedir(d);
}

static void handle_mempressure(void)
{
    if (mempressure_fd < 0) {
        return;
    }
    if (lseek(mempressure_fd, 0, SEEK_SET) < 0) {
        return;
    }
    char buf[512];
    ssize_t n = read(mempressure_fd, buf, sizeof(buf) - 1);
    if (n <= 0) {
        return;
    }
    buf[n] = '\0';

    int level_num = 0;
    long avail_kb = 0;
    long total_kb = 0;
    char *line = buf;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) {
            *next++ = '\0';
        }
        if (strncmp(line, "level_num=", 10) == 0) {
            level_num = atoi(line + 10);
        } else if (strncmp(line, "avail_kb=", 9) == 0) {
            avail_kb = strtol(line + 9, NULL, 10);
        } else if (strncmp(line, "total_kb=", 9) == 0) {
            total_kb = strtol(line + 9, NULL, 10);
        }
        line = next;
    }
    if (level_num <= 0) {
        last_pressure_level = 0;
        return;
    }
    uint64_t now = monotonic_ms();
    bool escalate = (level_num > last_pressure_level);
    bool repeat_crit = (level_num >= 2 && now >= last_pressure_notify_ms + 10000ULL);
    if (!escalate && !repeat_crit) {
        return;
    }
    last_pressure_level = level_num;
    last_pressure_notify_ms = now;

    if (opt_no_display || !display_connect()) {
        return;
    }
    int32_t top_pid = 0;
    int32_t top_rss_kb = 0;
    char top_comm[32];
    find_top_app(&top_pid, &top_rss_kb, top_comm);

    struct msg_buf m;
    msg_init(&m, PROTO_DISPLAY_OBJ, DP_MEMORY_PRESSURE);
    msg_i32(&m, level_num);
    msg_i32(&m, (int32_t)(avail_kb > 0x7fffffffL ? 0x7fffffffL : avail_kb));
    msg_i32(&m, (int32_t)(total_kb > 0x7fffffffL ? 0x7fffffffL : total_kb));
    msg_i32(&m, top_pid);
    msg_i32(&m, top_rss_kb);
    msg_str(&m, top_comm);
    (void)msg_send(display_fd, &m);
}

static void display_send_session_op(uint16_t op, int32_t uid)
{
    if (opt_no_display || !display_connect()) {
        return;
    }
    struct msg_buf m;
    msg_init(&m, PROTO_DISPLAY_OBJ, op);
    msg_i32(&m, uid);
    if (msg_send(display_fd, &m) != 0) {
        display_disconnect();
        return;
    }
    display_drain();
}

static struct session *find_session(uid_t uid)
{
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (sessions[i].active && sessions[i].uid == uid) {
            return &sessions[i];
        }
    }
    return NULL;
}

static void notify_greeters(uint16_t op, int32_t uid, const char *name)
{
    struct msg_buf m;
    msg_init(&m, PROTO_DISPLAY_OBJ, op);
    if (op == EV_SHOW_LOCK) {
        msg_i32(&m, uid);
        msg_str(&m, name ? name : "");
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0 && clients[i].is_greeter) {
            msg_send(clients[i].fd, &m);
        }
    }
}

static bool ensure_runtime_dir(uid_t uid, gid_t gid, char *out, size_t cap)
{
    if (mkdir("/run/user", 0755) != 0 && errno != EEXIST) {
        return false;
    }
    chmod("/run/user", 0755);
    snprintf(out, cap, "/run/user/%u", (unsigned)uid);
    if (mkdir(out, 0700) != 0 && errno != EEXIST) {
        return false;
    }
    if (chown(out, uid, gid) != 0 || chmod(out, 0700) != 0) {
        return false;
    }
    return true;
}

static void run_autostart(const char *home)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/.config/vos/autostart", home);
    FILE *f = fopen(path, "r");
    if (!f) {
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        const char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p || *p == '#') {
            continue;
        }
        pid_t pid = fork();
        if (pid == 0) {
            execl("/bin/sh", "sh", "-c", p, (char *)NULL);
            _exit(127);
        }
    }
    fclose(f);
}

// The session's input method: fcitx5 with the vOS frontend binds to the window server as the
// input method of this user's windows (docs/input-methods.md). Its log is /tmp/fcitx5-<uid>.log.
static void start_input_method(uid_t uid)
{
    if (access("/usr/bin/fcitx5", X_OK) != 0) {
        return;
    }
    pid_t pid = fork();
    if (pid != 0) {
        return;
    }
    char log[64];
    snprintf(log, sizeof(log), "/tmp/fcitx5-%u.log", (unsigned)uid);
    int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2) {
            close(fd);
        }
    }
    setenv("UV_USE_IO_URING", "0", 1);
    execl("/usr/bin/fcitx5", "fcitx5", "--disable=clipboard", (char *)NULL);
    _exit(127);
}

static bool start_user_session(const struct passwd *pw)
{
    struct session *s = find_session(pw->pw_uid);
    if (s) {
        active_uid = (int32_t)pw->pw_uid;
        locked_uid = -1;
        display_send_session_op(DP_SET_ACTIVE_SESSION, active_uid);
        return true;
    }

    int slot = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!sessions[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return false;
    }

    char runtime_dir[64];
    if (!ensure_runtime_dir(pw->pw_uid, pw->pw_gid, runtime_dir, sizeof(runtime_dir))) {
        return false;
    }

    pid_t pid = -1;
    if (!opt_no_spawn) {
        pid = fork();
        if (pid < 0) {
            return false;
        }
        if (pid == 0) {
            setsid();
            prctl(PR_VOS_SET_OOM_PROTECTED, 1, 0, 0, 0); // the session leader, while still root
            if (initgroups(pw->pw_name, pw->pw_gid) != 0 || setgid(pw->pw_gid) != 0 || setuid(pw->pw_uid) != 0) {
                _exit(126);
            }
            const char *home = pw->pw_dir && pw->pw_dir[0] ? pw->pw_dir : "/";
            const char *shell = pw->pw_shell && pw->pw_shell[0] ? pw->pw_shell : "/bin/sh";
            setenv("HOME", home, 1);
            setenv("USER", pw->pw_name, 1);
            setenv("LOGNAME", pw->pw_name, 1);
            setenv("SHELL", shell, 1);
            setenv("PATH", "/usr/vos/bin:/usr/bin:/bin", 1);
            setenv("XDG_RUNTIME_DIR", runtime_dir, 1);
            setenv("VOS_DISPLAY", opt_display, 1);
            if (chdir(home) != 0) {
                (void)!chdir("/");
            }
            run_autostart(home);
            start_input_method(pw->pw_uid);
            int log_fd = open("/tmp/vshell.log", O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0644);
            if (log_fd >= 0) {
                dup2(log_fd, 1);
                dup2(log_fd, 2);
                if (log_fd > 2) {
                    close(log_fd);
                }
            }
            execl("/usr/bin/vshell", "vshell", (char *)NULL);
            _exit(127);
        }
    }

    s = &sessions[slot];
    s->active = true;
    s->uid = pw->pw_uid;
    s->gid = pw->pw_gid;
    snprintf(s->name, sizeof(s->name), "%s", pw->pw_name);
    s->shell_pid = pid;
    active_uid = (int32_t)pw->pw_uid;
    locked_uid = -1;
    display_send_session_op(DP_SET_ACTIVE_SESSION, active_uid);
    return true;
}

static void end_user_session(uid_t uid)
{
    struct session *s = find_session(uid);
    if (!s) {
        return;
    }
    if (s->shell_pid > 0) {
        kill(-s->shell_pid, SIGTERM);
    }
    s->active = false;
    s->shell_pid = -1;
    display_send_session_op(DP_END_SESSION, (int32_t)uid);
    if (active_uid == (int32_t)uid) {
        active_uid = -1;
        locked_uid = -1;
        display_send_session_op(DP_SET_ACTIVE_SESSION, -1);
        notify_greeters(EV_SHOW_LOGIN, -1, NULL);
    } else if (locked_uid == (int32_t)uid) {
        locked_uid = -1;
        notify_greeters(EV_SHOW_LOGIN, -1, NULL);
    }
}

static void spawn_greeter(void)
{
    if (opt_no_spawn || access("/usr/bin/vgreeter", X_OK) != 0) {
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setenv("PATH", "/usr/vos/bin:/usr/bin:/bin", 1);
        setenv("VOS_DISPLAY", opt_display, 1);
        prctl(PR_VOS_SET_OOM_PROTECTED, 1, 0, 0, 0);
        execl("/usr/bin/vgreeter", "vgreeter", (char *)NULL);
        _exit(127);
    }
    if (pid > 0) {
        greeter_pid = pid;
    }
}

static void send_error(int fd, int32_t code, const char *msg)
{
    struct msg_buf m;
    msg_init(&m, PROTO_DISPLAY_OBJ, EV_SESSION_ERROR);
    msg_i32(&m, code);
    msg_str(&m, msg);
    msg_send(fd, &m);
}

static void handle_list_users(int fd)
{
    setpwent();
    struct passwd *pw;
    while ((pw = getpwent()) != NULL) {
        if (pw->pw_uid != 0 && (pw->pw_uid < 1000 || pw->pw_uid >= 65000)) {
            continue;
        }
        char full[128];
        snprintf(full, sizeof(full), "%s", pw->pw_gecos ? pw->pw_gecos : "");
        char *comma = strchr(full, ',');
        if (comma) {
            *comma = '\0';
        }
        struct msg_buf m;
        msg_init(&m, PROTO_DISPLAY_OBJ, EV_USER);
        msg_i32(&m, (int32_t)pw->pw_uid);
        msg_i32(&m, find_session(pw->pw_uid) ? 1 : 0);
        msg_str(&m, pw->pw_name);
        msg_str(&m, full);
        msg_send(fd, &m);
    }
    endpwent();
    struct msg_buf done;
    msg_init(&done, PROTO_DISPLAY_OBJ, EV_USERS_DONE);
    msg_send(fd, &done);
}

static bool can_control_session(const struct client *c)
{
    return c->uid == 0 || (active_uid >= 0 && (uid_t)active_uid == c->uid);
}

static void handle_request(struct client *c, const uint8_t *buf, size_t size)
{
    if (size < PROTO_HEADER) {
        send_error(c->fd, 1, "short message");
        return;
    }
    uint32_t obj = read_u32_le(buf);
    uint16_t op = read_u16_le(buf + 4);
    if (obj != PROTO_DISPLAY_OBJ) {
        send_error(c->fd, 1, "invalid object");
        return;
    }
    size_t off = PROTO_HEADER;
    switch (op) {
    case SESS_LIST_USERS:
        handle_list_users(c->fd);
        break;
    case SESS_GREETER_HELLO:
        if (c->uid != 0) {
            send_error(c->fd, 2, "greeter requires root");
            return;
        }
        c->is_greeter = true;
        if (locked_uid >= 0) {
            struct session *s = find_session((uid_t)locked_uid);
            struct msg_buf m;
            msg_init(&m, PROTO_DISPLAY_OBJ, EV_SHOW_LOCK);
            msg_i32(&m, locked_uid);
            msg_str(&m, s ? s->name : "");
            msg_send(c->fd, &m);
        } else {
            struct msg_buf m;
            msg_init(&m, PROTO_DISPLAY_OBJ, EV_SHOW_LOGIN);
            msg_send(c->fd, &m);
        }
        break;
    case SESS_AUTHENTICATE: {
        if (c->uid != 0) {
            send_error(c->fd, 2, "authentication requires root");
            return;
        }
        char name[64], password[128];
        memset(password, 0, sizeof(password));
        if (!read_str(buf, size, &off, name, sizeof(name)) ||
            !read_str(buf, size, &off, password, sizeof(password))) {
            secure_wipe(password, sizeof(password));
            send_error(c->fd, 1, "bad AUTHENTICATE arguments");
            return;
        }
        if (auth_is_limited(name)) {
            secure_wipe(password, sizeof(password));
            struct msg_buf m;
            msg_init(&m, PROTO_DISPLAY_OBJ, EV_AUTH_FAILED);
            msg_str(&m, "too many attempts, try again shortly");
            msg_send(c->fd, &m);
            return;
        }
        bool ok = verify_password(name, password);
        secure_wipe(password, sizeof(password));
        auth_record_result(name, ok);
        if (!ok) {
            struct msg_buf m;
            msg_init(&m, PROTO_DISPLAY_OBJ, EV_AUTH_FAILED);
            msg_str(&m, "incorrect password");
            msg_send(c->fd, &m);
            return;
        }
        const struct passwd *pw = getpwnam(name);
        if (!pw || !start_user_session(pw)) {
            struct msg_buf m;
            msg_init(&m, PROTO_DISPLAY_OBJ, EV_AUTH_FAILED);
            msg_str(&m, "cannot start session");
            msg_send(c->fd, &m);
            return;
        }
        struct msg_buf m;
        msg_init(&m, PROTO_DISPLAY_OBJ, EV_AUTH_OK);
        msg_i32(&m, (int32_t)pw->pw_uid);
        msg_send(c->fd, &m);
        break;
    }
    case SESS_LOCK: {
        if (!can_control_session(c) || active_uid < 0) {
            send_error(c->fd, 2, "cannot lock session");
            return;
        }
        struct session *s = find_session((uid_t)active_uid);
        locked_uid = active_uid;
        active_uid = -1;
        display_send_session_op(DP_SET_ACTIVE_SESSION, -1);
        notify_greeters(EV_SHOW_LOCK, locked_uid, s ? s->name : "");
        break;
    }
    case SESS_LOG_OUT: {
        // Any logged-in user may end their own session (even if switched away); root may end active.
        uid_t target = (uid_t)-1;
        if (c->uid == 0) {
            target = active_uid >= 0 ? (uid_t)active_uid : (uid_t)-1;
        } else if (find_session(c->uid)) {
            target = c->uid;
        } else {
            send_error(c->fd, 2, "cannot log out");
            return;
        }
        if (target != (uid_t)-1) {
            end_user_session(target);
        }
        break;
    }
    case SESS_SWITCH_USER:
        if (!can_control_session(c)) {
            send_error(c->fd, 2, "cannot switch user");
            return;
        }
        active_uid = -1;
        locked_uid = -1;
        display_send_session_op(DP_SET_ACTIVE_SESSION, -1);
        notify_greeters(EV_SHOW_LOGIN, -1, NULL);
        break;
    case SESS_RESTART:
        if (!can_control_session(c) && !c->is_greeter) {
            send_error(c->fd, 2, "permission denied");
            return;
        }
        kill(1, SIGTERM);
        break;
    case SESS_SHUT_DOWN:
        if (!can_control_session(c) && !c->is_greeter) {
            send_error(c->fd, 2, "permission denied");
            return;
        }
        kill(1, SIGUSR2);
        break;
    case SESS_CHANGE_PASSWORD: {
        char old_pw[128], new_pw[128];
        memset(old_pw, 0, sizeof(old_pw));
        memset(new_pw, 0, sizeof(new_pw));
        if (!read_str(buf, size, &off, old_pw, sizeof(old_pw)) ||
            !read_str(buf, size, &off, new_pw, sizeof(new_pw))) {
            secure_wipe(old_pw, sizeof(old_pw));
            secure_wipe(new_pw, sizeof(new_pw));
            send_error(c->fd, 1, "bad CHANGE_PASSWORD arguments");
            return;
        }
        const struct passwd *pw = getpwuid(c->uid);
        if (!pw) {
            secure_wipe(old_pw, sizeof(old_pw));
            secure_wipe(new_pw, sizeof(new_pw));
            send_error(c->fd, 2, "unknown caller user");
            return;
        }
        if (auth_is_limited(pw->pw_name)) {
            secure_wipe(old_pw, sizeof(old_pw));
            secure_wipe(new_pw, sizeof(new_pw));
            send_error(c->fd, 2, "too many attempts, try again shortly");
            return;
        }
        bool ok = verify_password(pw->pw_name, old_pw);
        secure_wipe(old_pw, sizeof(old_pw));
        auth_record_result(pw->pw_name, ok);
        if (!ok) {
            secure_wipe(new_pw, sizeof(new_pw));
            send_error(c->fd, 2, "incorrect current password");
            return;
        }
        if (new_pw[0] == '\0' || strpbrk(new_pw, ":\r\n") != NULL) {
            secure_wipe(new_pw, sizeof(new_pw));
            send_error(c->fd, 1, "invalid new password");
            return;
        }
        char hash[256];
        bool hashed = hash_password_sha256(new_pw, hash, sizeof(hash));
        secure_wipe(new_pw, sizeof(new_pw));
        bool updated = hashed && update_shadow_hash(pw->pw_name, hash);
        secure_wipe(hash, sizeof(hash));
        if (!updated) {
            send_error(c->fd, 3, "failed to update password");
            return;
        }
        struct msg_buf m;
        msg_init(&m, PROTO_DISPLAY_OBJ, EV_OP_OK);
        msg_i32(&m, (int32_t)c->uid);
        msg_str(&m, "password changed");
        msg_send(c->fd, &m);
        break;
    }
    case SESS_ADD_USER: {
        if (c->uid != 0) {
            send_error(c->fd, 2, "adding users requires root");
            return;
        }
        char name[64], full[128], pass[128];
        memset(pass, 0, sizeof(pass));
        if (!read_str(buf, size, &off, name, sizeof(name)) ||
            !read_str(buf, size, &off, full, sizeof(full)) ||
            !read_str(buf, size, &off, pass, sizeof(pass))) {
            secure_wipe(pass, sizeof(pass));
            send_error(c->fd, 1, "bad ADD_USER arguments");
            return;
        }
        if (!valid_username(name) || strpbrk(full, ":\r\n") != NULL ||
            pass[0] == '\0' || strpbrk(pass, ":\r\n") != NULL) {
            secure_wipe(pass, sizeof(pass));
            send_error(c->fd, 1, "invalid user fields");
            return;
        }
        if (getpwnam(name) != NULL) {
            secure_wipe(pass, sizeof(pass));
            send_error(c->fd, 1, "user already exists");
            return;
        }
        char hash[256];
        bool hashed = hash_password_sha256(pass, hash, sizeof(hash));
        secure_wipe(pass, sizeof(pass));
        if (!hashed) {
            secure_wipe(hash, sizeof(hash));
            send_error(c->fd, 3, "failed to hash password");
            return;
        }
        uid_t uid = next_free_uid();
        bool shadow_ok = update_shadow_hash(name, hash);
        secure_wipe(hash, sizeof(hash));
        if (!shadow_ok) {
            send_error(c->fd, 3, "failed to update /etc/shadow");
            return;
        }
        FILE *pf = fopen("/etc/passwd", "a");
        if (!pf) {
            send_error(c->fd, 3, "failed to open /etc/passwd");
            return;
        }
        fprintf(pf, "%s:x:%u:100:%s:/home/%s:/bin/fish\n", name, (unsigned)uid, full, name);
        if (fclose(pf) != 0) {
            send_error(c->fd, 3, "failed to write account");
            return;
        }
        (void)append_user_to_groups(name);
        char home[128];
        snprintf(home, sizeof(home), "/home/%s", name);
        if (mkdir(home, 0755) == 0) {
            (void)chown(home, uid, 100);
        }
        struct msg_buf m;
        msg_init(&m, PROTO_DISPLAY_OBJ, EV_OP_OK);
        msg_i32(&m, (int32_t)uid);
        msg_str(&m, "user created");
        msg_send(c->fd, &m);
        break;
    }
    case SESS_KILL_APP: {
        if (off + 4 > size) {
            send_error(c->fd, 1, "bad KILL_APP arguments");
            return;
        }
        int32_t target_pid = 0;
        memcpy(&target_pid, buf + off, 4);
        if (target_pid <= 1) {
            send_error(c->fd, 2, "invalid target pid");
            return;
        }
        if (c->uid != 0 && (int32_t)c->uid != active_uid) {
            send_error(c->fd, 2, "permission denied");
            return;
        }
        char comm[32];
        long rss_kb = 0;
        uid_t target_uid = (uid_t)-1;
        if (!read_proc_status_info((pid_t)target_pid, comm, &rss_kb, &target_uid)) {
            send_error(c->fd, 3, "process not found");
            return;
        }
        if (is_protected_comm(comm)) {
            send_error(c->fd, 2, "protected system process");
            return;
        }
        if (c->uid != 0 && target_uid != c->uid) {
            send_error(c->fd, 2, "permission denied");
            return;
        }
        if (kill((pid_t)target_pid, SIGTERM) != 0) {
            send_error(c->fd, 3, "failed to terminate process");
            return;
        }
        struct msg_buf m;
        msg_init(&m, PROTO_DISPLAY_OBJ, EV_OP_OK);
        msg_i32(&m, target_pid);
        msg_str(&m, "process signaled");
        msg_send(c->fd, &m);
        break;
    }
    case SESS_DELETE_USER: {
        if (c->uid != 0) {
            send_error(c->fd, 2, "deleting users requires root");
            return;
        }
        char name[64];
        if (!read_str(buf, size, &off, name, sizeof(name))) {
            send_error(c->fd, 1, "bad DELETE_USER arguments");
            return;
        }
        int32_t remove_home = 0;
        if (off + 4 <= size) {
            memcpy(&remove_home, buf + off, 4);
        }
        if (!valid_username(name)) {
            send_error(c->fd, 1, "invalid username");
            return;
        }
        const struct passwd *pw = getpwnam(name);
        if (!pw) {
            send_error(c->fd, 3, "user not found");
            return;
        }
        if (pw->pw_uid == 0) {
            send_error(c->fd, 2, "cannot delete root");
            return;
        }
        if (pw->pw_uid < 1000) {
            send_error(c->fd, 2, "cannot delete system user");
            return;
        }
        uid_t target_uid = pw->pw_uid;
        char dir[128];
        snprintf(dir, sizeof(dir), "%s", pw->pw_dir ? pw->pw_dir : "");
        if (find_session(target_uid)) {
            end_user_session(target_uid);
        }
        if (!remove_user_from_passwd(name)) {
            send_error(c->fd, 3, "failed to update /etc/passwd");
            return;
        }
        (void)remove_user_from_shadow(name);
        (void)remove_user_from_groups(name);
        unlink_user_pictures(name);
        clear_desktop_autologin_if_user(opt_desktop_conf, name);
        if (remove_home) {
            char expected[128];
            snprintf(expected, sizeof(expected), "/home/%s", name);
            if (strcmp(dir, expected) == 0) {
                (void)remove_tree_nofollow(expected);
            }
        }
        struct msg_buf m;
        msg_init(&m, PROTO_DISPLAY_OBJ, EV_OP_OK);
        msg_i32(&m, (int32_t)target_uid);
        msg_str(&m, "user deleted");
        msg_send(c->fd, &m);
        break;
    }
    case SESS_SET_FULL_NAME: {
        char name[64], full[128];
        if (!read_str(buf, size, &off, name, sizeof(name)) ||
            !read_str(buf, size, &off, full, sizeof(full))) {
            send_error(c->fd, 1, "bad SET_FULL_NAME arguments");
            return;
        }
        if (!valid_username(name) || strpbrk(full, ":,\r\n") != NULL) {
            send_error(c->fd, 1, "invalid user or full name");
            return;
        }
        const struct passwd *pw = getpwnam(name);
        if (!pw) {
            send_error(c->fd, 3, "user not found");
            return;
        }
        if (c->uid != 0 && pw->pw_uid != c->uid) {
            send_error(c->fd, 2, "permission denied");
            return;
        }
        uid_t target_uid = pw->pw_uid;
        if (!update_passwd_full_name(name, full)) {
            send_error(c->fd, 3, "failed to update /etc/passwd");
            return;
        }
        struct msg_buf m;
        msg_init(&m, PROTO_DISPLAY_OBJ, EV_OP_OK);
        msg_i32(&m, (int32_t)target_uid);
        msg_str(&m, "full name updated");
        msg_send(c->fd, &m);
        break;
    }
    case SESS_SET_USER_PICTURE: {
        char name[64], src_path[256];
        if (!read_str(buf, size, &off, name, sizeof(name)) ||
            !read_str(buf, size, &off, src_path, sizeof(src_path))) {
            send_error(c->fd, 1, "bad SET_USER_PICTURE arguments");
            return;
        }
        if (!valid_username(name)) {
            send_error(c->fd, 1, "invalid username");
            return;
        }
        const struct passwd *pw = getpwnam(name);
        if (!pw) {
            send_error(c->fd, 3, "user not found");
            return;
        }
        if (c->uid != 0 && pw->pw_uid != c->uid) {
            send_error(c->fd, 2, "permission denied");
            return;
        }
        uid_t target_uid = pw->pw_uid;
        if (!mkdir_p(USER_PIC_DIR, 0755)) {
            send_error(c->fd, 3, "failed to create picture directory");
            return;
        }
        if (src_path[0] == '\0') {
            unlink_user_pictures(name);
            struct msg_buf m;
            msg_init(&m, PROTO_DISPLAY_OBJ, EV_OP_OK);
            msg_i32(&m, (int32_t)target_uid);
            msg_str(&m, "picture cleared");
            msg_send(c->fd, &m);
            break;
        }
        if (src_path[0] != '/' || strstr(src_path, "..") != NULL) {
            send_error(c->fd, 1, "invalid picture path");
            return;
        }
        int sfd = -1;
        if (c->uid != 0) {
            if (seteuid(c->uid) != 0) {
                send_error(c->fd, 3, "failed to drop privileges");
                return;
            }
            sfd = open(src_path, O_RDONLY | O_CLOEXEC);
            int saved_errno = errno;
            if (seteuid(0) != 0) {
                if (sfd >= 0) {
                    close(sfd);
                }
                send_error(c->fd, 3, "failed to restore privileges");
                return;
            }
            errno = saved_errno;
        } else {
            sfd = open(src_path, O_RDONLY | O_CLOEXEC);
        }
        if (sfd < 0) {
            send_error(c->fd, 2, "cannot open picture file");
            return;
        }
        struct stat st;
        if (fstat(sfd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
            st.st_size > MAX_PIC_PNG_BYTES) {
            close(sfd);
            send_error(c->fd, 1, "invalid picture file");
            return;
        }
        uint8_t magic[8] = {0};
        ssize_t mn = read(sfd, magic, sizeof(magic));
        const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        size_t slen = strlen(src_path);
        bool is_png = (mn == 8 && memcmp(magic, png_sig, 8) == 0);
        bool is_vicon = (!is_png && slen >= 6 && strcmp(src_path + slen - 6, ".vicon") == 0 &&
                         st.st_size <= MAX_PIC_VICON_BYTES);
        if (!is_png && !is_vicon) {
            close(sfd);
            send_error(c->fd, 1, "picture must be a PNG or .vicon file");
            return;
        }
        char dst[160], other[160];
        snprintf(dst, sizeof(dst), "%s/%s.%s", USER_PIC_DIR, name, is_png ? "png" : "vicon");
        snprintf(other, sizeof(other), "%s/%s.%s", USER_PIC_DIR, name, is_png ? "vicon" : "png");
        bool ok = copy_fd_to_file_atomic(sfd, dst, 0644);
        close(sfd);
        if (!ok) {
            send_error(c->fd, 3, "failed to save picture");
            return;
        }
        (void)unlink(other);
        struct msg_buf m;
        msg_init(&m, PROTO_DISPLAY_OBJ, EV_OP_OK);
        msg_i32(&m, (int32_t)target_uid);
        msg_str(&m, "picture updated");
        msg_send(c->fd, &m);
        break;
    }
    case SESS_SET_ADMIN: {
        int32_t is_admin = 0;
        char name[64];
        char password[256] = {0};
        if (off + 4 > size) {
            send_error(c->fd, 1, "bad admin request");
            return;
        }
        is_admin = (int32_t)read_u32_le(buf + off);
        off += 4;
        if (!read_str(buf, size, &off, name, sizeof(name)) ||
            (is_admin != 0 && is_admin != 1)) {
            send_error(c->fd, 1, "bad admin request");
            return;
        }
        (void)read_str(buf, size, &off, password, sizeof(password));
        if (c->uid != 0) {
            struct passwd *caller = getpwuid(c->uid);
            if (!caller || !user_in_group("wheel", caller->pw_name)) {
                send_error(c->fd, 2, "Administrator authentication required");
                return;
            }
            if (!password[0] || !verify_password(caller->pw_name, password)) {
                send_error(c->fd, 2, "Incorrect password");
                return;
            }
        }
        if (!valid_username(name)) {
            send_error(c->fd, 1, "invalid user name");
            return;
        }
        struct passwd *pw = getpwnam(name);
        if (!pw) {
            send_error(c->fd, 1, "user not found");
            return;
        }
        if (pw->pw_uid < 1000) {
            send_error(c->fd, 2, "Cannot change administrator status for system accounts");
            return;
        }
        if (!is_admin && user_in_group("wheel", name) && count_group_members("wheel") <= 1) {
            send_error(c->fd, 2, "Cannot remove the last administrator");
            return;
        }
        if (!set_user_in_group("wheel", 10, name, is_admin != 0)) {
            send_error(c->fd, 3, "failed to update wheel group");
            return;
        }
        struct msg_buf m;
        msg_init(&m, PROTO_DISPLAY_OBJ, EV_OP_OK);
        msg_i32(&m, (int32_t)pw->pw_uid);
        msg_str(&m, is_admin ? "Administrator enabled" : "Administrator removed");
        msg_send(c->fd, &m);
        break;
    }
    default:
        send_error(c->fd, 1, "unknown opcode");
        break;
    }
}

static void reap_children(void)
{
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (pid == greeter_pid) {
            greeter_pid = -1;
        }
        for (int i = 0; i < MAX_SESSIONS; i++) {
            if (sessions[i].active && sessions[i].shell_pid == pid) {
                end_user_session(sessions[i].uid);
                break;
            }
        }
    }
}

static void close_client(struct client *c)
{
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    c->is_greeter = false;
}

static void accept_client(void)
{
    int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) {
        return;
    }
    struct ucred uc;
    socklen_t ulen = sizeof(uc);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &ulen) != 0) {
        close(fd);
        return;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd < 0) {
            clients[i].fd = fd;
            clients[i].uid = uc.uid;
            clients[i].pid = uc.pid;
            clients[i].is_greeter = false;
            return;
        }
    }
    close(fd);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--autologin") == 0 && i + 1 < argc) {
            opt_autologin = argv[++i];
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            opt_socket = argv[++i];
        } else if (strcmp(argv[i], "--display") == 0 && i + 1 < argc) {
            opt_display = argv[++i];
        } else if (strcmp(argv[i], "--desktop-conf") == 0 && i + 1 < argc) {
            opt_desktop_conf = argv[++i];
        } else if (strcmp(argv[i], "--no-display") == 0) {
            opt_no_display = true;
        } else if (strcmp(argv[i], "--no-spawn") == 0) {
            opt_no_spawn = true;
        } else {
            fprintf(stderr, "usage: vsession [--autologin USER] [--socket PATH] [--display PATH] [--desktop-conf PATH] [--no-display] [--no-spawn]\n");
            return 2;
        }
    }

    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_chld;
    sigaction(SIGCHLD, &sa, NULL);

    listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
        perror("vsession: socket");
        return 1;
    }
    unlink(opt_socket);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", opt_socket);
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        chmod(opt_socket, 0666) != 0 ||
        listen(listen_fd, 16) != 0) {
        perror("vsession: listen");
        close(listen_fd);
        return 1;
    }

    if (!opt_no_display) {
        display_connect();
    }
    mempressure_fd = open("/proc/vos/mempressure", O_RDONLY | O_CLOEXEC);

    char conf_autologin[64];
    read_desktop_autologin(opt_desktop_conf, conf_autologin, sizeof(conf_autologin));
    const char *auto_user = opt_autologin ? opt_autologin : conf_autologin;
    bool autologged = false;
    if (auto_user[0] != '\0' && valid_username(auto_user)) {
        const struct passwd *pw = getpwnam(auto_user);
        if (pw && start_user_session(pw)) {
            autologged = true;
        }
    }
    if (!autologged) {
        if (!opt_no_spawn && access("/usr/bin/vgreeter", X_OK) == 0) {
            spawn_greeter();
        } else if (!opt_no_spawn) {
            // Fallback until vgreeter (Phase 23 step C5) exists: start root's desktop session.
            const struct passwd *pw = getpwuid(0);
            if (pw) {
                start_user_session(pw);
            }
        }
    }

    printf("vsession: listening on %s\n", opt_socket);
    fflush(stdout);

    while (running) {
        if (child_exited) {
            child_exited = 0;
            reap_children();
        }
        struct pollfd fds[MAX_CLIENTS + 3];
        int map[MAX_CLIENTS + 3];
        nfds_t nfds = 0;

        fds[nfds].fd = listen_fd;
        fds[nfds].events = POLLIN;
        map[nfds++] = -1;

        if (display_fd >= 0) {
            fds[nfds].fd = display_fd;
            fds[nfds].events = POLLIN;
            map[nfds++] = -2;
        }
        if (mempressure_fd >= 0) {
            fds[nfds].fd = mempressure_fd;
            fds[nfds].events = POLLIN | POLLPRI;
            map[nfds++] = -3;
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd >= 0) {
                fds[nfds].fd = clients[i].fd;
                fds[nfds].events = POLLIN;
                map[nfds++] = i;
            }
        }

        int rc = poll(fds, nfds, 500);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (rc == 0) {
            continue;
        }
        for (nfds_t i = 0; i < nfds; i++) {
            if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                continue;
            }
            if (map[i] == -1) {
                accept_client();
            } else if (map[i] == -2) {
                display_drain();
            } else if (map[i] == -3) {
                handle_mempressure();
            } else {
                struct client *c = &clients[map[i]];
                uint8_t buf[PROTO_MAX_MESSAGE];
                ssize_t n = recv(c->fd, buf, sizeof(buf), MSG_TRUNC);
                if (n <= 0) {
                    close_client(c);
                } else if (n > (ssize_t)sizeof(buf)) {
                    send_error(c->fd, 1, "message too large");
                    close_client(c);
                } else {
                    handle_request(c, buf, (size_t)n);
                }
            }
        }
    }

    // The sessions end with vsession: their process groups (vshell, the input method, autostart
    // programs) would otherwise outlive the desktop
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (sessions[i].active && sessions[i].shell_pid > 0) {
            kill(-sessions[i].shell_pid, SIGTERM);
        }
    }
    if (mempressure_fd >= 0) {
        close(mempressure_fd);
    }
    display_disconnect();
    for (int i = 0; i < MAX_CLIENTS; i++) {
        close_client(&clients[i]);
    }
    close(listen_fd);
    unlink(opt_socket);
    return 0;
}
