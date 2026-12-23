// FILE: user/apps/timer_test.c
// Regression tests for clocks, timers, queued signals, and event descriptors. Usage: timer_test [case]

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            printf("  %s:%d: %s (errno=%d)\n", __func__, __LINE__, #cond, errno);      \
            return 1;                                                                  \
        }                                                                              \
    } while (0)
#define FAILS(expr, err) CHECK((errno = 0, (expr)) == -1 && errno == (err))

#define MS 1000000LL
#define SEC 1000000000LL

static int64_t now_ns(clockid_t clock)
{
    struct timespec ts;
    clock_gettime(clock, &ts);
    return ts.tv_sec * SEC + ts.tv_nsec;
}

static struct timespec ts_of(int64_t ns)
{
    return (struct timespec){ns / SEC, ns % SEC};
}

static int64_t ns_of(struct timespec ts)
{
    return ts.tv_sec * SEC + ts.tv_nsec;
}

static struct itimerspec its_of(int64_t value, int64_t interval)
{
    return (struct itimerspec){.it_interval = ts_of(interval), .it_value = ts_of(value)};
}

static void sleep_ms(int64_t ms)
{
    struct timespec ts = ts_of(ms * MS);
    while (nanosleep(&ts, &ts) != 0) {
    }
}

static sigset_t set_of(int a, int b)
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, a);
    if (b) sigaddset(&set, b);
    return set;
}

static void burn(clockid_t clock, int64_t ns)
{
    int64_t end = now_ns(clock) + ns;
    while (now_ns(clock) < end) {
    }
}

static int child_ok(pid_t pid)
{
    int st = -1;
    return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static int readable(int fd, int timeout_ms)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int n = poll(&p, 1, timeout_ms);
    return n == 1 && p.revents == POLLIN;
}

// ===== Precision =====

enum { WAIT_SLEEP, WAIT_ABS_MONO, WAIT_ABS_REAL, WAIT_POLL, WAIT_SELECT, WAIT_FUTEX, WAIT_SIGNAL, WAIT_TIMERFD, WAIT_KINDS };

static void wait_once(int kind, int64_t ns)
{
    struct timespec ts = ts_of(ns);
    struct timespec real = ts_of(now_ns(CLOCK_REALTIME) + ns);
    sigset_t set = set_of(SIGUSR2, 0);
    switch (kind) {
    case WAIT_SLEEP:
        nanosleep(&ts, NULL);
        break;
    case WAIT_ABS_MONO:
        ts = ts_of(now_ns(CLOCK_MONOTONIC) + ns);
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        break;
    case WAIT_ABS_REAL:
        clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &real, NULL);
        break;
    case WAIT_POLL:
        ppoll(NULL, 0, &ts, NULL);
        break;
    case WAIT_SELECT:
        pselect(0, NULL, NULL, NULL, &ts, NULL);
        break;
    case WAIT_FUTEX: {
        sem_t sem;
        sem_init(&sem, 0, 0);
        sem_timedwait(&sem, &real);
        break;
    }
    case WAIT_SIGNAL:
        sigtimedwait(&set, NULL, &ts);
        break;
    case WAIT_TIMERFD: {
        int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
        struct itimerspec its = its_of(ns, 0);
        uint64_t n;
        timerfd_settime(fd, 0, &its, NULL);
        if (read(fd, &n, sizeof(n)) != sizeof(n)) {
            ns = 0;
        }
        close(fd);
        break;
    }
    default:
        break;
    }
}

// No wait may end early. The best of many must be precise; single ones suffer from a busy host.
static int t_precision(void)
{
    for (int kind = 0; kind < WAIT_KINDS; kind++) {
        int64_t best = SEC;
        for (int i = 0; i < 30 && (i < 5 || best > MS); i++) {
            int64_t ns = 2 * MS + i * 137001;
            int64_t start = now_ns(CLOCK_MONOTONIC);
            wait_once(kind, ns);
            int64_t late = now_ns(CLOCK_MONOTONIC) - start - ns;
            if (late < 0) printf("  wait %d ended %d ns early\n", kind, (int)-late);
            CHECK(late >= 0);
            best = late < best ? late : best;
        }
        if (best > MS) printf("  wait %d is %d us late\n", kind, (int)(best / 1000));
        CHECK(best <= MS);
    }
    return 0;
}

// ===== Clocks =====

static void *burn_thread(void *arg)
{
    burn(CLOCK_THREAD_CPUTIME_ID, 30 * MS);
    clockid_t clock;
    pthread_getcpuclockid(pthread_self(), &clock);
    *(int64_t *)arg = now_ns(clock);
    return NULL;
}

static int t_clocks(void)
{
    struct timespec ts;
    for (int clock = CLOCK_REALTIME; clock <= CLOCK_BOOTTIME; clock++) {
        CHECK(clock_getres(clock, &ts) == 0 && ns_of(ts) > 0 && ns_of(ts) <= MS);
        CHECK(clock_gettime(clock, &ts) == 0);
    }
    FAILS(clock_getres(99, &ts), EINVAL);
    FAILS(clock_gettime(99, &ts), EINVAL);

    int64_t self = now_ns(CLOCK_THREAD_CPUTIME_ID);
    int64_t cpu = 0;
    pthread_t t;
    CHECK(pthread_create(&t, NULL, burn_thread, &cpu) == 0 && pthread_join(t, NULL) == 0);
    CHECK(cpu >= 30 * MS);
    CHECK(now_ns(CLOCK_THREAD_CPUTIME_ID) - self < 25 * MS);
    CHECK(now_ns(CLOCK_PROCESS_CPUTIME_ID) >= cpu);

    clockid_t clock;
    CHECK(clock_getcpuclockid(getpid(), &clock) == 0 && now_ns(clock) >= cpu);
    CHECK(clock_getcpuclockid(99999, &clock) == ESRCH);

    CHECK(clock_nanosleep(CLOCK_MONOTONIC, 0, &(struct timespec){0, SEC}, NULL) == EINVAL);
    CHECK(clock_nanosleep(CLOCK_THREAD_CPUTIME_ID, 0, &(struct timespec){0, 1}, NULL) == EINVAL);
    CHECK(clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &(struct timespec){0, 1}, NULL) == 0);
    FAILS(clock_settime(CLOCK_MONOTONIC, &(struct timespec){1, 0}), EINVAL);
    return 0;
}

static void *sleep_until(void *arg)
{
    clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, (const struct timespec *)arg, NULL);
    return NULL;
}

// Absolute realtime waits follow clock_settime(); relative ones do not.
static int t_settime(void)
{
    int64_t start = now_ns(CLOCK_MONOTONIC);
    int64_t offset = now_ns(CLOCK_REALTIME) - start;
    struct timespec until = ts_of(start + offset + 1000 * SEC);
    pthread_t t;
    CHECK(pthread_create(&t, NULL, sleep_until, &until) == 0);
    int absolute = timerfd_create(CLOCK_REALTIME, 0);
    int relative = timerfd_create(CLOCK_REALTIME, 0);
    struct itimerspec its = {.it_value = until};
    CHECK(timerfd_settime(absolute, TFD_TIMER_ABSTIME, &its, NULL) == 0);
    its = its_of(1000 * SEC, 0);
    CHECK(timerfd_settime(relative, 0, &its, NULL) == 0);
    sleep_ms(20);
    CHECK(!readable(absolute, 0));

    struct timespec ts = ts_of(now_ns(CLOCK_REALTIME) + 1001 * SEC);
    CHECK(clock_settime(CLOCK_REALTIME, &ts) == 0);
    int ok = readable(absolute, 5000) && !readable(relative, 0);
    ok = pthread_join(t, NULL) == 0 && ok && now_ns(CLOCK_MONOTONIC) - start < 100 * SEC;
    ts = ts_of(now_ns(CLOCK_MONOTONIC) + offset);
    CHECK(clock_settime(CLOCK_REALTIME, &ts) == 0 && ok);
    close(absolute);
    close(relative);
    return 0;
}

// ===== Queued signals =====

static volatile int seen[64];
static volatile int seen_count;
static siginfo_t last_info;

static void record(int sig, siginfo_t *info, void *ctx)
{
    (void)sig;
    (void)ctx;
    last_info = *info;
    if (seen_count < 64) {
        seen[seen_count++] = info->si_value.sival_int;
    }
}

static void catch(int sig)
{
    struct sigaction sa = {.sa_sigaction = record, .sa_flags = SA_SIGINFO | SA_RESTART};
    sigfillset(&sa.sa_mask);
    sigaction(sig, &sa, NULL);
    seen_count = 0;
}

static int queue(int sig, int value)
{
    return sigqueue(getpid(), sig, (union sigval){.sival_int = value});
}

static int t_queue(void)
{
    int a = SIGRTMIN;
    int b = SIGRTMIN + 3;
    sigset_t set = set_of(a, b);
    sigset_t pending;
    siginfo_t info;
    struct timespec zero = {0, 0};
    CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    catch(a);
    catch(b);

    // Lowest signal first, and in order of arrival within a signal
    CHECK(queue(b, 10) == 0 && queue(a, 1) == 0 && queue(b, 11) == 0 && queue(a, 2) == 0 && queue(a, 3) == 0);
    CHECK(sigpending(&pending) == 0 && sigismember(&pending, a) && sigismember(&pending, b));
    CHECK(sigprocmask(SIG_UNBLOCK, &set, NULL) == 0);
    CHECK(seen_count == 5);
    // Delivery stacks the handlers of different signals, but their masks prevent nesting here.
    CHECK(seen[0] == 1 && seen[1] == 2 && seen[2] == 3 && seen[3] == 10 && seen[4] == 11);
    CHECK(last_info.si_code == SI_QUEUE && last_info.si_pid == getpid() && last_info.si_uid == getuid());
    CHECK(sigpending(&pending) == 0 && !sigismember(&pending, a) && !sigismember(&pending, b));

    CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    CHECK(queue(b, 20) == 0 && queue(a, 21) == 0 && queue(a, 22) == 0);
    CHECK(sigwaitinfo(&set, &info) == a && info.si_value.sival_int == 21 && info.si_code == SI_QUEUE);
    CHECK(sigtimedwait(&set, &info, &zero) == a && info.si_value.sival_int == 22);
    CHECK(sigtimedwait(&set, &info, &zero) == b && info.si_value.sival_int == 20);
    FAILS(sigtimedwait(&set, &info, &zero), EAGAIN);

    // Standard signals do not queue; the first one wins.
    sigset_t usr = set_of(SIGUSR1, 0);
    CHECK(sigprocmask(SIG_BLOCK, &usr, NULL) == 0);
    CHECK(queue(SIGUSR1, 5) == 0 && queue(SIGUSR1, 6) == 0 && kill(getpid(), SIGUSR1) == 0);
    CHECK(sigwaitinfo(&usr, &info) == SIGUSR1 && info.si_value.sival_int == 5);
    FAILS(sigtimedwait(&usr, &info, &zero), EAGAIN);
    CHECK(kill(getpid(), SIGUSR1) == 0 && sigwaitinfo(&usr, &info) == SIGUSR1);
    CHECK(info.si_code == SI_USER && info.si_pid == getpid());

    // The queue is limited, and stays usable.
    int n = 0;
    while (n < 100000 && queue(a, n) == 0) n++;
    CHECK(n >= 32 && n < 100000 && errno == EAGAIN);
    for (int i = 0; i < n; i++) {
        CHECK(sigtimedwait(&set, &info, &zero) == a && info.si_value.sival_int == i);
    }
    CHECK(queue(a, 1) == 0 && sigwaitinfo(&set, &info) == a);

    // Direct system calls
    memset(&info, 0, sizeof(info));
    info.si_code = SI_QUEUE;
    info.si_value.sival_ptr = (void *)0x123456789abcUL;
    CHECK(syscall(SYS_rt_tgsigqueueinfo, getpid(), gettid(), a, &info) == 0);
    memset(&info, 0, sizeof(info));
    CHECK(sigwaitinfo(&set, &info) == a && info.si_value.sival_ptr == (void *)0x123456789abcUL);
    info.si_code = SI_USER;
    FAILS(syscall(SYS_rt_sigqueueinfo, getppid(), a, &info), EPERM);
    CHECK(queue(0, 0) == 0);
    FAILS(queue(65, 0), EINVAL);
    FAILS(sigqueue(99999, a, (union sigval){0}), ESRCH);
    pid_t pid = fork();
    if (pid == 0) {
        CHECK(sigpending(&pending) == 0 && !sigismember(&pending, a));
        CHECK(setuid(1000) == 0);
        FAILS(sigqueue(getppid(), a, (union sigval){0}), EPERM);
        _exit(0);
    }
    CHECK(child_ok(pid));
    return 0;
}

// ===== POSIX timers =====

static timer_t make_timer(clockid_t clock, int notify, int sig, int value)
{
    struct sigevent ev = {.sigev_notify = notify, .sigev_signo = sig, .sigev_value.sival_int = value};
    timer_t t;
    return timer_create(clock, &ev, &t) == 0 ? t : (timer_t)-1L;
}

static int t_timer(void)
{
    int sig = SIGRTMIN + 1;
    sigset_t set = set_of(sig, SIGALRM);
    siginfo_t info;
    struct itimerspec cur;
    struct itimerspec its = its_of(5 * MS, 0);
    struct timespec limit = {10, 0};
    CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);

    timer_t t = make_timer(CLOCK_MONOTONIC, SIGEV_SIGNAL, sig, 42);
    CHECK(t != (timer_t)-1L && timer_gettime(t, &cur) == 0 && ns_of(cur.it_value) == 0);
    int64_t start = now_ns(CLOCK_MONOTONIC);
    CHECK(timer_settime(t, 0, &its, NULL) == 0 && timer_gettime(t, &cur) == 0);
    CHECK(ns_of(cur.it_value) > 0 && ns_of(cur.it_value) <= 5 * MS && ns_of(cur.it_interval) == 0);
    CHECK(sigtimedwait(&set, &info, &limit) == sig && now_ns(CLOCK_MONOTONIC) - start >= 5 * MS);
    CHECK(info.si_code == SI_TIMER && info.si_value.sival_int == 42 && info.si_overrun == 0);
    CHECK(info.si_timerid == (int)(intptr_t)t);
    CHECK(timer_gettime(t, &cur) == 0 && ns_of(cur.it_value) == 0);

    // Expirations while the signal is pending are overruns, not signals.
    its = its_of(2 * MS, 2 * MS);
    start = now_ns(CLOCK_MONOTONIC);
    CHECK(timer_settime(t, 0, &its, NULL) == 0);
    sleep_ms(50);
    CHECK(sigtimedwait(&set, &info, &limit) == sig);
    int most = (int)((now_ns(CLOCK_MONOTONIC) - start) / (2 * MS));
    CHECK(info.si_overrun >= 23 && info.si_overrun < most && timer_getoverrun(t) == info.si_overrun);
    CHECK(sigtimedwait(&set, &info, &limit) == sig);
    its = its_of(0, 0);
    CHECK(timer_settime(t, 0, &its, &cur) == 0 && ns_of(cur.it_interval) == 2 * MS && ns_of(cur.it_value) > 0);
    limit = ts_of(20 * MS);
    while (sigtimedwait(&set, &info, &limit) == sig) {
    }

    // A period too short to signal individually still counts every expiration.
    its = its_of(1000, 1000);
    CHECK(timer_settime(t, 0, &its, NULL) == 0);
    sleep_ms(10);
    limit = (struct timespec){10, 0};
    CHECK(sigtimedwait(&set, &info, &limit) == sig && info.si_overrun >= 9000);

    // Deleting a timer also removes its pending signal.
    sleep_ms(5);
    CHECK(timer_delete(t) == 0);
    limit = ts_of(5 * MS);
    FAILS(sigtimedwait(&set, &info, &limit), EAGAIN);
    FAILS(syscall(SYS_timer_delete, (int)(intptr_t)t), EINVAL);
    FAILS(timer_gettime(t, &cur), EINVAL);
    FAILS(timer_getoverrun(t), EINVAL);
    FAILS(timer_settime(t, 0, &its, NULL), EINVAL);

    // Absolute times, also in the past; the default event is SIGALRM with the timer ID.
    CHECK(timer_create(CLOCK_REALTIME, NULL, &t) == 0);
    its = (struct itimerspec){.it_value = ts_of(now_ns(CLOCK_REALTIME) + 5 * MS)};
    limit = (struct timespec){10, 0};
    CHECK(timer_settime(t, TIMER_ABSTIME, &its, NULL) == 0);
    CHECK(sigtimedwait(&set, &info, &limit) == SIGALRM && info.si_value.sival_int == (int)(intptr_t)t);
    CHECK(now_ns(CLOCK_REALTIME) >= ns_of(its.it_value));
    its = its_of(1, 0);
    CHECK(timer_settime(t, TIMER_ABSTIME, &its, NULL) == 0 && sigtimedwait(&set, &info, &limit) == SIGALRM);
    its.it_value.tv_nsec = SEC;
    FAILS(timer_settime(t, 0, &its, NULL), EINVAL);
    CHECK(timer_delete(t) == 0);

    // SIGEV_NONE only counts down.
    t = make_timer(CLOCK_MONOTONIC, SIGEV_NONE, 0, 0);
    its = its_of(3 * MS, 0);
    CHECK(t != (timer_t)-1L && timer_settime(t, 0, &its, NULL) == 0);
    sleep_ms(5);
    CHECK(timer_gettime(t, &cur) == 0 && ns_of(cur.it_value) == 0 && timer_delete(t) == 0);

    // Errors and the limit
    CHECK(make_timer(99, SIGEV_SIGNAL, sig, 0) == (timer_t)-1L && errno == EINVAL);
    CHECK(make_timer(CLOCK_MONOTONIC, SIGEV_SIGNAL, 65, 0) == (timer_t)-1L && errno == EINVAL);
    CHECK(make_timer(CLOCK_MONOTONIC, 77, sig, 0) == (timer_t)-1L && errno == EINVAL);
    timer_t many[1000];
    int n = 0;
    while (n < 1000 && (many[n] = make_timer(CLOCK_MONOTONIC, SIGEV_SIGNAL, sig, n)) != (timer_t)-1L) n++;
    CHECK(n >= 32 && n < 1000 && errno == EAGAIN);
    while (n > 0) CHECK(timer_delete(many[--n]) == 0);
    return 0;
}

static int t_cpu_timers(void)
{
    sigset_t set = set_of(SIGUSR1, 0);
    siginfo_t info;
    struct timespec zero = {0, 0};
    CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    const clockid_t clocks[] = {CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID};
    for (int i = 0; i < 2; i++) {
        timer_t t = make_timer(clocks[i], SIGEV_SIGNAL, SIGUSR1, i);
        struct itimerspec its = its_of(40 * MS, 0);
        int64_t start = now_ns(clocks[i]);
        CHECK(t != (timer_t)-1L && timer_settime(t, 0, &its, NULL) == 0);
        sleep_ms(60); // Sleeping does not count
        FAILS(sigtimedwait(&set, &info, &zero), EAGAIN);
        burn(clocks[i], 41 * MS);
        while (now_ns(clocks[i]) - start < 2000 * MS && sigtimedwait(&set, &info, &zero) < 0) {
        }
        CHECK(info.si_code == SI_TIMER && info.si_value.sival_int == i);
        CHECK(now_ns(clocks[i]) - start >= 40 * MS && timer_delete(t) == 0);
        memset(&info, 0, sizeof(info));
    }
    return 0;
}

static volatile int64_t itimer_at;
static volatile int itimer_hits;

static void on_itimer(int sig)
{
    (void)sig;
    itimer_at = now_ns(CLOCK_MONOTONIC);
    itimer_hits++;
}

static int t_itimers(void)
{
    struct itimerval tv = {.it_value = {0, 30000}, .it_interval = {0, 30000}};
    struct itimerval cur;
    const int which[] = {ITIMER_REAL, ITIMER_VIRTUAL, ITIMER_PROF};
    const int sigs[] = {SIGALRM, SIGVTALRM, SIGPROF};
    for (int i = 0; i < 3; i++) {
        CHECK(signal(sigs[i], on_itimer) != SIG_ERR);
        itimer_hits = 0;
        int64_t start = now_ns(CLOCK_MONOTONIC);
        CHECK(setitimer(which[i], &tv, NULL) == 0 && getitimer(which[i], &cur) == 0);
        CHECK(cur.it_interval.tv_usec == 30000 && cur.it_value.tv_usec > 0 && cur.it_value.tv_usec <= 30000);
        if (which[i] != ITIMER_REAL) {
            sleep_ms(50);
            CHECK(itimer_hits == 0);
        }
        while (itimer_hits < 2 && now_ns(CLOCK_MONOTONIC) - start < 10 * SEC) {
        }
        CHECK(itimer_hits >= 2 && itimer_at - start >= 60 * MS);
        CHECK(setitimer(which[i], &(struct itimerval){0}, &cur) == 0 && cur.it_interval.tv_usec == 30000);
        CHECK(getitimer(which[i], &cur) == 0 && cur.it_value.tv_sec == 0 && cur.it_value.tv_usec == 0);
        signal(sigs[i], SIG_DFL);
    }
    FAILS(setitimer(3, &tv, NULL), EINVAL);
    tv.it_value.tv_usec = 1000000;
    FAILS(setitimer(ITIMER_REAL, &tv, NULL), EINVAL);
    return 0;
}

static sem_t notified;
static volatile int notify_value;

static void on_notify(union sigval value)
{
    notify_value += value.sival_int;
    sem_post(&notified);
}

static void *wait_directed(void *arg)
{
    sigset_t set = set_of(SIGRTMIN + 2, 0);
    siginfo_t info;
    struct timespec limit = {10, 0};
    *(volatile int *)arg = gettid();
    sem_post(&notified);
    return (void *)(intptr_t)(sigtimedwait(&set, &info, &limit) == SIGRTMIN + 2 ? info.si_value.sival_int : -1);
}

static int t_threads(void)
{
    // SIGEV_THREAD
    sem_init(&notified, 0, 0);
    struct sigevent ev = {.sigev_notify = SIGEV_THREAD, .sigev_notify_function = on_notify, .sigev_value.sival_int = 7};
    timer_t t;
    CHECK(timer_create(CLOCK_MONOTONIC, &ev, &t) == 0);
    struct itimerspec its = its_of(3 * MS, 3 * MS);
    CHECK(timer_settime(t, 0, &its, NULL) == 0);
    for (int i = 0; i < 3; i++) CHECK(sem_wait(&notified) == 0);
    CHECK(notify_value >= 21 && notify_value % 7 == 0 && timer_delete(t) == 0);
    sleep_ms(20);
    while (sem_trywait(&notified) == 0) {
    }

    // SIGEV_THREAD_ID
    sigset_t set = set_of(SIGRTMIN + 2, 0);
    CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    volatile int tid = 0;
    pthread_t th;
    void *result = NULL;
    CHECK(pthread_create(&th, NULL, wait_directed, (void *)&tid) == 0 && sem_wait(&notified) == 0);
    ev = (struct sigevent){.sigev_notify = SIGEV_THREAD_ID, .sigev_signo = SIGRTMIN + 2, .sigev_value.sival_int = 9};
    ev.sigev_notify_thread_id = tid;
    its = its_of(2 * MS, 2 * MS);
    CHECK(timer_create(CLOCK_MONOTONIC, &ev, &t) == 0 && timer_settime(t, 0, &its, NULL) == 0);
    CHECK(pthread_join(th, &result) == 0 && result == (void *)9);
    sleep_ms(10); // The timer outlives its thread
    sigset_t pending;
    CHECK(sigpending(&pending) == 0 && !sigismember(&pending, SIGRTMIN + 2) && timer_delete(t) == 0);
    ev.sigev_notify_thread_id = 99999;
    FAILS(timer_create(CLOCK_MONOTONIC, &ev, &t), EINVAL);
    return 0;
}

static int t_fork_exec(void)
{
    int sig = SIGRTMIN + 1;
    sigset_t set = set_of(sig, SIGALRM);
    CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    timer_t t = make_timer(CLOCK_MONOTONIC, SIGEV_SIGNAL, sig, 1);
    struct itimerspec its = its_of(20 * MS, 20 * MS);
    struct itimerval tv = {.it_value = {0, 200000}};
    CHECK(t != (timer_t)-1L && timer_settime(t, 0, &its, NULL) == 0 && setitimer(ITIMER_REAL, &tv, NULL) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        struct itimerspec cur;
        siginfo_t info;
        FAILS(timer_gettime(t, &cur), EINVAL);
        CHECK(getitimer(ITIMER_REAL, &tv) == 0 && tv.it_value.tv_sec == 0 && tv.it_value.tv_usec == 0);
        FAILS(sigtimedwait(&set, &info, &(struct timespec){0, 50 * MS}), EAGAIN);
        _exit(0);
    }
    CHECK(child_ok(pid) && timer_delete(t) == 0);
    pid = fork();
    if (pid == 0) {
        tv.it_value.tv_usec = 200000;
        t = make_timer(CLOCK_MONOTONIC, SIGEV_SIGNAL, sig, 1);
        CHECK(timer_settime(t, 0, &its, NULL) == 0 && setitimer(ITIMER_REAL, &tv, NULL) == 0);
        execl("/proc/self/exe", "timer_test", "after-exec", (char *)NULL);
        _exit(1);
    }
    CHECK(child_ok(pid));
    tv.it_value.tv_usec = 0;
    CHECK(setitimer(ITIMER_REAL, &tv, NULL) == 0);
    return 0;
}

// Runs after execve(): the interval timer is still armed, the POSIX timer is gone.
static int after_exec(void)
{
    sigset_t set = set_of(SIGRTMIN + 1, 0);
    siginfo_t info;
    struct itimerspec cur;
    FAILS(timer_gettime((timer_t)0, &cur), EINVAL);
    sigtimedwait(&set, &info, &(struct timespec){0, 0}); // May have been pending already
    FAILS(sigtimedwait(&set, &info, &(struct timespec){0, 50 * MS}), EAGAIN);
    set = set_of(SIGALRM, 0);
    CHECK(sigtimedwait(&set, &info, &(struct timespec){10, 0}) == SIGALRM);
    return 0;
}

// ===== Event descriptors =====

static void *delayed_write(void *arg)
{
    sleep_ms(20);
    eventfd_write(*(int *)arg, 3);
    return NULL;
}

static void *delayed_read(void *arg)
{
    eventfd_t v = 0;
    sleep_ms(20);
    eventfd_read(*(int *)arg, &v);
    return NULL;
}

static int t_eventfd(void)
{
    eventfd_t v = 0;
    char small[4];
    int fd = eventfd(5, EFD_NONBLOCK | EFD_CLOEXEC);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && (fcntl(fd, F_GETFL) & O_NONBLOCK));
    CHECK(eventfd_write(fd, 7) == 0 && eventfd_read(fd, &v) == 0 && v == 12);
    FAILS(eventfd_read(fd, &v), EAGAIN);
    CHECK(!readable(fd, 0));
    FAILS(read(fd, small, sizeof(small)), EINVAL);
    FAILS(write(fd, small, sizeof(small)), EINVAL);
    FAILS(eventfd_write(fd, UINT64_MAX), EINVAL);
    CHECK(eventfd_write(fd, UINT64_MAX - 1) == 0);
    FAILS(eventfd_write(fd, 1), EAGAIN);
    struct pollfd p = {.fd = fd, .events = POLLIN | POLLOUT};
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
    CHECK(eventfd_read(fd, &v) == 0 && v == UINT64_MAX - 1);
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLOUT);
    close(fd);

    fd = eventfd(2, EFD_SEMAPHORE);
    CHECK(eventfd_read(fd, &v) == 0 && v == 1 && eventfd_read(fd, &v) == 0 && v == 1 && !readable(fd, 0));
    close(fd);

    // Blocking reads, polls, and writes
    fd = eventfd(0, 0);
    pthread_t t;
    CHECK(pthread_create(&t, NULL, delayed_write, &fd) == 0 && eventfd_read(fd, &v) == 0 && v == 3);
    pthread_join(t, NULL);
    CHECK(pthread_create(&t, NULL, delayed_write, &fd) == 0 && readable(fd, 10000));
    pthread_join(t, NULL);
    CHECK(eventfd_write(fd, UINT64_MAX - 4) == 0 && pthread_create(&t, NULL, delayed_read, &fd) == 0);
    CHECK(eventfd_write(fd, 9) == 0);
    pthread_join(t, NULL);
    CHECK(eventfd_read(fd, &v) == 0 && v == 9);

    // Shared with children
    pid_t pid = fork();
    if (pid == 0) _exit(eventfd_write(fd, 77) != 0);
    CHECK(eventfd_read(fd, &v) == 0 && v == 77 && child_ok(pid));
    close(fd);
    FAILS(eventfd(0, 0x100), EINVAL);
    return 0;
}

static int t_timerfd(void)
{
    uint64_t n = 0;
    struct itimerspec cur;
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    FAILS(read(fd, &n, sizeof(n)), EAGAIN);
    struct itimerspec its = its_of(5 * MS, 2 * MS);
    int64_t start = now_ns(CLOCK_MONOTONIC);
    CHECK(timerfd_settime(fd, 0, &its, NULL) == 0 && timerfd_gettime(fd, &cur) == 0);
    CHECK(ns_of(cur.it_value) > 0 && ns_of(cur.it_value) <= 5 * MS && ns_of(cur.it_interval) == 2 * MS);
    CHECK(readable(fd, 10000) && now_ns(CLOCK_MONOTONIC) - start >= 5 * MS);
    sleep_ms(20);
    CHECK(read(fd, &n, sizeof(n)) == sizeof(n) && n >= 8);
    CHECK((int64_t)n <= (now_ns(CLOCK_MONOTONIC) - start - 5 * MS) / (2 * MS) + 1);
    FAILS(write(fd, &n, sizeof(n)), EINVAL);
    FAILS(read(fd, &n, 4), EINVAL);

    // Setting the timer again discards unread expirations.
    sleep_ms(5);
    its = its_of(1000 * SEC, 0);
    CHECK(timerfd_settime(fd, 0, &its, &cur) == 0 && ns_of(cur.it_interval) == 2 * MS && !readable(fd, 0));
    its = its_of(0, 0);
    CHECK(timerfd_settime(fd, 0, &its, NULL) == 0 && timerfd_gettime(fd, &cur) == 0 && ns_of(cur.it_value) == 0);
    close(fd);

    fd = timerfd_create(CLOCK_REALTIME, 0);
    its = (struct itimerspec){.it_value = ts_of(now_ns(CLOCK_REALTIME) + 5 * MS)};
    CHECK(timerfd_settime(fd, TFD_TIMER_ABSTIME, &its, NULL) == 0);
    CHECK(read(fd, &n, sizeof(n)) == sizeof(n) && n == 1 && now_ns(CLOCK_REALTIME) >= ns_of(its.it_value));
    close(fd);

    FAILS(timerfd_create(CLOCK_PROCESS_CPUTIME_ID, 0), EINVAL);
    FAILS(timerfd_create(CLOCK_MONOTONIC, 1), EINVAL);
    FAILS(timerfd_gettime(-1, &cur), EBADF);
    FAILS(timerfd_gettime(1, &cur), EINVAL);
    return 0;
}

static int t_signalfd(void)
{
    int rt = SIGRTMIN + 4;
    sigset_t set = set_of(SIGUSR1, rt);
    struct signalfd_siginfo si[4];
    CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    int fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && !readable(fd, 0));
    FAILS(read(fd, si, sizeof(si)), EAGAIN);
    FAILS(read(fd, si, sizeof(si[0]) - 1), EINVAL);
    CHECK(queue(rt, 1) == 0 && queue(rt, 2) == 0 && kill(getpid(), SIGUSR1) == 0 && readable(fd, 0));
    CHECK(read(fd, si, sizeof(si)) == 3 * sizeof(si[0]));
    CHECK(si[0].ssi_signo == SIGUSR1 && si[0].ssi_code == SI_USER && si[0].ssi_pid == (uint32_t)getpid());
    CHECK(si[1].ssi_signo == (uint32_t)rt && si[1].ssi_code == SI_QUEUE && si[1].ssi_int == 1 && si[2].ssi_int == 2);
    CHECK(!readable(fd, 0));

    // Timers and children, which wake a poll()
    timer_t t = make_timer(CLOCK_MONOTONIC, SIGEV_SIGNAL, rt, 5);
    struct itimerspec its = its_of(5 * MS, 0);
    CHECK(timer_settime(t, 0, &its, NULL) == 0 && readable(fd, 10000));
    CHECK(read(fd, si, sizeof(si)) == sizeof(si[0]) && si[0].ssi_code == SI_TIMER && si[0].ssi_int == 5);
    CHECK(si[0].ssi_tid == (uint32_t)(intptr_t)t && timer_delete(t) == 0);
    set = set_of(SIGCHLD, 0);
    CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0 && signalfd(fd, &set, 0) == fd);
    pid_t pid = fork();
    if (pid == 0) {
        sleep_ms(10);
        _exit(0);
    }
    CHECK(readable(fd, 10000) && read(fd, si, sizeof(si)) == sizeof(si[0]));
    CHECK(si[0].ssi_signo == SIGCHLD && si[0].ssi_pid == (uint32_t)pid && si[0].ssi_code == CLD_EXITED);
    CHECK(child_ok(pid));
    close(fd);

    // Blocking read
    set = set_of(rt, 0);
    fd = signalfd(-1, &set, 0);
    pid = fork();
    if (pid == 0) {
        sleep_ms(20);
        _exit(sigqueue(getppid(), rt, (union sigval){.sival_int = 8}) != 0);
    }
    CHECK(read(fd, si, sizeof(si)) == sizeof(si[0]) && si[0].ssi_int == 8 && si[0].ssi_pid == (uint32_t)pid);
    CHECK(child_ok(pid));
    close(fd);
    FAILS(signalfd(1, &set, 0), EINVAL);
    FAILS(signalfd(99, &set, 0), EBADF);
    FAILS(signalfd(-1, &set, 1), EINVAL);
    return 0;
}

// ===== Phase 15 =====

#define CLOCK_PROCESS_USER ((clockid_t)(~0u << 3 | 1)) // User time of the caller's process (Linux)

static volatile int fired;
static volatile int64_t fired_at;
static clockid_t fired_clock;

static void on_fire(int sig)
{
    (void)sig;
    if (!fired) fired_at = now_ns(fired_clock);
    fired = 1;
}

static int64_t median5(int64_t v[5])
{
    for (int a = 0; a < 5; a++)
        for (int b = a + 1; b < 5; b++)
            if (v[b] < v[a]) { int64_t x = v[a]; v[a] = v[b]; v[b] = x; }
    return v[2];
}

// How late a 3 ms sleep on the real-time clock ends. Under QEMU this is mostly the host's timer
// slack (macOS can defer timers by most of a millisecond), which every timer interrupt shares.
static int64_t sleep_slack(void)
{
    int64_t lates[5];
    for (int i = 0; i < 5; i++) {
        int64_t start = now_ns(CLOCK_MONOTONIC);
        clock_nanosleep(CLOCK_MONOTONIC, 0, &(struct timespec){0, 3 * MS}, NULL);
        lates[i] = now_ns(CLOCK_MONOTONIC) - start - 3 * MS;
    }
    return median5(lates);
}

// CPU-time timers expire within a millisecond of when a real-time timer would, even in user-mode
// loops.
static int t_cpu_precision(void)
{
    int64_t slack = sleep_slack();
    volatile unsigned long spin = 0;
    for (int kind = 0; kind < 3; kind++) {
        int64_t lates[5];
        for (int round = 0; round < 6; round++) { // Round 0 pages the handler in
            fired = 0;
            fired_clock = kind == 1 ? CLOCK_PROCESS_USER : CLOCK_PROCESS_CPUTIME_ID;
            int sig = kind == 0 ? SIGUSR1 : kind == 1 ? SIGVTALRM : SIGPROF;
            CHECK(signal(sig, on_fire) != SIG_ERR);
            int64_t start = now_ns(fired_clock);
            timer_t t = (timer_t)-1L;
            if (kind == 0) {
                struct itimerspec its = its_of(3 * MS, 0);
                t = make_timer(CLOCK_PROCESS_CPUTIME_ID, SIGEV_SIGNAL, SIGUSR1, 0);
                CHECK(t != (timer_t)-1L && timer_settime(t, 0, &its, NULL) == 0);
            } else {
                struct itimerval tv = {.it_value = {0, 3000}};
                CHECK(setitimer(kind == 1 ? ITIMER_VIRTUAL : ITIMER_PROF, &tv, NULL) == 0);
            }
            while (!fired) spin++;
            int64_t late = fired_at - start - 3 * MS;
            CHECK(late >= 0);
            if (round > 0) lates[round - 1] = late;
            if (kind == 0) timer_delete(t);
        }
        // The median, since a busy host can delay any single expiry
        int64_t late = median5(lates);
        if (late >= slack + 1 * MS) {
            printf("  kind %d: %lld us late, sleeps %lld us\n", kind, (long long)(late / 1000), (long long)(slack / 1000));
            return 1;
        }
    }
    return 0;
}

static void *spin_thread(void *arg)
{
    volatile int *stop = arg;
    while (!*stop) {
    }
    return NULL;
}

// clock_nanosleep() on the CPU clock of the process wakes once other threads have used the time.
static int t_cpu_sleep(void)
{
    volatile int stop = 0;
    pthread_t t;
    CHECK(pthread_create(&t, NULL, spin_thread, (void *)&stop) == 0);
    int64_t start = now_ns(CLOCK_PROCESS_CPUTIME_ID);
    struct timespec req = ts_of(30 * MS);
    CHECK(clock_nanosleep(CLOCK_PROCESS_CPUTIME_ID, 0, &req, NULL) == 0);
    int64_t used = now_ns(CLOCK_PROCESS_CPUTIME_ID) - start;
    req = ts_of(now_ns(CLOCK_PROCESS_CPUTIME_ID) + 20 * MS);
    CHECK(clock_nanosleep(CLOCK_PROCESS_CPUTIME_ID, TIMER_ABSTIME, &req, NULL) == 0);
    CHECK(now_ns(CLOCK_PROCESS_CPUTIME_ID) >= ns_of(req));
    stop = 1;
    CHECK(pthread_join(t, NULL) == 0);
    CHECK(used >= 30 * MS && used < 60 * MS);
    CHECK(clock_nanosleep(CLOCK_THREAD_CPUTIME_ID, 0, &req, NULL) == EINVAL);
    return 0;
}

// Setting the wall clock cancels timerfds armed with TFD_TIMER_CANCEL_ON_SET, moves absolute
// wall-clock futex waits, and the extra clock IDs can be read.
static int t_clock_set(void)
{
    int64_t offset = now_ns(CLOCK_REALTIME) - now_ns(CLOCK_MONOTONIC);
    int fd = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK), plain = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK);
    struct itimerspec its = {.it_value = ts_of(now_ns(CLOCK_REALTIME) + 1000 * SEC)};
    CHECK(timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, NULL) == 0);
    CHECK(timerfd_settime(plain, TFD_TIMER_ABSTIME, &its, NULL) == 0);
    CHECK(!readable(fd, 0));

    static uint32_t word;
    struct timespec until = ts_of(now_ns(CLOCK_REALTIME) + 100 * SEC);
    pid_t pid = fork();
    if (pid == 0) {
        long r = syscall(SYS_futex, &word, 9 /* FUTEX_WAIT_BITSET */ | 256 /* FUTEX_CLOCK_REALTIME */, 0, &until, NULL, ~0u);
        _exit(r == -1 && errno == ETIMEDOUT ? 0 : 1);
    }
    sleep_ms(50);
    struct timespec ts = ts_of(now_ns(CLOCK_REALTIME) + 200 * SEC);
    CHECK(clock_settime(CLOCK_REALTIME, &ts) == 0);
    int status = -1;
    int64_t t0 = now_ns(CLOCK_MONOTONIC);
    CHECK(waitpid(pid, &status, 0) == pid);
    int64_t waited = now_ns(CLOCK_MONOTONIC) - t0;
    uint64_t n;
    int ok = readable(fd, 1000) && read(fd, &n, sizeof(n)) == -1 && errno == ECANCELED;
    ok = ok && read(fd, &n, sizeof(n)) == -1 && errno == EAGAIN && !readable(plain, 0);
    ts = ts_of(now_ns(CLOCK_MONOTONIC) + offset);
    CHECK(clock_settime(CLOCK_REALTIME, &ts) == 0);
    CHECK(ok && WIFEXITED(status) && WEXITSTATUS(status) == 0 && waited < 5 * SEC);
    CHECK(timerfd_settime(fd, TFD_TIMER_CANCEL_ON_SET, &its, NULL) == 0); // Ignored without ABSTIME
    close(fd);
    close(plain);

    int64_t rt = now_ns(CLOCK_REALTIME);
    CHECK(llabs(now_ns(CLOCK_TAI) - rt) < SEC && llabs(now_ns(CLOCK_REALTIME_ALARM) - rt) < SEC);
    CHECK(llabs(now_ns(CLOCK_BOOTTIME_ALARM) - now_ns(CLOCK_MONOTONIC)) < SEC);
    fd = timerfd_create(CLOCK_BOOTTIME_ALARM, 0);
    CHECK(fd >= 0);
    close(fd);
    return 0;
}

// Ignoring a signal discards its pending instances, queued real-time signals included.
static int t_ignore(void)
{
    sigset_t set = set_of(SIGUSR2, SIGRTMIN), pending;
    CHECK(sigprocmask(SIG_BLOCK, &set, NULL) == 0);
    CHECK(raise(SIGUSR2) == 0 && sigqueue(getpid(), SIGRTMIN, (union sigval){1}) == 0 &&
          sigqueue(getpid(), SIGRTMIN, (union sigval){2}) == 0);
    CHECK(sigpending(&pending) == 0 && sigismember(&pending, SIGUSR2) && sigismember(&pending, SIGRTMIN));
    CHECK(signal(SIGUSR2, SIG_IGN) != SIG_ERR && signal(SIGRTMIN, SIG_IGN) != SIG_ERR);
    CHECK(sigpending(&pending) == 0 && !sigismember(&pending, SIGUSR2) && !sigismember(&pending, SIGRTMIN));
    // SIG_DFL for a signal whose default is to be ignored discards it too.
    CHECK(sigprocmask(SIG_BLOCK, &(sigset_t){0}, NULL) == 0);
    sigset_t w = set_of(SIGWINCH, 0);
    CHECK(sigprocmask(SIG_BLOCK, &w, NULL) == 0 && signal(SIGWINCH, on_fire) != SIG_ERR && raise(SIGWINCH) == 0);
    CHECK(sigpending(&pending) == 0 && sigismember(&pending, SIGWINCH));
    CHECK(signal(SIGWINCH, SIG_DFL) != SIG_ERR && sigpending(&pending) == 0 && !sigismember(&pending, SIGWINCH));
    return 0;
}

static const struct {
    const char *name;
    int (*run)(void);
} tests[] = {
    {"precision", t_precision}, {"clocks", t_clocks},       {"settime", t_settime},
    {"queue", t_queue},         {"timer", t_timer},         {"cpu-timers", t_cpu_timers},
    {"itimers", t_itimers},     {"threads", t_threads},     {"fork-exec", t_fork_exec},
    {"eventfd", t_eventfd},     {"timerfd", t_timerfd},     {"signalfd", t_signalfd},
    {"cpu-precision", t_cpu_precision}, {"cpu-sleep", t_cpu_sleep}, {"clock-set", t_clock_set},
    {"ignore", t_ignore},
};

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && strcmp(argv[1], "after-exec") == 0) {
        return after_exec();
    }
    int failed = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) {
            continue;
        }
        // Each test runs in its own process, so that masks, timers, and handlers do not leak.
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            exit(tests[i].run());
        }
        int ok = child_ok(pid);
        printf("  %-10s %s\n", tests[i].name, ok ? "ok" : "FAILED");
        failed += !ok;
    }
    printf("[TEST] timer_test: %s\n", failed ? "FAIL" : "PASS");
    return failed != 0;
}
