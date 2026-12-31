// FILE: user/apps/posix/getconf.c
// getconf: get configuration values (POSIX)
//
// usage: getconf [-v specification] system_var
//        getconf [-v specification] path_var pathname
// Prints the value of a sysconf() variable (ARG_MAX, _POSIX_JOB_CONTROL, POSIX2_C_BIND, ...), a
// confstr() string (PATH, POSIX_V7_LP64_OFF64_CFLAGS, ...), a <limits.h> constant (CHAR_BIT,
// _POSIX_PATH_MAX, ...), or, with a pathname, a pathconf() variable for that file (NAME_MAX,
// PIPE_BUF, ...). A name may also be written with its _SC_, _CS_, or _PC_ prefix. A variable
// that has no limit prints "undefined". -v names the programming environment the values are
// for; vOS has one, POSIX_V7_LP64_OFF64 (also accepted as POSIX_V8_LP64_OFF64).

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct name {
    const char *name;
    int id;
    const char *suffix; // the name after _SC_, _CS_, or _PC_
};

static const struct name sysconf_names[] = {
#ifdef _SC_ARG_MAX
    {"ARG_MAX", _SC_ARG_MAX, "ARG_MAX"},
#endif
#ifdef _SC_CHILD_MAX
    {"CHILD_MAX", _SC_CHILD_MAX, "CHILD_MAX"},
#endif
#ifdef _SC_CLK_TCK
    {"CLK_TCK", _SC_CLK_TCK, "CLK_TCK"},
#endif
#ifdef _SC_NGROUPS_MAX
    {"NGROUPS_MAX", _SC_NGROUPS_MAX, "NGROUPS_MAX"},
#endif
#ifdef _SC_OPEN_MAX
    {"OPEN_MAX", _SC_OPEN_MAX, "OPEN_MAX"},
#endif
#ifdef _SC_STREAM_MAX
    {"STREAM_MAX", _SC_STREAM_MAX, "STREAM_MAX"},
#endif
#ifdef _SC_TZNAME_MAX
    {"TZNAME_MAX", _SC_TZNAME_MAX, "TZNAME_MAX"},
#endif
#ifdef _SC_PAGESIZE
    {"PAGESIZE", _SC_PAGESIZE, "PAGESIZE"},
#endif
#ifdef _SC_PAGE_SIZE
    {"PAGE_SIZE", _SC_PAGE_SIZE, "PAGE_SIZE"},
#endif
#ifdef _SC_BC_BASE_MAX
    {"BC_BASE_MAX", _SC_BC_BASE_MAX, "BC_BASE_MAX"},
#endif
#ifdef _SC_BC_DIM_MAX
    {"BC_DIM_MAX", _SC_BC_DIM_MAX, "BC_DIM_MAX"},
#endif
#ifdef _SC_BC_SCALE_MAX
    {"BC_SCALE_MAX", _SC_BC_SCALE_MAX, "BC_SCALE_MAX"},
#endif
#ifdef _SC_BC_STRING_MAX
    {"BC_STRING_MAX", _SC_BC_STRING_MAX, "BC_STRING_MAX"},
#endif
#ifdef _SC_COLL_WEIGHTS_MAX
    {"COLL_WEIGHTS_MAX", _SC_COLL_WEIGHTS_MAX, "COLL_WEIGHTS_MAX"},
#endif
#ifdef _SC_EXPR_NEST_MAX
    {"EXPR_NEST_MAX", _SC_EXPR_NEST_MAX, "EXPR_NEST_MAX"},
#endif
#ifdef _SC_LINE_MAX
    {"LINE_MAX", _SC_LINE_MAX, "LINE_MAX"},
#endif
#ifdef _SC_RE_DUP_MAX
    {"RE_DUP_MAX", _SC_RE_DUP_MAX, "RE_DUP_MAX"},
#endif
#ifdef _SC_AIO_LISTIO_MAX
    {"AIO_LISTIO_MAX", _SC_AIO_LISTIO_MAX, "AIO_LISTIO_MAX"},
#endif
#ifdef _SC_AIO_MAX
    {"AIO_MAX", _SC_AIO_MAX, "AIO_MAX"},
#endif
#ifdef _SC_AIO_PRIO_DELTA_MAX
    {"AIO_PRIO_DELTA_MAX", _SC_AIO_PRIO_DELTA_MAX, "AIO_PRIO_DELTA_MAX"},
#endif
#ifdef _SC_DELAYTIMER_MAX
    {"DELAYTIMER_MAX", _SC_DELAYTIMER_MAX, "DELAYTIMER_MAX"},
#endif
#ifdef _SC_HOST_NAME_MAX
    {"HOST_NAME_MAX", _SC_HOST_NAME_MAX, "HOST_NAME_MAX"},
#endif
#ifdef _SC_IOV_MAX
    {"IOV_MAX", _SC_IOV_MAX, "IOV_MAX"},
#endif
#ifdef _SC_LOGIN_NAME_MAX
    {"LOGIN_NAME_MAX", _SC_LOGIN_NAME_MAX, "LOGIN_NAME_MAX"},
#endif
#ifdef _SC_MQ_OPEN_MAX
    {"MQ_OPEN_MAX", _SC_MQ_OPEN_MAX, "MQ_OPEN_MAX"},
#endif
#ifdef _SC_MQ_PRIO_MAX
    {"MQ_PRIO_MAX", _SC_MQ_PRIO_MAX, "MQ_PRIO_MAX"},
#endif
#ifdef _SC_RTSIG_MAX
    {"RTSIG_MAX", _SC_RTSIG_MAX, "RTSIG_MAX"},
#endif
#ifdef _SC_SEM_NSEMS_MAX
    {"SEM_NSEMS_MAX", _SC_SEM_NSEMS_MAX, "SEM_NSEMS_MAX"},
#endif
#ifdef _SC_SEM_VALUE_MAX
    {"SEM_VALUE_MAX", _SC_SEM_VALUE_MAX, "SEM_VALUE_MAX"},
#endif
#ifdef _SC_SIGQUEUE_MAX
    {"SIGQUEUE_MAX", _SC_SIGQUEUE_MAX, "SIGQUEUE_MAX"},
#endif
#ifdef _SC_SYMLOOP_MAX
    {"SYMLOOP_MAX", _SC_SYMLOOP_MAX, "SYMLOOP_MAX"},
#endif
#ifdef _SC_TIMER_MAX
    {"TIMER_MAX", _SC_TIMER_MAX, "TIMER_MAX"},
#endif
#ifdef _SC_TTY_NAME_MAX
    {"TTY_NAME_MAX", _SC_TTY_NAME_MAX, "TTY_NAME_MAX"},
#endif
#ifdef _SC_ATEXIT_MAX
    {"ATEXIT_MAX", _SC_ATEXIT_MAX, "ATEXIT_MAX"},
#endif
#ifdef _SC_NPROCESSORS_CONF
    {"NPROCESSORS_CONF", _SC_NPROCESSORS_CONF, "NPROCESSORS_CONF"},
#endif
#ifdef _SC_NPROCESSORS_ONLN
    {"NPROCESSORS_ONLN", _SC_NPROCESSORS_ONLN, "NPROCESSORS_ONLN"},
#endif
#ifdef _SC_PHYS_PAGES
    {"PHYS_PAGES", _SC_PHYS_PAGES, "PHYS_PAGES"},
#endif
#ifdef _SC_AVPHYS_PAGES
    {"AVPHYS_PAGES", _SC_AVPHYS_PAGES, "AVPHYS_PAGES"},
#endif
#ifdef _SC_GETPW_R_SIZE_MAX
    {"GETPW_R_SIZE_MAX", _SC_GETPW_R_SIZE_MAX, "GETPW_R_SIZE_MAX"},
#endif
#ifdef _SC_GETGR_R_SIZE_MAX
    {"GETGR_R_SIZE_MAX", _SC_GETGR_R_SIZE_MAX, "GETGR_R_SIZE_MAX"},
#endif
#ifdef _SC_THREAD_DESTRUCTOR_ITERATIONS
    {"PTHREAD_DESTRUCTOR_ITERATIONS", _SC_THREAD_DESTRUCTOR_ITERATIONS, "THREAD_DESTRUCTOR_ITERATIONS"},
#endif
#ifdef _SC_THREAD_KEYS_MAX
    {"PTHREAD_KEYS_MAX", _SC_THREAD_KEYS_MAX, "THREAD_KEYS_MAX"},
#endif
#ifdef _SC_THREAD_STACK_MIN
    {"PTHREAD_STACK_MIN", _SC_THREAD_STACK_MIN, "THREAD_STACK_MIN"},
#endif
#ifdef _SC_THREAD_THREADS_MAX
    {"PTHREAD_THREADS_MAX", _SC_THREAD_THREADS_MAX, "THREAD_THREADS_MAX"},
#endif
#ifdef _SC_JOB_CONTROL
    {"_POSIX_JOB_CONTROL", _SC_JOB_CONTROL, "JOB_CONTROL"},
#endif
#ifdef _SC_SAVED_IDS
    {"_POSIX_SAVED_IDS", _SC_SAVED_IDS, "SAVED_IDS"},
#endif
#ifdef _SC_VERSION
    {"_POSIX_VERSION", _SC_VERSION, "VERSION"},
#endif
#ifdef _SC_ADVISORY_INFO
    {"_POSIX_ADVISORY_INFO", _SC_ADVISORY_INFO, "ADVISORY_INFO"},
#endif
#ifdef _SC_BARRIERS
    {"_POSIX_BARRIERS", _SC_BARRIERS, "BARRIERS"},
#endif
#ifdef _SC_ASYNCHRONOUS_IO
    {"_POSIX_ASYNCHRONOUS_IO", _SC_ASYNCHRONOUS_IO, "ASYNCHRONOUS_IO"},
#endif
#ifdef _SC_CLOCK_SELECTION
    {"_POSIX_CLOCK_SELECTION", _SC_CLOCK_SELECTION, "CLOCK_SELECTION"},
#endif
#ifdef _SC_CPUTIME
    {"_POSIX_CPUTIME", _SC_CPUTIME, "CPUTIME"},
#endif
#ifdef _SC_FSYNC
    {"_POSIX_FSYNC", _SC_FSYNC, "FSYNC"},
#endif
#ifdef _SC_IPV6
    {"_POSIX_IPV6", _SC_IPV6, "IPV6"},
#endif
#ifdef _SC_MAPPED_FILES
    {"_POSIX_MAPPED_FILES", _SC_MAPPED_FILES, "MAPPED_FILES"},
#endif
#ifdef _SC_MEMLOCK
    {"_POSIX_MEMLOCK", _SC_MEMLOCK, "MEMLOCK"},
#endif
#ifdef _SC_MEMLOCK_RANGE
    {"_POSIX_MEMLOCK_RANGE", _SC_MEMLOCK_RANGE, "MEMLOCK_RANGE"},
#endif
#ifdef _SC_MEMORY_PROTECTION
    {"_POSIX_MEMORY_PROTECTION", _SC_MEMORY_PROTECTION, "MEMORY_PROTECTION"},
#endif
#ifdef _SC_MESSAGE_PASSING
    {"_POSIX_MESSAGE_PASSING", _SC_MESSAGE_PASSING, "MESSAGE_PASSING"},
#endif
#ifdef _SC_MONOTONIC_CLOCK
    {"_POSIX_MONOTONIC_CLOCK", _SC_MONOTONIC_CLOCK, "MONOTONIC_CLOCK"},
#endif
#ifdef _SC_PRIORITIZED_IO
    {"_POSIX_PRIORITIZED_IO", _SC_PRIORITIZED_IO, "PRIORITIZED_IO"},
#endif
#ifdef _SC_PRIORITY_SCHEDULING
    {"_POSIX_PRIORITY_SCHEDULING", _SC_PRIORITY_SCHEDULING, "PRIORITY_SCHEDULING"},
#endif
#ifdef _SC_RAW_SOCKETS
    {"_POSIX_RAW_SOCKETS", _SC_RAW_SOCKETS, "RAW_SOCKETS"},
#endif
#ifdef _SC_READER_WRITER_LOCKS
    {"_POSIX_READER_WRITER_LOCKS", _SC_READER_WRITER_LOCKS, "READER_WRITER_LOCKS"},
#endif
#ifdef _SC_REALTIME_SIGNALS
    {"_POSIX_REALTIME_SIGNALS", _SC_REALTIME_SIGNALS, "REALTIME_SIGNALS"},
#endif
#ifdef _SC_REGEXP
    {"_POSIX_REGEXP", _SC_REGEXP, "REGEXP"},
#endif
#ifdef _SC_SEMAPHORES
    {"_POSIX_SEMAPHORES", _SC_SEMAPHORES, "SEMAPHORES"},
#endif
#ifdef _SC_SHARED_MEMORY_OBJECTS
    {"_POSIX_SHARED_MEMORY_OBJECTS", _SC_SHARED_MEMORY_OBJECTS, "SHARED_MEMORY_OBJECTS"},
#endif
#ifdef _SC_SHELL
    {"_POSIX_SHELL", _SC_SHELL, "SHELL"},
#endif
#ifdef _SC_SPAWN
    {"_POSIX_SPAWN", _SC_SPAWN, "SPAWN"},
#endif
#ifdef _SC_SPIN_LOCKS
    {"_POSIX_SPIN_LOCKS", _SC_SPIN_LOCKS, "SPIN_LOCKS"},
#endif
#ifdef _SC_SPORADIC_SERVER
    {"_POSIX_SPORADIC_SERVER", _SC_SPORADIC_SERVER, "SPORADIC_SERVER"},
#endif
#ifdef _SC_SYNCHRONIZED_IO
    {"_POSIX_SYNCHRONIZED_IO", _SC_SYNCHRONIZED_IO, "SYNCHRONIZED_IO"},
#endif
#ifdef _SC_THREAD_ATTR_STACKADDR
    {"_POSIX_THREAD_ATTR_STACKADDR", _SC_THREAD_ATTR_STACKADDR, "THREAD_ATTR_STACKADDR"},
#endif
#ifdef _SC_THREAD_ATTR_STACKSIZE
    {"_POSIX_THREAD_ATTR_STACKSIZE", _SC_THREAD_ATTR_STACKSIZE, "THREAD_ATTR_STACKSIZE"},
#endif
#ifdef _SC_THREAD_CPUTIME
    {"_POSIX_THREAD_CPUTIME", _SC_THREAD_CPUTIME, "THREAD_CPUTIME"},
#endif
#ifdef _SC_THREAD_PRIO_INHERIT
    {"_POSIX_THREAD_PRIO_INHERIT", _SC_THREAD_PRIO_INHERIT, "THREAD_PRIO_INHERIT"},
#endif
#ifdef _SC_THREAD_PRIO_PROTECT
    {"_POSIX_THREAD_PRIO_PROTECT", _SC_THREAD_PRIO_PROTECT, "THREAD_PRIO_PROTECT"},
#endif
#ifdef _SC_THREAD_PRIORITY_SCHEDULING
    {"_POSIX_THREAD_PRIORITY_SCHEDULING", _SC_THREAD_PRIORITY_SCHEDULING, "THREAD_PRIORITY_SCHEDULING"},
#endif
#ifdef _SC_THREAD_PROCESS_SHARED
    {"_POSIX_THREAD_PROCESS_SHARED", _SC_THREAD_PROCESS_SHARED, "THREAD_PROCESS_SHARED"},
#endif
#ifdef _SC_THREAD_ROBUST_PRIO_INHERIT
    {"_POSIX_THREAD_ROBUST_PRIO_INHERIT", _SC_THREAD_ROBUST_PRIO_INHERIT, "THREAD_ROBUST_PRIO_INHERIT"},
#endif
#ifdef _SC_THREAD_ROBUST_PRIO_PROTECT
    {"_POSIX_THREAD_ROBUST_PRIO_PROTECT", _SC_THREAD_ROBUST_PRIO_PROTECT, "THREAD_ROBUST_PRIO_PROTECT"},
#endif
#ifdef _SC_THREAD_SAFE_FUNCTIONS
    {"_POSIX_THREAD_SAFE_FUNCTIONS", _SC_THREAD_SAFE_FUNCTIONS, "THREAD_SAFE_FUNCTIONS"},
#endif
#ifdef _SC_THREAD_SPORADIC_SERVER
    {"_POSIX_THREAD_SPORADIC_SERVER", _SC_THREAD_SPORADIC_SERVER, "THREAD_SPORADIC_SERVER"},
#endif
#ifdef _SC_THREADS
    {"_POSIX_THREADS", _SC_THREADS, "THREADS"},
#endif
#ifdef _SC_TIMEOUTS
    {"_POSIX_TIMEOUTS", _SC_TIMEOUTS, "TIMEOUTS"},
#endif
#ifdef _SC_TIMERS
    {"_POSIX_TIMERS", _SC_TIMERS, "TIMERS"},
#endif
#ifdef _SC_TRACE
    {"_POSIX_TRACE", _SC_TRACE, "TRACE"},
#endif
#ifdef _SC_TYPED_MEMORY_OBJECTS
    {"_POSIX_TYPED_MEMORY_OBJECTS", _SC_TYPED_MEMORY_OBJECTS, "TYPED_MEMORY_OBJECTS"},
#endif
#ifdef _SC_2_VERSION
    {"POSIX2_VERSION", _SC_2_VERSION, "2_VERSION"},
#endif
#ifdef _SC_2_C_BIND
    {"POSIX2_C_BIND", _SC_2_C_BIND, "2_C_BIND"},
#endif
#ifdef _SC_2_C_DEV
    {"POSIX2_C_DEV", _SC_2_C_DEV, "2_C_DEV"},
#endif
#ifdef _SC_2_FORT_DEV
    {"POSIX2_FORT_DEV", _SC_2_FORT_DEV, "2_FORT_DEV"},
#endif
#ifdef _SC_2_FORT_RUN
    {"POSIX2_FORT_RUN", _SC_2_FORT_RUN, "2_FORT_RUN"},
#endif
#ifdef _SC_2_SW_DEV
    {"POSIX2_SW_DEV", _SC_2_SW_DEV, "2_SW_DEV"},
#endif
#ifdef _SC_2_LOCALEDEF
    {"POSIX2_LOCALEDEF", _SC_2_LOCALEDEF, "2_LOCALEDEF"},
#endif
#ifdef _SC_2_UPE
    {"POSIX2_UPE", _SC_2_UPE, "2_UPE"},
#endif
#ifdef _SC_2_CHAR_TERM
    {"POSIX2_CHAR_TERM", _SC_2_CHAR_TERM, "2_CHAR_TERM"},
#endif
#ifdef _SC_XOPEN_CRYPT
    {"_XOPEN_CRYPT", _SC_XOPEN_CRYPT, "XOPEN_CRYPT"},
#endif
#ifdef _SC_XOPEN_ENH_I18N
    {"_XOPEN_ENH_I18N", _SC_XOPEN_ENH_I18N, "XOPEN_ENH_I18N"},
#endif
#ifdef _SC_XOPEN_REALTIME
    {"_XOPEN_REALTIME", _SC_XOPEN_REALTIME, "XOPEN_REALTIME"},
#endif
#ifdef _SC_XOPEN_REALTIME_THREADS
    {"_XOPEN_REALTIME_THREADS", _SC_XOPEN_REALTIME_THREADS, "XOPEN_REALTIME_THREADS"},
#endif
#ifdef _SC_XOPEN_SHM
    {"_XOPEN_SHM", _SC_XOPEN_SHM, "XOPEN_SHM"},
#endif
#ifdef _SC_XOPEN_UNIX
    {"_XOPEN_UNIX", _SC_XOPEN_UNIX, "XOPEN_UNIX"},
#endif
#ifdef _SC_XOPEN_VERSION
    {"_XOPEN_VERSION", _SC_XOPEN_VERSION, "XOPEN_VERSION"},
#endif
#ifdef _SC_V7_ILP32_OFF32
    {"_POSIX_V7_ILP32_OFF32", _SC_V7_ILP32_OFF32, "V7_ILP32_OFF32"},
#endif
#ifdef _SC_V7_ILP32_OFFBIG
    {"_POSIX_V7_ILP32_OFFBIG", _SC_V7_ILP32_OFFBIG, "V7_ILP32_OFFBIG"},
#endif
#ifdef _SC_V7_LP64_OFF64
    {"_POSIX_V7_LP64_OFF64", _SC_V7_LP64_OFF64, "V7_LP64_OFF64"},
#endif
#ifdef _SC_V7_LPBIG_OFFBIG
    {"_POSIX_V7_LPBIG_OFFBIG", _SC_V7_LPBIG_OFFBIG, "V7_LPBIG_OFFBIG"},
#endif
    {NULL, 0, NULL},
};

static const struct name confstr_names[] = {
#ifdef _CS_PATH
    {"PATH", _CS_PATH, "PATH"},
#endif
#ifdef _CS_POSIX_V7_ILP32_OFF32_CFLAGS
    {"POSIX_V7_ILP32_OFF32_CFLAGS", _CS_POSIX_V7_ILP32_OFF32_CFLAGS, "POSIX_V7_ILP32_OFF32_CFLAGS"},
#endif
#ifdef _CS_POSIX_V7_ILP32_OFF32_LDFLAGS
    {"POSIX_V7_ILP32_OFF32_LDFLAGS", _CS_POSIX_V7_ILP32_OFF32_LDFLAGS, "POSIX_V7_ILP32_OFF32_LDFLAGS"},
#endif
#ifdef _CS_POSIX_V7_ILP32_OFF32_LIBS
    {"POSIX_V7_ILP32_OFF32_LIBS", _CS_POSIX_V7_ILP32_OFF32_LIBS, "POSIX_V7_ILP32_OFF32_LIBS"},
#endif
#ifdef _CS_POSIX_V7_ILP32_OFFBIG_CFLAGS
    {"POSIX_V7_ILP32_OFFBIG_CFLAGS", _CS_POSIX_V7_ILP32_OFFBIG_CFLAGS, "POSIX_V7_ILP32_OFFBIG_CFLAGS"},
#endif
#ifdef _CS_POSIX_V7_ILP32_OFFBIG_LDFLAGS
    {"POSIX_V7_ILP32_OFFBIG_LDFLAGS", _CS_POSIX_V7_ILP32_OFFBIG_LDFLAGS, "POSIX_V7_ILP32_OFFBIG_LDFLAGS"},
#endif
#ifdef _CS_POSIX_V7_ILP32_OFFBIG_LIBS
    {"POSIX_V7_ILP32_OFFBIG_LIBS", _CS_POSIX_V7_ILP32_OFFBIG_LIBS, "POSIX_V7_ILP32_OFFBIG_LIBS"},
#endif
#ifdef _CS_POSIX_V7_LP64_OFF64_CFLAGS
    {"POSIX_V7_LP64_OFF64_CFLAGS", _CS_POSIX_V7_LP64_OFF64_CFLAGS, "POSIX_V7_LP64_OFF64_CFLAGS"},
#endif
#ifdef _CS_POSIX_V7_LP64_OFF64_LDFLAGS
    {"POSIX_V7_LP64_OFF64_LDFLAGS", _CS_POSIX_V7_LP64_OFF64_LDFLAGS, "POSIX_V7_LP64_OFF64_LDFLAGS"},
#endif
#ifdef _CS_POSIX_V7_LP64_OFF64_LIBS
    {"POSIX_V7_LP64_OFF64_LIBS", _CS_POSIX_V7_LP64_OFF64_LIBS, "POSIX_V7_LP64_OFF64_LIBS"},
#endif
#ifdef _CS_POSIX_V7_LPBIG_OFFBIG_CFLAGS
    {"POSIX_V7_LPBIG_OFFBIG_CFLAGS", _CS_POSIX_V7_LPBIG_OFFBIG_CFLAGS, "POSIX_V7_LPBIG_OFFBIG_CFLAGS"},
#endif
#ifdef _CS_POSIX_V7_LPBIG_OFFBIG_LDFLAGS
    {"POSIX_V7_LPBIG_OFFBIG_LDFLAGS", _CS_POSIX_V7_LPBIG_OFFBIG_LDFLAGS, "POSIX_V7_LPBIG_OFFBIG_LDFLAGS"},
#endif
#ifdef _CS_POSIX_V7_LPBIG_OFFBIG_LIBS
    {"POSIX_V7_LPBIG_OFFBIG_LIBS", _CS_POSIX_V7_LPBIG_OFFBIG_LIBS, "POSIX_V7_LPBIG_OFFBIG_LIBS"},
#endif
#ifdef _CS_POSIX_V7_WIDTH_RESTRICTED_ENVS
    {"POSIX_V7_WIDTH_RESTRICTED_ENVS", _CS_POSIX_V7_WIDTH_RESTRICTED_ENVS, "POSIX_V7_WIDTH_RESTRICTED_ENVS"},
#endif
#ifdef _CS_POSIX_V7_THREADS_CFLAGS
    {"POSIX_V7_THREADS_CFLAGS", _CS_POSIX_V7_THREADS_CFLAGS, "POSIX_V7_THREADS_CFLAGS"},
#endif
#ifdef _CS_POSIX_V7_THREADS_LDFLAGS
    {"POSIX_V7_THREADS_LDFLAGS", _CS_POSIX_V7_THREADS_LDFLAGS, "POSIX_V7_THREADS_LDFLAGS"},
#endif
#ifdef _CS_V7_ENV
    {"V7_ENV", _CS_V7_ENV, "V7_ENV"},
#endif
    {NULL, 0, NULL},
};

static const struct name pathconf_names[] = {
#ifdef _PC_FILESIZEBITS
    {"FILESIZEBITS", _PC_FILESIZEBITS, "FILESIZEBITS"},
#endif
#ifdef _PC_LINK_MAX
    {"LINK_MAX", _PC_LINK_MAX, "LINK_MAX"},
#endif
#ifdef _PC_MAX_CANON
    {"MAX_CANON", _PC_MAX_CANON, "MAX_CANON"},
#endif
#ifdef _PC_MAX_INPUT
    {"MAX_INPUT", _PC_MAX_INPUT, "MAX_INPUT"},
#endif
#ifdef _PC_NAME_MAX
    {"NAME_MAX", _PC_NAME_MAX, "NAME_MAX"},
#endif
#ifdef _PC_PATH_MAX
    {"PATH_MAX", _PC_PATH_MAX, "PATH_MAX"},
#endif
#ifdef _PC_PIPE_BUF
    {"PIPE_BUF", _PC_PIPE_BUF, "PIPE_BUF"},
#endif
#ifdef _PC_2_SYMLINKS
    {"POSIX2_SYMLINKS", _PC_2_SYMLINKS, "2_SYMLINKS"},
#endif
#ifdef _PC_ALLOC_SIZE_MIN
    {"POSIX_ALLOC_SIZE_MIN", _PC_ALLOC_SIZE_MIN, "ALLOC_SIZE_MIN"},
#endif
#ifdef _PC_REC_INCR_XFER_SIZE
    {"POSIX_REC_INCR_XFER_SIZE", _PC_REC_INCR_XFER_SIZE, "REC_INCR_XFER_SIZE"},
#endif
#ifdef _PC_REC_MAX_XFER_SIZE
    {"POSIX_REC_MAX_XFER_SIZE", _PC_REC_MAX_XFER_SIZE, "REC_MAX_XFER_SIZE"},
#endif
#ifdef _PC_REC_MIN_XFER_SIZE
    {"POSIX_REC_MIN_XFER_SIZE", _PC_REC_MIN_XFER_SIZE, "REC_MIN_XFER_SIZE"},
#endif
#ifdef _PC_REC_XFER_ALIGN
    {"POSIX_REC_XFER_ALIGN", _PC_REC_XFER_ALIGN, "REC_XFER_ALIGN"},
#endif
#ifdef _PC_SYMLINK_MAX
    {"SYMLINK_MAX", _PC_SYMLINK_MAX, "SYMLINK_MAX"},
#endif
#ifdef _PC_CHOWN_RESTRICTED
    {"_POSIX_CHOWN_RESTRICTED", _PC_CHOWN_RESTRICTED, "CHOWN_RESTRICTED"},
#endif
#ifdef _PC_NO_TRUNC
    {"_POSIX_NO_TRUNC", _PC_NO_TRUNC, "NO_TRUNC"},
#endif
#ifdef _PC_VDISABLE
    {"_POSIX_VDISABLE", _PC_VDISABLE, "VDISABLE"},
#endif
#ifdef _PC_ASYNC_IO
    {"_POSIX_ASYNC_IO", _PC_ASYNC_IO, "ASYNC_IO"},
#endif
#ifdef _PC_PRIO_IO
    {"_POSIX_PRIO_IO", _PC_PRIO_IO, "PRIO_IO"},
#endif
#ifdef _PC_SYNC_IO
    {"_POSIX_SYNC_IO", _PC_SYNC_IO, "SYNC_IO"},
#endif
#ifdef _PC_TIMESTAMP_RESOLUTION
    {"_POSIX_TIMESTAMP_RESOLUTION", _PC_TIMESTAMP_RESOLUTION, "TIMESTAMP_RESOLUTION"},
#endif
    {NULL, 0, NULL},
};

static const struct constant {
    const char *name;
    int negative;
    unsigned long long value;
} constants[] = {
#ifdef _POSIX_AIO_LISTIO_MAX
    {"_POSIX_AIO_LISTIO_MAX", (_POSIX_AIO_LISTIO_MAX) < 0, (unsigned long long)(_POSIX_AIO_LISTIO_MAX)},
#endif
#ifdef _POSIX_AIO_MAX
    {"_POSIX_AIO_MAX", (_POSIX_AIO_MAX) < 0, (unsigned long long)(_POSIX_AIO_MAX)},
#endif
#ifdef _POSIX_ARG_MAX
    {"_POSIX_ARG_MAX", (_POSIX_ARG_MAX) < 0, (unsigned long long)(_POSIX_ARG_MAX)},
#endif
#ifdef _POSIX_CHILD_MAX
    {"_POSIX_CHILD_MAX", (_POSIX_CHILD_MAX) < 0, (unsigned long long)(_POSIX_CHILD_MAX)},
#endif
#ifdef _POSIX_DELAYTIMER_MAX
    {"_POSIX_DELAYTIMER_MAX", (_POSIX_DELAYTIMER_MAX) < 0, (unsigned long long)(_POSIX_DELAYTIMER_MAX)},
#endif
#ifdef _POSIX_HOST_NAME_MAX
    {"_POSIX_HOST_NAME_MAX", (_POSIX_HOST_NAME_MAX) < 0, (unsigned long long)(_POSIX_HOST_NAME_MAX)},
#endif
#ifdef _POSIX_LINK_MAX
    {"_POSIX_LINK_MAX", (_POSIX_LINK_MAX) < 0, (unsigned long long)(_POSIX_LINK_MAX)},
#endif
#ifdef _POSIX_LOGIN_NAME_MAX
    {"_POSIX_LOGIN_NAME_MAX", (_POSIX_LOGIN_NAME_MAX) < 0, (unsigned long long)(_POSIX_LOGIN_NAME_MAX)},
#endif
#ifdef _POSIX_MAX_CANON
    {"_POSIX_MAX_CANON", (_POSIX_MAX_CANON) < 0, (unsigned long long)(_POSIX_MAX_CANON)},
#endif
#ifdef _POSIX_MAX_INPUT
    {"_POSIX_MAX_INPUT", (_POSIX_MAX_INPUT) < 0, (unsigned long long)(_POSIX_MAX_INPUT)},
#endif
#ifdef _POSIX_MQ_OPEN_MAX
    {"_POSIX_MQ_OPEN_MAX", (_POSIX_MQ_OPEN_MAX) < 0, (unsigned long long)(_POSIX_MQ_OPEN_MAX)},
#endif
#ifdef _POSIX_MQ_PRIO_MAX
    {"_POSIX_MQ_PRIO_MAX", (_POSIX_MQ_PRIO_MAX) < 0, (unsigned long long)(_POSIX_MQ_PRIO_MAX)},
#endif
#ifdef _POSIX_NAME_MAX
    {"_POSIX_NAME_MAX", (_POSIX_NAME_MAX) < 0, (unsigned long long)(_POSIX_NAME_MAX)},
#endif
#ifdef _POSIX_NGROUPS_MAX
    {"_POSIX_NGROUPS_MAX", (_POSIX_NGROUPS_MAX) < 0, (unsigned long long)(_POSIX_NGROUPS_MAX)},
#endif
#ifdef _POSIX_OPEN_MAX
    {"_POSIX_OPEN_MAX", (_POSIX_OPEN_MAX) < 0, (unsigned long long)(_POSIX_OPEN_MAX)},
#endif
#ifdef _POSIX_PATH_MAX
    {"_POSIX_PATH_MAX", (_POSIX_PATH_MAX) < 0, (unsigned long long)(_POSIX_PATH_MAX)},
#endif
#ifdef _POSIX_PIPE_BUF
    {"_POSIX_PIPE_BUF", (_POSIX_PIPE_BUF) < 0, (unsigned long long)(_POSIX_PIPE_BUF)},
#endif
#ifdef _POSIX_RE_DUP_MAX
    {"_POSIX_RE_DUP_MAX", (_POSIX_RE_DUP_MAX) < 0, (unsigned long long)(_POSIX_RE_DUP_MAX)},
#endif
#ifdef _POSIX_RTSIG_MAX
    {"_POSIX_RTSIG_MAX", (_POSIX_RTSIG_MAX) < 0, (unsigned long long)(_POSIX_RTSIG_MAX)},
#endif
#ifdef _POSIX_SEM_NSEMS_MAX
    {"_POSIX_SEM_NSEMS_MAX", (_POSIX_SEM_NSEMS_MAX) < 0, (unsigned long long)(_POSIX_SEM_NSEMS_MAX)},
#endif
#ifdef _POSIX_SEM_VALUE_MAX
    {"_POSIX_SEM_VALUE_MAX", (_POSIX_SEM_VALUE_MAX) < 0, (unsigned long long)(_POSIX_SEM_VALUE_MAX)},
#endif
#ifdef _POSIX_SIGQUEUE_MAX
    {"_POSIX_SIGQUEUE_MAX", (_POSIX_SIGQUEUE_MAX) < 0, (unsigned long long)(_POSIX_SIGQUEUE_MAX)},
#endif
#ifdef _POSIX_SSIZE_MAX
    {"_POSIX_SSIZE_MAX", (_POSIX_SSIZE_MAX) < 0, (unsigned long long)(_POSIX_SSIZE_MAX)},
#endif
#ifdef _POSIX_STREAM_MAX
    {"_POSIX_STREAM_MAX", (_POSIX_STREAM_MAX) < 0, (unsigned long long)(_POSIX_STREAM_MAX)},
#endif
#ifdef _POSIX_SYMLINK_MAX
    {"_POSIX_SYMLINK_MAX", (_POSIX_SYMLINK_MAX) < 0, (unsigned long long)(_POSIX_SYMLINK_MAX)},
#endif
#ifdef _POSIX_SYMLOOP_MAX
    {"_POSIX_SYMLOOP_MAX", (_POSIX_SYMLOOP_MAX) < 0, (unsigned long long)(_POSIX_SYMLOOP_MAX)},
#endif
#ifdef _POSIX_THREAD_DESTRUCTOR_ITERATIONS
    {"_POSIX_THREAD_DESTRUCTOR_ITERATIONS", (_POSIX_THREAD_DESTRUCTOR_ITERATIONS) < 0, (unsigned long long)(_POSIX_THREAD_DESTRUCTOR_ITERATIONS)},
#endif
#ifdef _POSIX_THREAD_KEYS_MAX
    {"_POSIX_THREAD_KEYS_MAX", (_POSIX_THREAD_KEYS_MAX) < 0, (unsigned long long)(_POSIX_THREAD_KEYS_MAX)},
#endif
#ifdef _POSIX_THREAD_THREADS_MAX
    {"_POSIX_THREAD_THREADS_MAX", (_POSIX_THREAD_THREADS_MAX) < 0, (unsigned long long)(_POSIX_THREAD_THREADS_MAX)},
#endif
#ifdef _POSIX_TIMER_MAX
    {"_POSIX_TIMER_MAX", (_POSIX_TIMER_MAX) < 0, (unsigned long long)(_POSIX_TIMER_MAX)},
#endif
#ifdef _POSIX_TTY_NAME_MAX
    {"_POSIX_TTY_NAME_MAX", (_POSIX_TTY_NAME_MAX) < 0, (unsigned long long)(_POSIX_TTY_NAME_MAX)},
#endif
#ifdef _POSIX_TZNAME_MAX
    {"_POSIX_TZNAME_MAX", (_POSIX_TZNAME_MAX) < 0, (unsigned long long)(_POSIX_TZNAME_MAX)},
#endif
#ifdef _POSIX2_BC_BASE_MAX
    {"_POSIX2_BC_BASE_MAX", (_POSIX2_BC_BASE_MAX) < 0, (unsigned long long)(_POSIX2_BC_BASE_MAX)},
#endif
#ifdef _POSIX2_BC_DIM_MAX
    {"_POSIX2_BC_DIM_MAX", (_POSIX2_BC_DIM_MAX) < 0, (unsigned long long)(_POSIX2_BC_DIM_MAX)},
#endif
#ifdef _POSIX2_BC_SCALE_MAX
    {"_POSIX2_BC_SCALE_MAX", (_POSIX2_BC_SCALE_MAX) < 0, (unsigned long long)(_POSIX2_BC_SCALE_MAX)},
#endif
#ifdef _POSIX2_BC_STRING_MAX
    {"_POSIX2_BC_STRING_MAX", (_POSIX2_BC_STRING_MAX) < 0, (unsigned long long)(_POSIX2_BC_STRING_MAX)},
#endif
#ifdef _POSIX2_CHARCLASS_NAME_MAX
    {"_POSIX2_CHARCLASS_NAME_MAX", (_POSIX2_CHARCLASS_NAME_MAX) < 0, (unsigned long long)(_POSIX2_CHARCLASS_NAME_MAX)},
#endif
#ifdef _POSIX2_COLL_WEIGHTS_MAX
    {"_POSIX2_COLL_WEIGHTS_MAX", (_POSIX2_COLL_WEIGHTS_MAX) < 0, (unsigned long long)(_POSIX2_COLL_WEIGHTS_MAX)},
#endif
#ifdef _POSIX2_EXPR_NEST_MAX
    {"_POSIX2_EXPR_NEST_MAX", (_POSIX2_EXPR_NEST_MAX) < 0, (unsigned long long)(_POSIX2_EXPR_NEST_MAX)},
#endif
#ifdef _POSIX2_LINE_MAX
    {"_POSIX2_LINE_MAX", (_POSIX2_LINE_MAX) < 0, (unsigned long long)(_POSIX2_LINE_MAX)},
#endif
#ifdef _POSIX2_RE_DUP_MAX
    {"_POSIX2_RE_DUP_MAX", (_POSIX2_RE_DUP_MAX) < 0, (unsigned long long)(_POSIX2_RE_DUP_MAX)},
#endif
#ifdef _XOPEN_IOV_MAX
    {"_XOPEN_IOV_MAX", (_XOPEN_IOV_MAX) < 0, (unsigned long long)(_XOPEN_IOV_MAX)},
#endif
#ifdef _XOPEN_NAME_MAX
    {"_XOPEN_NAME_MAX", (_XOPEN_NAME_MAX) < 0, (unsigned long long)(_XOPEN_NAME_MAX)},
#endif
#ifdef _XOPEN_PATH_MAX
    {"_XOPEN_PATH_MAX", (_XOPEN_PATH_MAX) < 0, (unsigned long long)(_XOPEN_PATH_MAX)},
#endif
#ifdef CHAR_BIT
    {"CHAR_BIT", (CHAR_BIT) < 0, (unsigned long long)(CHAR_BIT)},
#endif
#ifdef CHAR_MAX
    {"CHAR_MAX", (CHAR_MAX) < 0, (unsigned long long)(CHAR_MAX)},
#endif
#ifdef CHAR_MIN
    {"CHAR_MIN", (CHAR_MIN) < 0, (unsigned long long)(CHAR_MIN)},
#endif
#ifdef INT_MAX
    {"INT_MAX", (INT_MAX) < 0, (unsigned long long)(INT_MAX)},
#endif
#ifdef INT_MIN
    {"INT_MIN", (INT_MIN) < 0, (unsigned long long)(INT_MIN)},
#endif
#ifdef LLONG_MAX
    {"LLONG_MAX", (LLONG_MAX) < 0, (unsigned long long)(LLONG_MAX)},
#endif
#ifdef LLONG_MIN
    {"LLONG_MIN", (LLONG_MIN) < 0, (unsigned long long)(LLONG_MIN)},
#endif
#ifdef LONG_BIT
    {"LONG_BIT", (LONG_BIT) < 0, (unsigned long long)(LONG_BIT)},
#endif
#ifdef LONG_MAX
    {"LONG_MAX", (LONG_MAX) < 0, (unsigned long long)(LONG_MAX)},
#endif
#ifdef LONG_MIN
    {"LONG_MIN", (LONG_MIN) < 0, (unsigned long long)(LONG_MIN)},
#endif
#ifdef MB_LEN_MAX
    {"MB_LEN_MAX", (MB_LEN_MAX) < 0, (unsigned long long)(MB_LEN_MAX)},
#endif
#ifdef SCHAR_MAX
    {"SCHAR_MAX", (SCHAR_MAX) < 0, (unsigned long long)(SCHAR_MAX)},
#endif
#ifdef SCHAR_MIN
    {"SCHAR_MIN", (SCHAR_MIN) < 0, (unsigned long long)(SCHAR_MIN)},
#endif
#ifdef SHRT_MAX
    {"SHRT_MAX", (SHRT_MAX) < 0, (unsigned long long)(SHRT_MAX)},
#endif
#ifdef SHRT_MIN
    {"SHRT_MIN", (SHRT_MIN) < 0, (unsigned long long)(SHRT_MIN)},
#endif
#ifdef SSIZE_MAX
    {"SSIZE_MAX", (SSIZE_MAX) < 0, (unsigned long long)(SSIZE_MAX)},
#endif
#ifdef UCHAR_MAX
    {"UCHAR_MAX", (UCHAR_MAX) < 0, (unsigned long long)(UCHAR_MAX)},
#endif
#ifdef UINT_MAX
    {"UINT_MAX", (UINT_MAX) < 0, (unsigned long long)(UINT_MAX)},
#endif
#ifdef ULLONG_MAX
    {"ULLONG_MAX", (ULLONG_MAX) < 0, (unsigned long long)(ULLONG_MAX)},
#endif
#ifdef ULONG_MAX
    {"ULONG_MAX", (ULONG_MAX) < 0, (unsigned long long)(ULONG_MAX)},
#endif
#ifdef USHRT_MAX
    {"USHRT_MAX", (USHRT_MAX) < 0, (unsigned long long)(USHRT_MAX)},
#endif
#ifdef WORD_BIT
    {"WORD_BIT", (WORD_BIT) < 0, (unsigned long long)(WORD_BIT)},
#endif
#ifdef NL_ARGMAX
    {"NL_ARGMAX", (NL_ARGMAX) < 0, (unsigned long long)(NL_ARGMAX)},
#endif
#ifdef NL_LANGMAX
    {"NL_LANGMAX", (NL_LANGMAX) < 0, (unsigned long long)(NL_LANGMAX)},
#endif
#ifdef NL_MSGMAX
    {"NL_MSGMAX", (NL_MSGMAX) < 0, (unsigned long long)(NL_MSGMAX)},
#endif
#ifdef NL_SETMAX
    {"NL_SETMAX", (NL_SETMAX) < 0, (unsigned long long)(NL_SETMAX)},
#endif
#ifdef NL_TEXTMAX
    {"NL_TEXTMAX", (NL_TEXTMAX) < 0, (unsigned long long)(NL_TEXTMAX)},
#endif
#ifdef NZERO
    {"NZERO", (NZERO) < 0, (unsigned long long)(NZERO)},
#endif
#ifdef CHARCLASS_NAME_MAX
    {"CHARCLASS_NAME_MAX", (CHARCLASS_NAME_MAX) < 0, (unsigned long long)(CHARCLASS_NAME_MAX)},
#endif
    {NULL, 0, 0},
};

// look NAME up in TABLE: as its variable name, or as PREFIX and the symbol's suffix
static const struct name *find(const struct name *table, const char *name, const char *prefix) {
    size_t pl = strlen(prefix);
    if (strncmp(name, prefix, pl) == 0) {
        for (const struct name *t = table; t->name; t++)
            if (strcmp(t->suffix, name + pl) == 0) return t;
        return NULL;
    }
    for (; table->name; table++) {
        if (strcmp(table->name, name) == 0) return table;
        // _POSIX_X may also be written POSIX_X, and POSIX2_X as _POSIX2_X
        if (table->name[0] == '_' && strcmp(table->name + 1, name) == 0) return table;
        if (name[0] == '_' && strcmp(table->name, name + 1) == 0) return table;
    }
    return NULL;
}

static int usage(void) {
    fprintf(stderr, "usage: getconf [-v specification] system_var\n"
                    "       getconf [-v specification] path_var pathname\n");
    return 2;
}

int main(int argc, char **argv) {
    int opt;
    while ((opt = getopt(argc, argv, "v:")) != -1) {
        if (opt != 'v') return usage();
        const char *spec = optarg[0] == '_' ? optarg + 1 : optarg;
        if (strcmp(spec, "POSIX_V7_LP64_OFF64") != 0 && strcmp(spec, "POSIX_V8_LP64_OFF64") != 0) {
            fprintf(stderr, "getconf: %s: unsupported programming environment\n", optarg);
            return 2;
        }
    }
    int args = argc - optind;
    if (args < 1 || args > 2) return usage();
    const char *var = argv[optind];
    if (args == 2) {
        const struct name *n = find(pathconf_names, var, "_PC_");
        if (!n) {
            fprintf(stderr, "getconf: %s: invalid variable name\n", var);
            return 2;
        }
        errno = 0;
        long v = pathconf(argv[optind + 1], n->id);
        if (v == -1 && errno) {
            fprintf(stderr, "getconf: %s: %s\n", argv[optind + 1], strerror(errno));
            return 2;
        }
        if (v == -1) puts("undefined");
        else printf("%ld\n", v);
        return fflush(stdout) ? 2 : 0;
    }
    const struct name *n = find(sysconf_names, var, "_SC_");
    if (n) {
        errno = 0;
        long v = sysconf(n->id);
        if (v == -1 && errno) {
            fprintf(stderr, "getconf: %s: %s\n", var, strerror(errno));
            return 2;
        }
        if (v == -1) puts("undefined");
        else printf("%ld\n", v);
        return fflush(stdout) ? 2 : 0;
    }
    n = find(confstr_names, var, "_CS_");
    if (n) {
        size_t len = confstr(n->id, NULL, 0);
        if (len == 0) {
            if (errno == EINVAL) {
                fprintf(stderr, "getconf: %s: invalid variable name\n", var);
                return 2;
            }
            puts("undefined");
            return 0;
        }
        char *buf = malloc(len);
        if (!buf) return 2;
        confstr(n->id, buf, len);
        puts(buf);
        return fflush(stdout) ? 2 : 0;
    }
    for (const struct constant *c = constants; c->name; c++) {
        if (strcmp(c->name, var) == 0) {
            if (c->negative) printf("%lld\n", (long long)c->value);
            else printf("%llu\n", c->value);
            return fflush(stdout) ? 2 : 0;
        }
    }
    if (find(pathconf_names, var, "_PC_")) {
        fprintf(stderr, "getconf: %s needs a pathname\n", var);
        return 2;
    }
    fprintf(stderr, "getconf: %s: invalid variable name\n", var);
    return 2;
}
