// FILE: user/apps/vsettings.c
// System and per-user desktop settings manager for vOS (Phase 23 G4, Phase 30 F3).
// Usage:
//   vsettings list
//   vsettings get <key>
//   vsettings set [--system] <key> <value>
//   vsettings keys [--kv|--md]
//   vsettings tz [ZONE]
//   vsettings apply-sound

#define _GNU_SOURCE

#include <ctype.h>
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

#define MAX_KV 128

enum setting_type {
    ST_PATH,
    ST_ENUM,
    ST_BOOL,
    ST_INT,
    ST_FLOAT,
    ST_TIME_HM,
    ST_KEYMAP,
    ST_IDENT,
    ST_TIMEZONE,
    ST_RESOLUTION,
    ST_STRING,
};

struct setting_spec {
    const char *name;
    enum setting_type type;
    const char *def_val;
    const char *allowed;
    const char *readers;
    long long min_i;
    long long max_i;
    double min_f;
    double max_f;
    int allow_empty;
};

static const char *type_name(enum setting_type t)
{
    switch (t) {
    case ST_PATH:       return "path";
    case ST_ENUM:       return "enum";
    case ST_BOOL:       return "bool";
    case ST_INT:        return "int";
    case ST_FLOAT:      return "float";
    case ST_TIME_HM:    return "time";
    case ST_KEYMAP:     return "keymap";
    case ST_IDENT:      return "ident";
    case ST_TIMEZONE:   return "timezone";
    case ST_RESOLUTION: return "resolution";
    case ST_STRING:     return "string";
    }
    return "unknown";
}

// Single authoritative schema table for /etc/vos/desktop.conf and ~/.config/vos/desktop.conf.
// Keep docs/settings.md generated from `vsettings keys --md`.
static const struct setting_spec SCHEMA[] = {
    // Existing desktop, display, appearance, and session keys
    {"wallpaper",               ST_PATH,       "/usr/share/vos/wallpapers/dusk.ppm", "absolute path or empty", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 1},
    {"scale",                   ST_ENUM,       "auto", "auto|1|2", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"timezone",                ST_TIMEZONE,   "UTC",  "IANA zone (set via vsettings tz)", "vdisplay, vprefs, vgreeter, libc", 0, 0, 0.0, 0.0, 0},
    {"dock",                    ST_PATH,       "/etc/vos/dock.conf", "absolute path", "vshell", 0, 0, 0.0, 0.0, 0},
    {"dock_size",               ST_INT,        "52",   "36..76", "vshell, vdisplay, vprefs", 36, 76, 0.0, 0.0, 0},
    {"autostart",               ST_STRING,     "",     "comma/colon commands or empty", "vsession", 0, 0, 0.0, 0.0, 1},
    {"autologin",               ST_IDENT,      "",     "username or empty", "vsession, vprefs", 0, 0, 0.0, 0.0, 1},
    {"appearance",              ST_ENUM,       "light", "light|dark|auto", "vdisplay, vshell, vprefs, visor", 0, 0, 0.0, 0.0, 0},
    {"accent",                  ST_ENUM,       "blue", "blue|purple|pink|red|orange|yellow|green|teal|graphite", "vprefs, visor, theme", 0, 0, 0.0, 0.0, 0},
    {"glass_level",             ST_ENUM,       "liquid", "solid|frosted|liquid_lite|liquid|0|1|2|3", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"compositor",              ST_ENUM,       "auto", "auto|cpu", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"reduce_motion",           ST_BOOL,       "false", "true|false", "vdisplay, vshell, vgreeter, vprefs, theme", 0, 0, 0.0, 0.0, 0},
    {"scroll_natural",          ST_BOOL,       "true", "true|false", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"scroll_natural_mouse",    ST_BOOL,       "",     "true|false or empty", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 1},
    {"scroll_natural_trackpad", ST_BOOL,       "",     "true|false or empty", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 1},
    {"volume",                  ST_INT,        "100",  "0..100", "vsettings, vsoundd, vprefs", 0, 100, 0.0, 0.0, 0},
    {"mute",                    ST_BOOL,       "false", "true|false", "vsettings, vsoundd, vprefs", 0, 0, 0.0, 0.0, 0},
    {"alert_sound",             ST_IDENT,      "alert", "sound name", "vsoundd, vprefs", 0, 0, 0.0, 0.0, 0},
    {"interface_sounds",        ST_BOOL,       "true", "true|false", "vsoundd, vdisplay, vshell, vprefs", 0, 0, 0.0, 0.0, 0},
    {"clock_24h",               ST_BOOL,       "true", "true|false", "vshell, vgreeter, vprefs", 0, 0, 0.0, 0.0, 0},
    {"lock_after",              ST_INT,        "0",    "0..86400", "vdisplay, vprefs", 0, 86400, 0.0, 0.0, 0},
    {"require_password",        ST_BOOL,       "true", "true|false", "vdisplay, vsession, vprefs", 0, 0, 0.0, 0.0, 0},
    {"login_style",             ST_ENUM,       "list", "list|name", "vgreeter, vprefs", 0, 0, 0.0, 0.0, 0},

    // Phase 30 F3 / D4a part 2 / D4b keys
    {"key_repeat_delay_ms",     ST_INT,        "500",  "150..2000", "vdisplay, vprefs", 150, 2000, 0.0, 0.0, 0},
    {"key_repeat_rate_hz",      ST_INT,        "30",   "2..60", "vdisplay, vprefs", 2, 60, 0.0, 0.0, 0},
    {"keyboard_layout",         ST_KEYMAP,     "us",   "[a-zA-Z0-9_-]{1,32}", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"pointer_speed",           ST_FLOAT,      "0.5",  "0.0..1.0", "vdisplay, vprefs", 0, 0, 0.0, 1.0, 0},
    {"pointer_accel",           ST_BOOL,       "true", "true|false", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"primary_button",          ST_ENUM,       "left", "left|right", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"double_click_ms",         ST_INT,        "400",  "200..900", "vdisplay, visor, vprefs", 200, 900, 0.0, 0.0, 0},
    {"dock_magnify",            ST_FLOAT,      "0.55", "0.0..1.0", "vshell, vprefs", 0, 0, 0.0, 1.0, 0},
    {"dock_position",           ST_ENUM,       "bottom", "bottom|left|right", "vshell, vprefs", 0, 0, 0.0, 0.0, 0},
    {"dock_autohide",           ST_BOOL,       "false", "true|false", "vshell, vprefs", 0, 0, 0.0, 0.0, 0},
    {"dock_recent",             ST_BOOL,       "true", "true|false", "vshell, vprefs", 0, 0, 0.0, 0.0, 0},
    {"minimize_effect",         ST_ENUM,       "genie", "genie|scale", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"night_colour",            ST_ENUM,       "off",  "off|sunset|custom", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"night_from",              ST_TIME_HM,    "20:00", "HH:MM", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"night_to",                ST_TIME_HM,    "07:00", "HH:MM", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"night_warmth",            ST_FLOAT,      "0.5",  "0.0..1.0", "vdisplay, vprefs", 0, 0, 0.0, 1.0, 0},
    {"resolution",              ST_RESOLUTION, "auto", "auto|WxH", "vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"text_size",               ST_ENUM,       "default", "small|default|large|larger", "theme, visor, vprefs", 0, 0, 0.0, 0.0, 0},
    {"pointer_size",            ST_FLOAT,      "1.0",  "1.0..3.0", "vdisplay, vprefs", 0, 0, 1.0, 3.0, 0},
    {"contrast",                ST_BOOL,       "false", "true|false", "theme, vdisplay, vprefs", 0, 0, 0.0, 0.0, 0},
    {"highlight",               ST_ENUM,       "accent", "accent|blue|purple|pink|red|orange|yellow|green|teal|graphite", "theme, visor, vprefs", 0, 0, 0.0, 0.0, 0},
    {"scroll_bars",             ST_ENUM,       "auto", "auto|always", "visor, vprefs", 0, 0, 0.0, 0.0, 0},
    {"chinese_font",            ST_ENUM,       "misans",    "misans|harmonyos|neo-xihei", "vd_font_file, vprefs", 0, 0, 0.0, 0.0, 0},
    {"terminal_font",           ST_ENUM,       "noto-mono", "noto-mono|inconsolata", "vterm, vprefs", 0, 0, 0.0, 0.0, 0},
    {"language",                ST_ENUM,       "en", "en|zh-Hans", "i18n (every desktop program), vprefs", 0, 0, 0.0, 0.0, 0},
    {"sidebar_icon_size",       ST_ENUM,       "medium", "small|medium|large", "visor, vprefs", 0, 0, 0.0, 0.0, 0},
};

#define SCHEMA_COUNT ((int)(sizeof(SCHEMA) / sizeof(SCHEMA[0])))

struct kv {
    char key[64];
    char val[256];
};

static const struct setting_spec *find_spec(const char *key)
{
    for (int i = 0; i < SCHEMA_COUNT; i++) {
        if (strcmp(SCHEMA[i].name, key) == 0) {
            return &SCHEMA[i];
        }
    }
    return NULL;
}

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

static int parse_int_range(const char *s, long long min_v, long long max_v, long long *out)
{
    if (!s || !s[0]) {
        return -1;
    }
    const char *p = s;
    if (*p == '-') {
        p++;
    }
    if (!isdigit((unsigned char)*p)) {
        return -1;
    }
    while (*p) {
        if (!isdigit((unsigned char)*p)) {
            return -1;
        }
        p++;
    }
    char *end = NULL;
    errno = 0;
    long long v = strtoll(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < min_v || v > max_v) {
        return -1;
    }
    *out = v;
    return 0;
}

static int parse_float_range(const char *s, double min_v, double max_v)
{
    if (!s || !s[0]) {
        return -1;
    }
    if (isspace((unsigned char)s[0]) || s[0] == '+') {
        return -1;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        return -1;
    }
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (errno != 0 || !end || *end != '\0') {
        return -1;
    }
    // Reject NaN/Inf without <math.h>
    if (!(v >= min_v && v <= max_v)) {
        return -1;
    }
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

static int match_enum(const char *allowed, const char *val)
{
    const char *p = allowed;
    size_t vlen = strlen(val);
    if (vlen == 0) {
        return -1;
    }
    while (*p) {
        const char *sep = strchr(p, '|');
        size_t tlen = sep ? (size_t)(sep - p) : strlen(p);
        if (tlen == vlen && strncmp(p, val, tlen) == 0) {
            return 0;
        }
        if (!sep) {
            break;
        }
        p = sep + 1;
    }
    return -1;
}

static int parse_time_hm(const char *s)
{
    if (!s || strlen(s) != 5 || s[2] != ':') {
        return -1;
    }
    if (!isdigit((unsigned char)s[0]) || !isdigit((unsigned char)s[1]) ||
        !isdigit((unsigned char)s[3]) || !isdigit((unsigned char)s[4])) {
        return -1;
    }
    int hh = (s[0] - '0') * 10 + (s[1] - '0');
    int mm = (s[3] - '0') * 10 + (s[4] - '0');
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) {
        return -1;
    }
    return 0;
}

static int parse_keymap(const char *s)
{
    if (!s) {
        return -1;
    }
    size_t len = strlen(s);
    if (len == 0 || len > 32) {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '_' && c != '-') {
            return -1;
        }
    }
    return 0;
}

static int parse_ident(const char *s, int allow_empty)
{
    if (!s) {
        return -1;
    }
    size_t len = strlen(s);
    if (len == 0) {
        return allow_empty ? 0 : -1;
    }
    if (len > 63 || strstr(s, "..") != NULL) {
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '.' && c != '_' && c != '-') {
            return -1;
        }
    }
    return 0;
}

static int parse_abs_path(const char *s, int allow_empty)
{
    if (!s) {
        return -1;
    }
    if (!s[0]) {
        return allow_empty ? 0 : -1;
    }
    if (s[0] != '/') {
        return -1;
    }
    // Reject any ".." path segment
    const char *p = s;
    while (*p) {
        while (*p == '/') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char *seg = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t slen = (size_t)(p - seg);
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
            return -1;
        }
    }
    return 0;
}

static int parse_resolution(const char *s)
{
    if (!s || !s[0]) {
        return -1;
    }
    if (strcmp(s, "auto") == 0) {
        return 0;
    }
    const char *x = strchr(s, 'x');
    if (!x || x == s || !x[1]) {
        return -1;
    }
    if (strchr(x + 1, 'x') != NULL) {
        return -1;
    }
    char wbuf[16], hbuf[16];
    size_t wlen = (size_t)(x - s);
    size_t hlen = strlen(x + 1);
    if (wlen == 0 || wlen >= sizeof(wbuf) || hlen == 0 || hlen >= sizeof(hbuf)) {
        return -1;
    }
    memcpy(wbuf, s, wlen);
    wbuf[wlen] = '\0';
    memcpy(hbuf, x + 1, hlen + 1);
    long long w = 0, h = 0;
    if (parse_int_range(wbuf, 320, 3840, &w) != 0 ||
        parse_int_range(hbuf, 200, 2400, &h) != 0) {
        return -1;
    }
    return 0;
}

static int validate_value(const struct setting_spec *spec, const char *val,
                          char *canon, size_t canon_cap)
{
    switch (spec->type) {
    case ST_BOOL: {
        if (spec->allow_empty && !val[0]) {
            canon[0] = '\0';
            return 0;
        }
        uint32_t b = 0U;
        if (parse_bool(val, &b) != 0) {
            fprintf(stderr, "vsettings: invalid %s '%s' (expected true|false)\n", spec->name, val);
            return -1;
        }
        snprintf(canon, canon_cap, "%s", b ? "true" : "false");
        return 0;
    }
    case ST_INT: {
        long long v = 0;
        if (parse_int_range(val, spec->min_i, spec->max_i, &v) != 0) {
            fprintf(stderr, "vsettings: invalid %s '%s' (expected integer in %lld..%lld)\n",
                    spec->name, val, spec->min_i, spec->max_i);
            return -1;
        }
        snprintf(canon, canon_cap, "%lld", v);
        return 0;
    }
    case ST_FLOAT: {
        if (parse_float_range(val, spec->min_f, spec->max_f) != 0) {
            fprintf(stderr, "vsettings: invalid %s '%s' (expected float in %.1f..%.1f)\n",
                    spec->name, val, spec->min_f, spec->max_f);
            return -1;
        }
        snprintf(canon, canon_cap, "%s", val);
        return 0;
    }
    case ST_ENUM: {
        if (match_enum(spec->allowed, val) != 0) {
            fprintf(stderr, "vsettings: invalid %s '%s' (expected one of: %s)\n",
                    spec->name, val, spec->allowed);
            return -1;
        }
        snprintf(canon, canon_cap, "%s", val);
        return 0;
    }
    case ST_TIME_HM: {
        if (parse_time_hm(val) != 0) {
            fprintf(stderr, "vsettings: invalid %s '%s' (expected HH:MM)\n", spec->name, val);
            return -1;
        }
        snprintf(canon, canon_cap, "%s", val);
        return 0;
    }
    case ST_KEYMAP: {
        if (parse_keymap(val) != 0) {
            fprintf(stderr, "vsettings: invalid %s '%s' (expected [a-zA-Z0-9_-]{1,32})\n",
                    spec->name, val);
            return -1;
        }
        snprintf(canon, canon_cap, "%s", val);
        return 0;
    }
    case ST_IDENT: {
        if (parse_ident(val, spec->allow_empty) != 0) {
            fprintf(stderr, "vsettings: invalid %s '%s' (expected identifier without '..')\n",
                    spec->name, val);
            return -1;
        }
        snprintf(canon, canon_cap, "%s", val);
        return 0;
    }
    case ST_PATH: {
        if (parse_abs_path(val, spec->allow_empty) != 0) {
            fprintf(stderr, "vsettings: invalid %s '%s' (expected absolute path without '..')\n",
                    spec->name, val);
            return -1;
        }
        snprintf(canon, canon_cap, "%s", val);
        return 0;
    }
    case ST_TIMEZONE: {
        if (!val[0] || val[0] == '/' || strstr(val, "..") != NULL) {
            fprintf(stderr, "vsettings: invalid %s '%s' (expected IANA timezone name)\n",
                    spec->name, val);
            return -1;
        }
        snprintf(canon, canon_cap, "%s", val);
        return 0;
    }
    case ST_RESOLUTION: {
        if (parse_resolution(val) != 0) {
            fprintf(stderr, "vsettings: invalid %s '%s' (expected auto or WxH)\n",
                    spec->name, val);
            return -1;
        }
        snprintf(canon, canon_cap, "%s", val);
        return 0;
    }
    case ST_STRING: {
        snprintf(canon, canon_cap, "%s", val);
        return 0;
    }
    }
    return -1;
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
    const struct setting_spec *spec = find_spec(key);
    if (spec) {
        printf("%s\n", spec->def_val);
        return 0;
    }
    return 1;
}

static int cmd_keys(const char *mode)
{
    if (mode && strcmp(mode, "--kv") == 0) {
        for (int i = 0; i < SCHEMA_COUNT; i++) {
            const struct setting_spec *s = &SCHEMA[i];
            printf("key=%s type=%s default=%s allowed=%s readers=%s\n",
                   s->name, type_name(s->type), s->def_val, s->allowed, s->readers);
        }
        return 0;
    }
    if (mode && strcmp(mode, "--md") == 0) {
        printf("| Key | Type | Default | Allowed | Readers |\n");
        printf("| :--- | :--- | :--- | :--- | :--- |\n");
        for (int i = 0; i < SCHEMA_COUNT; i++) {
            const struct setting_spec *s = &SCHEMA[i];
            printf("| `%s` | %s | `%s` | %s | %s |\n",
                   s->name, type_name(s->type), s->def_val, s->allowed, s->readers);
        }
        return 0;
    }
    if (mode && mode[0]) {
        fprintf(stderr, "usage: vsettings keys [--kv|--md]\n");
        return 2;
    }
    printf("%-24s %-10s %-34s %-38s %s\n", "KEY", "TYPE", "DEFAULT", "ALLOWED", "READERS");
    for (int i = 0; i < SCHEMA_COUNT; i++) {
        const struct setting_spec *s = &SCHEMA[i];
        printf("%-24s %-10s %-34s %-38s %s\n",
               s->name, type_name(s->type), s->def_val, s->allowed, s->readers);
    }
    return 0;
}

static int apply_sound_from_merged(void)
{
    struct kv items[MAX_KV];
    int n = load_merged(items);
    struct vos_dsp_volume vol = {100U, 0U};
    for (int i = 0; i < n; i++) {
        if (strcmp(items[i].key, "volume") == 0) {
            long long v = 100;
            if (parse_int_range(items[i].val, 0, 100, &v) == 0) {
                vol.volume = (uint32_t)v;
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
    const struct setting_spec *spec = find_spec(key);
    if (!spec) {
        fprintf(stderr, "vsettings: unknown setting '%s' (run 'vsettings keys' to list valid keys)\n", key);
        return 2;
    }
    if (strlen(key) >= sizeof(((struct kv *)0)->key) ||
        strlen(val) >= sizeof(((struct kv *)0)->val)) {
        fprintf(stderr, "vsettings: key or value too long\n");
        return 2;
    }
    char canon[256];
    if (validate_value(spec, val, canon, sizeof(canon)) != 0) {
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
        snprintf(items[found].val, sizeof(items[found].val), "%s", canon);
    } else if (n < MAX_KV) {
        snprintf(items[n].key, sizeof(items[n].key), "%s", key);
        snprintf(items[n].val, sizeof(items[n].val), "%s", canon);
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

static void print_usage(void)
{
    fprintf(stderr, "usage: vsettings list | get <key> | set [--system] <key> <val> | keys [--kv|--md] | tz [ZONE] | apply-sound\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        print_usage();
        return 2;
    }
    if (strcmp(argv[1], "list") == 0) {
        return cmd_list();
    }
    if (strcmp(argv[1], "get") == 0 && argc >= 3) {
        return cmd_get(argv[2]);
    }
    if (strcmp(argv[1], "keys") == 0) {
        return cmd_keys(argc >= 3 ? argv[2] : NULL);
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
    print_usage();
    return 2;
}
