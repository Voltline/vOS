// FILE: user/apps/settings_test.c
// Verification test for Phase 30 F3 settings schema and validation in vsettings.

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define TEST_HOME "/tmp/settings_test_home"

static int run_vsettings(const char *const argv[], char *out, size_t out_cap,
                         char *err, size_t err_cap)
{
    int opipe[2], epipe[2];
    if (pipe(opipe) != 0 || pipe(epipe) != 0) {
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setenv("HOME", TEST_HOME, 1);
        dup2(opipe[1], STDOUT_FILENO);
        dup2(epipe[1], STDERR_FILENO);
        close(opipe[0]);
        close(opipe[1]);
        close(epipe[0]);
        close(epipe[1]);
        execv("/usr/bin/vsettings", (char *const *)argv);
        _exit(127);
    }
    close(opipe[1]);
    close(epipe[1]);

    size_t on = 0, en = 0;
    ssize_t r;
    if (out && out_cap > 0) {
        while (on + 1 < out_cap && (r = read(opipe[0], out + on, out_cap - 1 - on)) > 0) {
            on += (size_t)r;
        }
        out[on] = '\0';
    }
    if (err && err_cap > 0) {
        while (en + 1 < err_cap && (r = read(epipe[0], err + en, err_cap - 1 - en)) > 0) {
            en += (size_t)r;
        }
        err[en] = '\0';
    }
    close(opipe[0]);
    close(epipe[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

static void trim_nl(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
        s[--n] = '\0';
    }
}

static int expect_get(const char *key, const char *want)
{
    const char *argv[] = {"vsettings", "get", key, NULL};
    char out[256], err[256];
    int rc = run_vsettings(argv, out, sizeof(out), err, sizeof(err));
    trim_nl(out);
    if (rc != 0 || strcmp(out, want) != 0) {
        fprintf(stderr, "settings_test: get %s => rc=%d out='%s' want='%s' err='%s'\n",
                key, rc, out, want, err);
        return -1;
    }
    return 0;
}

static int expect_set_ok(const char *key, const char *val, const char *want_get)
{
    const char *argv[] = {"vsettings", "set", key, val, NULL};
    char out[256], err[256];
    int rc = run_vsettings(argv, out, sizeof(out), err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "settings_test: set %s %s failed rc=%d err='%s'\n",
                key, val, rc, err);
        return -1;
    }
    return expect_get(key, want_get ? want_get : val);
}

static int expect_set_reject(const char *key, const char *val)
{
    const char *argv[] = {"vsettings", "set", key, val, NULL};
    char out[256], err[256];
    int rc = run_vsettings(argv, out, sizeof(out), err, sizeof(err));
    if (rc != 2 || err[0] == '\0') {
        fprintf(stderr, "settings_test: set %s '%s' expected rc=2+err, got rc=%d err='%s'\n",
                key, val, rc, err);
        return -1;
    }
    return 0;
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
    cleanup_home();
    mkdir(TEST_HOME, 0755);

    char out[8192], err[512];
    const char *keys_argv[] = {"vsettings", "keys", "--kv", NULL};
    int rc = run_vsettings(keys_argv, out, sizeof(out), err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "settings_test: keys --kv failed rc=%d err='%s'\n", rc, err);
        cleanup_home();
        return 1;
    }

    static const char *const required_keys[] = {
        "wallpaper", "scale", "timezone", "dock", "dock_size", "autostart", "autologin",
        "appearance", "accent", "glass_level", "compositor", "reduce_motion",
        "scroll_natural", "scroll_natural_mouse", "scroll_natural_trackpad",
        "volume", "mute", "alert_sound", "interface_sounds", "clock_24h",
        "lock_after", "require_password", "login_style",
        "key_repeat_delay_ms", "key_repeat_rate_hz", "keyboard_layout",
        "pointer_speed", "pointer_accel", "primary_button", "double_click_ms",
        "dock_magnify", "dock_position", "dock_autohide", "dock_recent", "minimize_effect",
        "night_colour", "night_from", "night_to", "night_warmth", "resolution",
        "text_size", "pointer_size", "contrast", "highlight", "scroll_bars", "chinese_font", "terminal_font", "sidebar_icon_size", "language",
        NULL
    };
    int count = 0;
    for (const char *p = out; *p; p++) {
        if (*p == '\n') {
            count++;
        }
    }
    if (count != 49) {
        fprintf(stderr, "settings_test: expected 49 keys, got %d\n", count);
        cleanup_home();
        return 1;
    }
    for (int i = 0; required_keys[i]; i++) {
        char needle[96];
        snprintf(needle, sizeof(needle), "key=%s ", required_keys[i]);
        if (!strstr(out, needle)) {
            fprintf(stderr, "settings_test: missing key '%s' in keys --kv\n", required_keys[i]);
            cleanup_home();
            return 1;
        }
    }

    int fail = 0;

    // Defaults for unset keys
    fail |= expect_get("key_repeat_delay_ms", "500");
    fail |= expect_get("primary_button", "left");
    fail |= expect_get("night_from", "20:00");
    fail |= expect_get("pointer_size", "1.0");
    fail |= expect_get("keyboard_layout", "us");
    fail |= expect_get("sidebar_icon_size", "medium");

    // Valid round-trips for every type
    fail |= expect_set_ok("key_repeat_delay_ms", "300", "300");
    fail |= expect_set_ok("key_repeat_rate_hz", "45", "45");
    fail |= expect_set_ok("keyboard_layout", "uk", "uk");
    fail |= expect_set_ok("pointer_speed", "0.75", "0.75");
    fail |= expect_set_ok("pointer_accel", "yes", "true");
    fail |= expect_set_ok("primary_button", "right", "right");
    fail |= expect_set_ok("double_click_ms", "500", "500");
    fail |= expect_set_ok("dock_magnify", "0.5", "0.5");
    fail |= expect_set_ok("dock_position", "left", "left");
    fail |= expect_set_ok("dock_autohide", "1", "true");
    fail |= expect_set_ok("dock_recent", "off", "false");
    fail |= expect_set_ok("minimize_effect", "scale", "scale");
    fail |= expect_set_ok("night_colour", "custom", "custom");
    fail |= expect_set_ok("night_from", "21:30", "21:30");
    fail |= expect_set_ok("night_to", "06:15", "06:15");
    fail |= expect_set_ok("night_warmth", "0.8", "0.8");
    fail |= expect_set_ok("resolution", "1280x800", "1280x800");
    fail |= expect_set_ok("resolution", "auto", "auto");
    fail |= expect_set_ok("text_size", "large", "large");
    fail |= expect_set_ok("pointer_size", "1.5", "1.5");
    fail |= expect_set_ok("contrast", "true", "true");
    fail |= expect_set_ok("highlight", "purple", "purple");
    fail |= expect_set_ok("scroll_bars", "always", "always");
    fail |= expect_set_ok("sidebar_icon_size", "small", "small");
    fail |= expect_set_ok("wallpaper", "/usr/share/vos/wallpapers/dusk.ppm",
                          "/usr/share/vos/wallpapers/dusk.ppm");
    fail |= expect_set_ok("alert_sound", "pop", "pop");

    // Rejections across every type and unknown keys
    fail |= expect_set_reject("nonexistent_key", "1");
    fail |= expect_set_reject("key_repeat_delay_ms", "50");
    fail |= expect_set_reject("key_repeat_delay_ms", "9999");
    fail |= expect_set_reject("key_repeat_rate_hz", "1");
    fail |= expect_set_reject("key_repeat_rate_hz", "+30");
    fail |= expect_set_reject("pointer_speed", "1.5");
    fail |= expect_set_reject("pointer_speed", "-0.1");
    fail |= expect_set_reject("pointer_speed", "nan");
    fail |= expect_set_reject("pointer_speed", "inf");
    fail |= expect_set_reject("pointer_speed", "0x0.8p0");
    fail |= expect_set_reject("pointer_size", "0.5");
    fail |= expect_set_reject("pointer_size", "4.0");
    fail |= expect_set_reject("pointer_accel", "maybe");
    fail |= expect_set_reject("primary_button", "middle");
    fail |= expect_set_reject("dock_position", "top");
    fail |= expect_set_reject("minimize_effect", "bounce");
    fail |= expect_set_reject("night_colour", "warm");
    fail |= expect_set_reject("night_from", "25:00");
    fail |= expect_set_reject("night_to", "7:00");
    fail |= expect_set_reject("night_from", "12:60");
    fail |= expect_set_reject("keyboard_layout", "../us");
    fail |= expect_set_reject("keyboard_layout", "a/b");
    fail |= expect_set_reject("wallpaper", "relative/path.ppm");
    fail |= expect_set_reject("wallpaper", "/tmp/../etc/passwd");
    fail |= expect_set_reject("resolution", "100x100");
    fail |= expect_set_reject("resolution", "1280*800");
    fail |= expect_set_reject("resolution", "9999x800");
    fail |= expect_set_reject("alert_sound", "../pop");
    fail |= expect_set_reject("text_size", "huge");
    fail |= expect_set_reject("scroll_bars", "never");
    fail |= expect_set_ok("terminal_font", "inconsolata", "inconsolata");
    fail |= expect_set_reject("terminal_font", "comic-sans");
    fail |= expect_set_ok("chinese_font", "neo-xihei", "neo-xihei");
    fail |= expect_set_reject("chinese_font", "wqy");
    fail |= expect_set_ok("language", "zh-Hans", "zh-Hans");
    fail |= expect_set_reject("language", "klingon");
    fail |= expect_set_ok("accent", "teal", "teal");

    cleanup_home();
    if (fail != 0) {
        return 1;
    }
    printf("[TEST] settings_test: PASS\n");
    return 0;
}
