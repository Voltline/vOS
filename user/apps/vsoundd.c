// FILE: user/apps/vsoundd.c
// Non-blocking interface sound service for vOS (Phase 30 F2).
// Listens on /run/vsound.sock (AF_UNIX, SOCK_SEQPACKET), accepts "play <NAME>",
// mixes concurrent 44.1 kHz stereo S16LE WAV sounds in software, and opens
// /dev/dsp on demand so exclusive callers (vplay, sound_test, SDL) keep working.

#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <vos_dsp.h>

#define SOCK_PATH       "/run/vsound.sock"
#define SOUNDS_DIR      "/usr/share/vos/sounds"
#define SYSTEM_CONF     "/etc/vos/desktop.conf"
#define MIX_RATE        44100U
#define MIX_CHANNELS    2U
#define MIX_CHUNK_BYTES 4096U
#define MIX_CHUNK_SAMP  (MIX_CHUNK_BYTES / 2U)
#define MAX_VOICES      16
#define MAX_CACHE       16
#define MAX_WAV_BYTES   (1024U * 1024U)

struct cached_sound {
    char name[64];
    int16_t *samples;
    size_t sample_count; // total int16_t samples (frames * channels)
};

struct voice {
    bool active;
    const struct cached_sound *sound;
    size_t pos;
};

static volatile sig_atomic_t g_stop = 0;
static struct cached_sound g_cache[MAX_CACHE];
static int g_cache_count = 0;
static struct voice g_voices[MAX_VOICES];
static int g_dsp_fd = -1;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static bool valid_sound_name(const char *name)
{
    if (!name || !name[0]) {
        return false;
    }
    size_t len = strlen(name);
    if (len > 60 || strstr(name, "..") != NULL) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!isalnum(c) && c != '_' && c != '-' && c != '.') {
            return false;
        }
    }
    return true;
}

static bool parse_bool_str(const char *s, bool fallback)
{
    if (!s || !s[0]) {
        return fallback;
    }
    if (strcasecmp(s, "true") == 0 || strcmp(s, "1") == 0 ||
        strcasecmp(s, "yes") == 0 || strcasecmp(s, "on") == 0) {
        return true;
    }
    if (strcasecmp(s, "false") == 0 || strcmp(s, "0") == 0 ||
        strcasecmp(s, "no") == 0 || strcasecmp(s, "off") == 0) {
        return false;
    }
    return fallback;
}

static void read_conf_flags(const char *path, bool *iface_sounds, bool *mute, int *volume)
{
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
        char *eq = strchr(p, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *val = eq + 1;
        if (strcmp(p, "interface_sounds") == 0) {
            *iface_sounds = parse_bool_str(val, *iface_sounds);
        } else if (strcmp(p, "mute") == 0) {
            *mute = parse_bool_str(val, *mute);
        } else if (strcmp(p, "volume") == 0) {
            char *end = NULL;
            long v = strtol(val, &end, 10);
            if (end && *end == '\0' && v >= 0 && v <= 100) {
                *volume = (int)v;
            }
        }
    }
    fclose(f);
}

static bool caller_allows_sound(uid_t uid)
{
    bool iface_sounds = true;
    bool mute = false;
    int volume = 100;

    read_conf_flags(SYSTEM_CONF, &iface_sounds, &mute, &volume);
    struct passwd *pw = getpwuid(uid);
    if (pw && pw->pw_dir && pw->pw_dir[0]) {
        char uconf[512];
        int n = snprintf(uconf, sizeof(uconf), "%s/.config/vos/desktop.conf", pw->pw_dir);
        if (n > 0 && (size_t)n < sizeof(uconf)) {
            read_conf_flags(uconf, &iface_sounds, &mute, &volume);
        }
    }
    if (!iface_sounds || mute || volume <= 0) {
        return false;
    }

    int mfd = open("/dev/mixer", O_RDONLY | O_CLOEXEC);
    if (mfd >= 0) {
        struct vos_dsp_volume mv = {100U, 0U};
        if (ioctl(mfd, VOSDSP_GET_VOLUME, &mv) == 0) {
            if (mv.mute != 0U || mv.volume == 0U) {
                close(mfd);
                return false;
            }
        }
        close(mfd);
    }
    return true;
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static const struct cached_sound *load_sound(const char *name)
{
    for (int i = 0; i < g_cache_count; i++) {
        if (strcmp(g_cache[i].name, name) == 0) {
            return &g_cache[i];
        }
    }
    if (g_cache_count >= MAX_CACHE) {
        return NULL;
    }

    char path[256];
    int n = snprintf(path, sizeof(path), "%s/%s.wav", SOUNDS_DIR, name);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        return NULL;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 44 ||
        (size_t)st.st_size > MAX_WAV_BYTES) {
        close(fd);
        return NULL;
    }
    size_t fsize = (size_t)st.st_size;
    uint8_t *buf = malloc(fsize);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t got = 0;
    while (got < fsize) {
        ssize_t r = read(fd, buf + got, fsize - got);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0) {
            break;
        }
        got += (size_t)r;
    }
    close(fd);

    if (got < 44 || memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        free(buf);
        return NULL;
    }

    uint16_t audio_fmt = 0, channels = 0, bits = 0;
    uint32_t rate = 0;
    const uint8_t *data_ptr = NULL;
    uint32_t data_len = 0;

    size_t off = 12;
    while (off + 8 <= got) {
        const uint8_t *ch = buf + off;
        uint32_t sz = read_le32(ch + 4);
        off += 8;
        if (off + sz > got) {
            break;
        }
        if (memcmp(ch, "fmt ", 4) == 0 && sz >= 16) {
            audio_fmt = read_le16(buf + off);
            channels = read_le16(buf + off + 2);
            rate = read_le32(buf + off + 4);
            bits = read_le16(buf + off + 14);
        } else if (memcmp(ch, "data", 4) == 0) {
            data_ptr = buf + off;
            data_len = sz;
        }
        off += sz + (sz & 1U);
    }

    if (!data_ptr || data_len < 4 || audio_fmt != 1 || channels != MIX_CHANNELS ||
        rate != MIX_RATE || bits != 16) {
        free(buf);
        return NULL;
    }

    size_t sample_count = (size_t)(data_len / 2U);
    int16_t *pcm = malloc(sample_count * sizeof(int16_t));
    if (!pcm) {
        free(buf);
        return NULL;
    }
    memcpy(pcm, data_ptr, sample_count * sizeof(int16_t));
    free(buf);

    struct cached_sound *slot = &g_cache[g_cache_count++];
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->samples = pcm;
    slot->sample_count = sample_count;
    return slot;
}

static bool has_active_voices(void)
{
    for (int i = 0; i < MAX_VOICES; i++) {
        if (g_voices[i].active) {
            return true;
        }
    }
    return false;
}

static void drop_all_voices(void)
{
    for (int i = 0; i < MAX_VOICES; i++) {
        g_voices[i].active = false;
        g_voices[i].sound = NULL;
        g_voices[i].pos = 0;
    }
}

static void start_voice(const struct cached_sound *snd)
{
    int slot = -1;
    size_t oldest_pos = 0;
    for (int i = 0; i < MAX_VOICES; i++) {
        if (!g_voices[i].active) {
            slot = i;
            break;
        }
        if (g_voices[i].pos >= oldest_pos) {
            oldest_pos = g_voices[i].pos;
            slot = i;
        }
    }
    if (slot >= 0) {
        g_voices[slot].active = true;
        g_voices[slot].sound = snd;
        g_voices[slot].pos = 0;
    }
}

static void close_dsp(bool drain)
{
    if (g_dsp_fd >= 0) {
        if (drain) {
            (void)ioctl(g_dsp_fd, VOSDSP_DRAIN, 0);
        }
        close(g_dsp_fd);
        g_dsp_fd = -1;
    }
}

static bool ensure_dsp_open(void)
{
    if (g_dsp_fd >= 0) {
        return true;
    }
    int fd = open("/dev/dsp", O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        // /dev/dsp is exclusive (EBUSY) or unavailable; drop gracefully without blocking.
        drop_all_voices();
        return false;
    }
    struct vos_dsp_params p = {
        .rate = MIX_RATE,
        .channels = MIX_CHANNELS,
        .format = VOSDSP_FMT_S16LE,
        .period_bytes = MIX_CHUNK_BYTES,
    };
    if (ioctl(fd, VOSDSP_SET_PARAMS, &p) != 0) {
        close(fd);
        drop_all_voices();
        return false;
    }
    g_dsp_fd = fd;
    return true;
}

static void handle_client(int listen_fd)
{
    for (;;) {
        int cfd = accept(listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                break;
            }
            break;
        }
        struct ucred cred;
        socklen_t clen = sizeof(cred);
        uid_t uid = 0;
        if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) == 0) {
            uid = cred.uid;
        }
        char buf[128];
        ssize_t n = recv(cfd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
        close(cfd);
        if (n <= 0) {
            continue;
        }
        buf[n] = '\0';
        buf[strcspn(buf, "\r\n")] = '\0';
        if (strncmp(buf, "play ", 5) != 0) {
            continue;
        }
        const char *name = buf + 5;
        while (*name == ' ') {
            name++;
        }
        if (!valid_sound_name(name)) {
            continue;
        }
        if (!caller_allows_sound(uid)) {
            continue;
        }
        const struct cached_sound *snd = load_sound(name);
        if (snd) {
            start_voice(snd);
        }
    }
}

static void mix_and_write_chunk(void)
{
    int16_t out[MIX_CHUNK_SAMP];
    bool any = false;

    for (size_t i = 0; i < MIX_CHUNK_SAMP; i++) {
        int32_t acc = 0;
        for (int v = 0; v < MAX_VOICES; v++) {
            if (!g_voices[v].active) {
                continue;
            }
            const struct cached_sound *s = g_voices[v].sound;
            if (g_voices[v].pos < s->sample_count) {
                acc += (int32_t)s->samples[g_voices[v].pos++];
                any = true;
            }
            if (g_voices[v].pos >= s->sample_count) {
                g_voices[v].active = false;
                g_voices[v].sound = NULL;
                g_voices[v].pos = 0;
            }
        }
        if (acc > 32767) {
            acc = 32767;
        } else if (acc < -32768) {
            acc = -32768;
        }
        out[i] = (int16_t)acc;
    }

    if (!any) {
        return;
    }
    const uint8_t *p = (const uint8_t *)out;
    size_t rem = sizeof(out);
    while (rem > 0 && !g_stop) {
        ssize_t w = write(g_dsp_fd, p, rem);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            close_dsp(false);
            drop_all_voices();
            return;
        }
        p += (size_t)w;
        rem -= (size_t)w;
    }
}

static int setup_listener(const char *sock_path)
{
    unlink(sock_path);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("vsoundd: socket");
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("vsoundd: bind");
        close(fd);
        return -1;
    }
    (void)chmod(sock_path, 0666);
    if (listen(fd, 32) != 0) {
        perror("vsoundd: listen");
        close(fd);
        unlink(sock_path);
        return -1;
    }
    return fd;
}

int main(void)
{
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    int lfd = setup_listener(SOCK_PATH);
    if (lfd < 0) {
        return 1;
    }

    while (!g_stop) {
        struct pollfd pfd = {
            .fd = lfd,
            .events = POLLIN,
            .revents = 0,
        };
        int timeout = has_active_voices() ? 0 : -1;
        int rc = poll(&pfd, 1, timeout);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pfd.revents & POLLIN) {
            handle_client(lfd);
        }
        if (has_active_voices()) {
            if (ensure_dsp_open()) {
                mix_and_write_chunk();
                if (!has_active_voices()) {
                    close_dsp(true);
                }
            }
        } else if (g_dsp_fd >= 0) {
            close_dsp(true);
        }
    }

    close_dsp(false);
    close(lfd);
    unlink(SOCK_PATH);
    for (int i = 0; i < g_cache_count; i++) {
        free(g_cache[i].samples);
    }
    return 0;
}
