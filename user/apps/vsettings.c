// FILE: user/apps/vsettings.c
// System and per-user desktop settings manager for vOS (Phase 23 step G4).
// Usage:
//   vsettings list
//   vsettings get <key>
//   vsettings set [--system] <key> <value>
//   vsettings tz [ZONE]

#define _GNU_SOURCE

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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
    char line[384];
    while (fgets(line, sizeof(line), f)) {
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
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) {
        perror(path);
        return 1;
    }
    for (int i = 0; i < count; i++) {
        fprintf(f, "%s=%s\n", items[i].key, items[i].val);
    }
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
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

static int cmd_set(const char *path, const char *key, const char *val)
{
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
        snprintf(items[found].val, sizeof(items[found].val), "%s", val);
    } else if (n < MAX_KV) {
        snprintf(items[n].key, sizeof(items[n].key), "%s", key);
        snprintf(items[n].val, sizeof(items[n].val), "%s", val);
        n++;
    } else {
        fprintf(stderr, "vsettings: too many keys\n");
        return 1;
    }
    return save_kv(path, items, n);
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
    if (strstr(zone, "..") || zone[0] == '/') {
        fprintf(stderr, "vsettings: invalid timezone '%s'\n", zone);
        return 2;
    }
    char target[512];
    snprintf(target, sizeof(target), "%s/%s", ZONEINFO, zone);
    if (access(target, R_OK) != 0) {
        fprintf(stderr, "vsettings: unknown timezone '%s'\n", zone);
        return 1;
    }
    char uconf[512];
    user_conf_path(uconf, sizeof(uconf));
    int rc = cmd_set(uconf, "timezone", zone);
    if (geteuid() == 0) {
        char tmp[512];
        snprintf(tmp, sizeof(tmp), "%s.tmp", LOCALTIME);
        unlink(tmp);
        if (symlink(target, tmp) != 0 || rename(tmp, LOCALTIME) != 0) {
            perror(LOCALTIME);
            unlink(tmp);
            return 1;
        }
        FILE *f = fopen(TZ_FILE, "w");
        if (f) {
            fprintf(f, "%s\n", zone);
            fclose(f);
        }
        (void)cmd_set(SYSTEM_CONF, "timezone", zone);
    }
    return rc;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: vsettings list | get <key> | set [--system] <key> <val> | tz [ZONE]\n");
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
    fprintf(stderr, "usage: vsettings list | get <key> | set [--system] <key> <val> | tz [ZONE]\n");
    return 2;
}
