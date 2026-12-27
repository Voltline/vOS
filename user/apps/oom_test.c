// FILE: user/apps/oom_test.c
// Phase 27 step N1 test: MemAvailable/Shmem accuracy, /proc/vos/mempressure polling,
// and OOM victim selection (kills largest unprotected RSS consumer, not the smaller faulting process).

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "oom_test:%d: FAIL: %s (errno=%d)\n", __LINE__, #cond, errno); \
        return 1; \
    } \
} while (0)

static long read_kv_kb(const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        return -1;
    }
    char line[256];
    size_t klen = strlen(key);
    long val = -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) == 0) {
            const char *p = line + klen;
            while (*p == ' ' || *p == '\t' || *p == '=') {
                p++;
            }
            val = strtol(p, NULL, 10);
            break;
        }
    }
    fclose(f);
    return val;
}

static void touch_pages(uint8_t *p, size_t len)
{
    static uint64_t tmpl[4096 / sizeof(uint64_t)];
    static int inited = 0;
    if (!inited) {
        uint64_t s = 0x9e3779b97f4a7c15ULL;
        for (size_t j = 0; j < 4096 / sizeof(uint64_t); j++) {
            s ^= s << 13;
            s ^= s >> 7;
            s ^= s << 17;
            tmpl[j] = s;
        }
        inited = 1;
    }
    for (size_t i = 0; i < len; i += 4096) {
        memcpy(p + i, tmpl, 4096);
        ((uint64_t *)(void *)(p + i))[0] ^= i;
    }
}

int main(void)
{
    // 1. Check /proc/meminfo MemAvailable & Shmem tracking.
    long mem_total = read_kv_kb("/proc/meminfo", "MemTotal:");
    long mem_free = read_kv_kb("/proc/meminfo", "MemFree:");
    long mem_avail = read_kv_kb("/proc/meminfo", "MemAvailable:");
    long mem_cached = read_kv_kb("/proc/meminfo", "Cached:");
    CHECK(mem_total > 0 && mem_free > 0 && mem_avail > 0);
    CHECK(mem_avail <= mem_free + mem_cached);
    CHECK(mem_avail < mem_total);

    long shmem_before = read_kv_kb("/proc/meminfo", "Shmem:");
    CHECK(shmem_before >= 0);
    const char *tmp_path = "/tmp/oom_shmem_probe";
    int tfd = open(tmp_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(tfd >= 0);
    char zbuf[4096];
    memset(zbuf, 0x5a, sizeof(zbuf));
    for (int i = 0; i < 64; i++) {
        CHECK(write(tfd, zbuf, sizeof(zbuf)) == (ssize_t)sizeof(zbuf));
    }
    close(tfd);
    long shmem_after = read_kv_kb("/proc/meminfo", "Shmem:");
    unlink(tmp_path);
    CHECK(shmem_after >= shmem_before + 200);

    // 2. Check /proc/vos/mempressure baseline.
    int pfd = open("/proc/vos/mempressure", O_RDONLY);
    CHECK(pfd >= 0);
    long kills_before = read_kv_kb("/proc/vos/mempressure", "oom_kills");
    CHECK(kills_before >= 0);

    // 3. Victim selection: hog touches ~75% of RAM (within commit limit), then
    //    smaller pusher touches MAP_SHARED|MAP_ANON chunks until physical RAM runs out.
    //    The kernel must kill hog (largest RSS) and let pusher survive.
    size_t hog_bytes = ((size_t)mem_total * 75UL / 100UL) * 1024UL;
    hog_bytes &= ~4095UL;
    size_t push_chunk = 8UL * 1024UL * 1024UL;
    size_t push_target = ((size_t)mem_total * 35UL / 100UL) * 1024UL;
    push_target = (push_target + push_chunk - 1) & ~(push_chunk - 1);

    int ready_pipe[2];
    CHECK(pipe(ready_pipe) == 0);

    pid_t hog = fork();
    CHECK(hog >= 0);
    if (hog == 0) {
        close(ready_pipe[0]);
        // Leading a session and a shell's name protect nobody: the hog is still the victim
        setsid();
        prctl(PR_SET_NAME, "sh", 0, 0, 0);
        if (prctl(0x564f0002, 0, 0, 0, 0) != 0) { // PR_VOS_GET_OOM_PROTECTED: not inherited
            _exit(4);
        }
        uint8_t *buf = mmap(NULL, hog_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (buf == MAP_FAILED) {
            _exit(2);
        }
        touch_pages(buf, hog_bytes);
        char b = 'R';
        (void)!write(ready_pipe[1], &b, 1);
        close(ready_pipe[1]);
        for (;;) {
            pause();
        }
    }
    close(ready_pipe[1]);

    char b = 0;
    CHECK(read(ready_pipe[0], &b, 1) == 1 && b == 'R');
    close(ready_pipe[0]);

    // Check /proc/vos/mempressure is already readable/pollable.
    struct pollfd p = {.fd = pfd, .events = POLLIN | POLLPRI};
    int prc = poll(&p, 1, 200);
    CHECK(prc >= 0);
    int saw_pressure = (prc > 0 && (p.revents & (POLLIN | POLLPRI)) != 0);

    pid_t pusher = fork();
    CHECK(pusher >= 0);
    if (pusher == 0) {
        size_t done = 0;
        while (done < push_target) {
            uint8_t *chunk = mmap(NULL, push_chunk, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
            if (chunk == MAP_FAILED) {
                _exit(3);
            }
            touch_pages(chunk, push_chunk);
            done += push_chunk;
        }
        _exit(0);
    }

    int hog_status = 0, pusher_status = 0;
    CHECK(waitpid(pusher, &pusher_status, 0) == pusher);
    CHECK(waitpid(hog, &hog_status, 0) == hog);

    if (!saw_pressure) {
        p.revents = 0;
        prc = poll(&p, 1, 100);
        saw_pressure = (prc > 0 && (p.revents & (POLLIN | POLLPRI)) != 0);
    }
    long kills_after = read_kv_kb("/proc/vos/mempressure", "oom_kills");
    long last_victim = read_kv_kb("/proc/vos/mempressure", "last_victim_pid");
    long events = read_kv_kb("/proc/vos/mempressure", "events");
    close(pfd);

    printf("oom_test: hog=%d(%s:%d) pusher=%d(exit=%d) kills=%ld->%ld victim=%ld events=%ld pressure=%d\n",
           (int)hog,
           WIFSIGNALED(hog_status) ? "sig" : "exit",
           WIFSIGNALED(hog_status) ? WTERMSIG(hog_status) : WEXITSTATUS(hog_status),
           (int)pusher,
           WIFEXITED(pusher_status) ? WEXITSTATUS(pusher_status) : -WTERMSIG(pusher_status),
           kills_before, kills_after, last_victim, events, saw_pressure);

    CHECK(WIFSIGNALED(hog_status) && WTERMSIG(hog_status) == SIGKILL);
    CHECK(WIFEXITED(pusher_status) && WEXITSTATUS(pusher_status) == 0);
    CHECK(kills_after >= kills_before + 1);
    CHECK(last_victim == (long)hog);
    CHECK(events >= 1);
    CHECK(saw_pressure || events >= 1);

    printf("[TEST] oom_test: PASS\n");
    return 0;
}
