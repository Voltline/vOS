// FILE: user/apps/vsettings.c
// System and per-user desktop settings manager for vOS (Phase 23 step G4).
// Usage:
//   vsettings list
//   vsettings get <key>
//   vsettings set [--system] <key> <value>
//   vsettings tz [ZONE]
//   vsettings apply-sound

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <vos_dsp.h>

#define SYSTEM_CONF "/etc/vos/desktop.conf"
#define TZ_FILE     "/etc/timezone"
#define LOCALTIME   "/etc/localtime"
#define ZONEINFO    "/usr/share/zoneinfo"

#define MAX_KV 64

struct kv {
    char key[64];
    char val[256];
};

static void user_conf_path(char *out, size_t cap)
{
    const char *home = getenv("HOME");
    if (!home || !home[0]) {
        home = "/";
    }
    snprintf(out, cap, "%s/.config/vos/desktop.conf", home);
}

static void mkdir_p_parent(const char *path)
{
    char tmp[512];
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

static int load_kv(const char *path, struct kv *items, int count)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return count;
    }
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] != '\n' && !feof(f)) {
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {
            }
            fprintf(stderr, "vsettings: skipping overlong line in %s\n", path);
            continue;
        }
        line[strcspn(line, "\r\n")] = '\0';
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p || *p == '#') {
            continue;
        }
        char *eq = strchr(p, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *val = eq + 1;
        if (strlen(p) >= sizeof(items[0].key) || strlen(val) >= sizeof(items[0].val)) {
            fprintf(stderr, "vsettings: skipping oversized entry for '%s' in %s\n", p, path);
            continue;
        }
        int found = -1;
        for (int i = 0; i < count; i++) {
            if (strcmp(items[i].key, p) == 0) {
                found = i;
                break;
            }
        }
        if (found >= 0) {
            snprintf(items[found].val, sizeof(items[found].val), "%s", val);
        } else if (count < MAX_KV) {
            snprintf(items[count].key, sizeof(items[count].key), "%s", p);
            snprintf(items[count].val, sizeof(items[count].val), "%s", val);
            count++;
        }
    }
    fclose(f);
    return count;
}

static int save_kv(const char *path, const struct kv *items, int count)
{
    mkdir_p_parent(path);
    char tmp[512];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        fprintf(stderr, "vsettings: path too long: %s\n", path);
        return 1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        perror(path);
        return 1;
    }
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(tmp);
        perror(path);
        return 1;
    }
    for (int i = 0; i < count; i++) {
        if (fprintf(f, "%s=%s\n", items[i].key, items[i].val) < 0) {
            perror(path);
            fclose(f);
            unlink(tmp);
            return 1;
        }
    }
    if (fflush(f) != 0 || fclose(f) != 0 || rename(tmp, path) != 0) {
        perror(path);
        unlink(tmp);
        return 1;
    }
    return 0;
}

static int load_merged(struct kv *items)
{
    char uconf[512];
    user_conf_path(uconf, sizeof(uconf));
    int n = load_kv(SYSTEM_CONF, items, 0);
    n = load_kv(uconf, items, n);
    return n;
}

static int cmd_list(void)
{
    struct kv items[MAX_KV];
    int n = load_merged(items);
    for (int i = 0; i < n; i++) {
        printf("%s=%s\n", items[i].key, items[i].val);
    }
    return 0;
}

static int cmd_get(const char *key)
{
    struct kv items[MAX_KV];
    int n = load_merged(items);
    for (int i = 0; i < n; i++) {
        if (strcmp(items[i].key, key) == 0) {
            printf("%s\n", items[i].val);
            return 0;
        }
    }
    return 1;
}

static int parse_volume(const char *s, uint32_t *out)
{
    if (!s || !s[0] || s[0] == '-' || s[0] == '+') {
        return -1;
    }
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v > 100UL) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int parse_bool(const char *s, uint32_t *out)
{
    if (!s || !s[0]) {
        return -1;
    }
    if (strcasecmp(s, "true") == 0 || strcmp(s, "1") == 0 ||
        strcasecmp(s, "yes") == 0 || strcasecmp(s, "on") == 0) {
        *out = 1U;
        return 0;
    }
    if (strcasecmp(s, "false") == 0 || strcmp(s, "0") == 0 ||
        strcasecmp(s, "no") == 0 || strcasecmp(s, "off") == 0) {
        *out = 0U;
        return 0;
    }
    return -1;
}

static int apply_sound_from_merged(void)
{
    struct kv items[MAX_KV];
    int n = load_merged(items);
    struct vos_dsp_volume vol = {100U, 0U};
    for (int i = 0; i < n; i++) {
        if (strcmp(items[i].key, "volume") == 0) {
            uint32_t v = 100U;
            if (parse_volume(items[i].val, &v) == 0) {
                vol.volume = v;
            }
        } else if (strcmp(items[i].key, "mute") == 0) {
            uint32_t m = 0U;
            if (parse_bool(items[i].val, &m) == 0) {
                vol.mute = m;
            }
        }
    }
    int fd = open("/dev/mixer", O_RDWR | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
        fd = open("/dev/dsp", O_RDWR | O_CLOEXEC);
    }
    if (fd < 0) {
        if (errno == ENOENT || errno == ENODEV) {
            return 0;
        }
        perror("vsettings: sound device");
        return 1;
    }
    int rc = 0;
    if (ioctl(fd, VOSDSP_SET_VOLUME, &vol) < 0) {
        if (errno != ENODEV && errno != ENOENT) {
            perror("vsettings: VOSDSP_SET_VOLUME");
            rc = 1;
        }
    }
    close(fd);
    return rc;
}

static int cmd_set(const char *path, const char *key, const char *val)
{
    if (!key[0] || strpbrk(key, "=\r\n") != NULL || strpbrk(val, "=\r\n") != NULL) {
        fprintf(stderr, "vsettings: invalid key or value\n");
        return 2;
    }
    char canon[32];
    const char *store_val = val;
    if (strcmp(key, "volume") == 0) {
        uint32_t v = 0U;
        if (parse_volume(val, &v) != 0) {
            fprintf(stderr, "vsettings: invalid volume '%s' (expected 0..100)\n", val);
            return 2;
        }
        snprintf(canon, sizeof(canon), "%u", v);
        store_val = canon;
    } else if (strcmp(key, "mute") == 0) {
        uint32_t m = 0U;
        if (parse_bool(val, &m) != 0) {
            fprintf(stderr, "vsettings: invalid mute '%s' (expected true|false)\n", val);
            return 2;
        }
        store_val = m ? "true" : "false";
    }
    if (strlen(key) >= sizeof(((struct kv *)0)->key) ||
        strlen(store_val) >= sizeof(((struct kv *)0)->val)) {
        fprintf(stderr, "vsettings: key or value too long\n");
        return 2;
    }
    struct kv items[MAX_KV];
    int n = load_kv(path, items, 0);
    int found = -1;
    for (int i = 0; i < n; i++) {
        if (strcmp(items[i].key, key) == 0) {
            found = i;
            break;
        }
    }
    if (found >= 0) {
        snprintf(items[found].val, sizeof(items[found].val), "%s", store_val);
    } else if (n < MAX_KV) {
        snprintf(items[n].key, sizeof(items[n].key), "%s", key);
        snprintf(items[n].val, sizeof(items[n].val), "%s", store_val);
        n++;
    } else {
        fprintf(stderr, "vsettings: too many keys\n");
        return 1;
    }
    int rc = save_kv(path, items, n);
    if (rc == 0 && (strcmp(key, "volume") == 0 || strcmp(key, "mute") == 0)) {
        rc = apply_sound_from_merged();
    }
    return rc;
}

static int cmd_tz(const char *zone)
{
    if (!zone) {
        struct kv items[MAX_KV];
        int n = load_merged(items);
        for (int i = 0; i < n; i++) {
            if (strcmp(items[i].key, "timezone") == 0 && items[i].val[0]) {
                printf("%s\n", items[i].val);
                return 0;
            }
        }
        FILE *f = fopen(TZ_FILE, "r");
        if (!f) {
            printf("UTC\n");
            return 0;
        }
        char buf[128];
        if (fgets(buf, sizeof(buf), f)) {
            buf[strcspn(buf, "\r\n")] = '\0';
            printf("%s\n", buf[0] ? buf : "UTC");
        } else {
            printf("UTC\n");
        }
        fclose(f);
        return 0;
    }
    if (!zone[0] || zone[0] == '/' || strstr(zone, "..") || strpbrk(zone, "\r\n=")) {
        fprintf(stderr, "vsettings: invalid timezone '%s'\n", zone);
        return 2;
    }
    char target[512];
    int tn = snprintf(target, sizeof(target), "%s/%s", ZONEINFO, zone);
    if (tn < 0 || (size_t)tn >= sizeof(target)) {
        fprintf(stderr, "vsettings: timezone path too long\n");
        return 2;
    }
    char base_real[PATH_MAX], target_real[PATH_MAX];
    if (!realpath(ZONEINFO, base_real) || !realpath(target, target_real)) {
        fprintf(stderr, "vsettings: unknown timezone '%s'\n", zone);
        return 1;
    }
    size_t blen = strlen(base_real);
    struct stat st;
    if (strncmp(target_real, base_real, blen) != 0 || target_real[blen] != '/' ||
        stat(target_real, &st) != 0 || !S_ISREG(st.st_mode) || access(target_real, R_OK) != 0) {
        fprintf(stderr, "vsettings: invalid timezone '%s'\n", zone);
        return 2;
    }
    char uconf[512];
    user_conf_path(uconf, sizeof(uconf));
    int rc = cmd_set(uconf, "timezone", zone);
    if (geteuid() == 0) {
        char tmp[512];
        snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", LOCALTIME, (long)getpid());
        unlink(tmp);
        if (symlink(target_real, tmp) != 0 || rename(tmp, LOCALTIME) != 0) {
            perror(LOCALTIME);
            unlink(tmp);
            return 1;
        }
        char tz_tmp[512];
        snprintf(tz_tmp, sizeof(tz_tmp), "%s.tmp.%ld", TZ_FILE, (long)getpid());
        int tfd = open(tz_tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (tfd >= 0) {
            FILE *f = fdopen(tfd, "w");
            if (f) {
                if (fprintf(f, "%s\n", zone) >= 0 && fflush(f) == 0 && fclose(f) == 0) {
                    if (rename(tz_tmp, TZ_FILE) != 0) {
                        unlink(tz_tmp);
                    }
                } else {
                    fclose(f);
                    unlink(tz_tmp);
                }
            } else {
                close(tfd);
                unlink(tz_tmp);
            }
        }
        (void)cmd_set(SYSTEM_CONF, "timezone", zone);
    }
    return rc;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: vsettings list | get <key> | set [--system] <key> <val> | tz [ZONE] | apply-sound\n");
        return 2;
    }
    if (strcmp(argv[1], "list") == 0) {
        return cmd_list();
    }
    if (strcmp(argv[1], "get") == 0 && argc >= 3) {
        return cmd_get(argv[2]);
    }
    if (strcmp(argv[1], "set") == 0) {
        if (argc >= 5 && strcmp(argv[2], "--system") == 0) {
            return cmd_set(SYSTEM_CONF, argv[3], argv[4]);
        }
        if (argc >= 4) {
            char uconf[512];
            user_conf_path(uconf, sizeof(uconf));
            return cmd_set(uconf, argv[2], argv[3]);
        }
    }
    if (strcmp(argv[1], "tz") == 0) {
        return cmd_tz(argc >= 3 ? argv[2] : NULL);
    }
    if (strcmp(argv[1], "apply-sound") == 0) {
        return apply_sound_from_merged();
    }
    fprintf(stderr, "usage: vsettings list | get <key> | set [--system] <key> <val> | tz [ZONE] | apply-sound\n");
    return 2;
}
