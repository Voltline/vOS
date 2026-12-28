// FILE: user/apps/keymap_test.c
// Verification test for Phase 30 F1 keyboard layout files in /usr/share/vos/keymaps.

#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define KEYMAPS_DIR "/usr/share/vos/keymaps"
#define TEST_HOME   "/tmp/keymap_test_home"

static int parse_token(const char *tok, unsigned int *out)
{
    if (!tok || !tok[0]) {
        return -1;
    }
    if (tok[0] == 'U' && tok[1] == '+') {
        size_t len = strlen(tok + 2);
        if (len < 4 || len > 6) {
            return -1;
        }
        unsigned int val = 0;
        for (size_t i = 0; i < len; i++) {
            char c = tok[2 + i];
            unsigned int d;
            if (c >= '0' && c <= '9') {
                d = (unsigned int)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = (unsigned int)(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                d = (unsigned int)(c - 'A' + 10);
            } else {
                return -1;
            }
            val = (val << 4) | d;
        }
        if (val == 0 || val > 0x10FFFFU) {
            return -1;
        }
        *out = val;
        return 0;
    }
    if (tok[1] != '\0') {
        return -1;
    }
    unsigned char ch = (unsigned char)tok[0];
    if (ch <= 0x20 || ch >= 0x7F) {
        return -1;
    }
    *out = (unsigned int)ch;
    return 0;
}

static int check_vsettings_layout(const char *name)
{
    pid_t pid = fork();
    if (pid == 0) {
        setenv("HOME", TEST_HOME, 1);
        const char *argv[] = {"vsettings", "set", "keyboard_layout", name, NULL};
        execv("/usr/bin/vsettings", (char *const *)argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "keymap_test: vsettings rejected keyboard_layout='%s'\n", name);
        return -1;
    }
    return 0;
}

static int validate_map_file(const char *path, const char *name)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "keymap_test: cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }
    int seen_code[128] = {0};
    int seen_lower[26] = {0};
    int seen_upper[26] = {0};
    int has_esc = 0, has_tab = 0, has_enter = 0, has_space = 0, has_bs = 0;
    int line_no = 0;
    char line[256];

    while (fgets(line, sizeof(line), f)) {
        line_no++;
        line[strcspn(line, "\r\n")] = '\0';
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!*p || *p == '#') {
            continue;
        }
        char *toks[4];
        int nt = 0;
        char *cur = p;
        while (*cur && nt < 4) {
            while (*cur == ' ') {
                cur++;
            }
            if (!*cur) {
                break;
            }
            toks[nt++] = cur;
            while (*cur && *cur != ' ') {
                cur++;
            }
            if (*cur == ' ') {
                *cur++ = '\0';
            }
        }
        if (nt != 3) {
            fprintf(stderr, "keymap_test: %s:%d: expected 3 tokens, got %d\n", path, line_no, nt);
            fclose(f);
            return -1;
        }
        char *end = NULL;
        errno = 0;
        long code = strtol(toks[0], &end, 10);
        if (errno != 0 || !end || *end != '\0' || code < 1 || code > 127) {
            fprintf(stderr, "keymap_test: %s:%d: invalid keycode '%s'\n", path, line_no, toks[0]);
            fclose(f);
            return -1;
        }
        if (seen_code[code]) {
            fprintf(stderr, "keymap_test: %s:%d: duplicate keycode %ld\n", path, line_no, code);
            fclose(f);
            return -1;
        }
        seen_code[code] = 1;

        unsigned int norm = 0, shft = 0;
        if (parse_token(toks[1], &norm) != 0 || parse_token(toks[2], &shft) != 0) {
            fprintf(stderr, "keymap_test: %s:%d: invalid char token ('%s', '%s')\n",
                    path, line_no, toks[1], toks[2]);
            fclose(f);
            return -1;
        }
        if (norm >= 'a' && norm <= 'z') {
            seen_lower[norm - 'a'] = 1;
        }
        if (shft >= 'A' && shft <= 'Z') {
            seen_upper[shft - 'A'] = 1;
        }
        if (norm == 0x1BU) has_esc = 1;
        if (norm == 0x09U) has_tab = 1;
        if (norm == 0x0DU) has_enter = 1;
        if (norm == 0x20U) has_space = 1;
        if (norm == 0x7FU) has_bs = 1;
    }
    fclose(f);

    for (int i = 0; i < 26; i++) {
        if (!seen_lower[i]) {
            fprintf(stderr, "keymap_test: %s: missing lowercase '%c'\n", name, 'a' + i);
            return -1;
        }
        if (!seen_upper[i]) {
            fprintf(stderr, "keymap_test: %s: missing uppercase '%c'\n", name, 'A' + i);
            return -1;
        }
    }
    if (!has_esc || !has_tab || !has_enter || !has_space || !has_bs) {
        fprintf(stderr, "keymap_test: %s: missing control key (esc=%d tab=%d enter=%d space=%d bs=%d)\n",
                name, has_esc, has_tab, has_enter, has_space, has_bs);
        return -1;
    }
    return check_vsettings_layout(name);
}

static void cleanup_home(void)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/.config/vos/desktop.conf", TEST_HOME);
    unlink(path);
    snprintf(path, sizeof(path), "%s/.config/vos", TEST_HOME);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/.config", TEST_HOME);
    rmdir(path);
    rmdir(TEST_HOME);
}

int main(void)
{
    static const char *const expected[] = {
        "us", "uk", "de", "fr", "es", "it", "ch-de", "nordic", "dvorak", "colemak", NULL
    };
    int seen_expected[10] = {0};

    cleanup_home();
    mkdir(TEST_HOME, 0755);

    DIR *d = opendir(KEYMAPS_DIR);
    if (!d) {
        fprintf(stderr, "keymap_test: cannot open %s: %s\n", KEYMAPS_DIR, strerror(errno));
        cleanup_home();
        return 1;
    }

    int fail = 0;
    int total = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        size_t len = strlen(de->d_name);
        if (len <= 4 || strcmp(de->d_name + len - 4, ".map") != 0) {
            continue;
        }
        char name[64];
        size_t nlen = len - 4;
        if (nlen >= sizeof(name)) {
            continue;
        }
        memcpy(name, de->d_name, nlen);
        name[nlen] = '\0';

        char path[256];
        snprintf(path, sizeof(path), "%s/%s", KEYMAPS_DIR, de->d_name);
        total++;
        if (validate_map_file(path, name) != 0) {
            fail = 1;
        }
        for (int i = 0; expected[i]; i++) {
            if (strcmp(name, expected[i]) == 0) {
                seen_expected[i] = 1;
            }
        }
    }
    closedir(d);
    cleanup_home();

    for (int i = 0; expected[i]; i++) {
        if (!seen_expected[i]) {
            fprintf(stderr, "keymap_test: missing expected layout '%s.map'\n", expected[i]);
            fail = 1;
        }
    }
    if (total < 10) {
        fprintf(stderr, "keymap_test: expected at least 10 layouts, found %d\n", total);
        fail = 1;
    }
    if (fail != 0) {
        return 1;
    }
    printf("[TEST] keymap_test: PASS (%d layouts)\n", total);
    return 0;
}
