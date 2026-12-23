// FILE: user/apps/smp_test.c
// Verification for SMP, POSIX threads (clone + futex + pthread_mutex), and POSIX signals

#define _POSIX_C_SOURCE 200809L

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_counter = 0;
static volatile int g_sigusr1_hits = 0;

static void sigusr1_handler(int sig)
{
    if (sig == SIGUSR1) {
        g_sigusr1_hits++;
    }
}

static void *worker_fn(void *arg)
{
    int loops = *(int *)arg;
    for (int i = 0; i < loops; i++) {
        pthread_mutex_lock(&g_lock);
        g_counter++;
        pthread_mutex_unlock(&g_lock);
    }
    return (void *)(long)loops;
}

int main(void)
{
    // 1. Verify POSIX signal delivery & sigreturn
    struct sigaction sa;
    sa.sa_handler = sigusr1_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        printf("[TEST] smp: FAIL (sigaction)\n");
        return 1;
    }

    kill(getpid(), SIGUSR1);
    kill(getpid(), SIGUSR1);
    if (g_sigusr1_hits != 2) {
        printf("[TEST] smp: FAIL (sigusr1_hits=%d expected=2)\n", g_sigusr1_hits);
        return 1;
    }

    // 2. Verify preemptive SMP pthreads + futex mutex contention
    const int num_threads = 4;
    int loops = 2500;
    pthread_t tids[4];
    for (int i = 0; i < num_threads; i++) {
        if (pthread_create(&tids[i], NULL, worker_fn, &loops) != 0) {
            printf("[TEST] smp: FAIL (pthread_create %d)\n", i);
            return 1;
        }
    }
    for (int i = 0; i < num_threads; i++) {
        void *ret = NULL;
        if (pthread_join(tids[i], &ret) != 0 || (long)ret != loops) {
            printf("[TEST] smp: FAIL (pthread_join %d)\n", i);
            return 1;
        }
    }

    int expected = num_threads * loops;
    if (g_counter != expected) {
        printf("[TEST] smp: FAIL (counter=%d expected=%d)\n", g_counter, expected);
        return 1;
    }

    printf("[SMP] pthreads=%d counter=%d signals=%d\n", num_threads, g_counter, g_sigusr1_hits);
    printf("[TEST] smp: PASS\n");
    return 0;
}
