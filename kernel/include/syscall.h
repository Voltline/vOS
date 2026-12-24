// FILE: kernel/syscall.h
// OpenSBI firmware calls and Linux-aligned RISC-V user syscall definitions

#pragma once

#include "common.h"

struct trap_frame;

// OpenSBI extension IDs
#define SBI_EID_LEGACY_PUTCHAR 0x01L
#define SBI_EID_TIME           0x54494D45L // "TIME"
#define SBI_EID_HSM            0x48534DL   // "HSM"
#define SBI_FID_HSM_HART_START 0L
#define SBI_EID_IPI            0x735049L   // "sPI"
#define SBI_EID_RFENCE         0x52464E43L // "RFNC"
#define SBI_FID_REMOTE_FENCE_I    0L
#define SBI_FID_REMOTE_SFENCE_VMA 1L

struct sbiret {
    long error;
    long value;
};

struct sbiret sbi_call(
    long arg0, long arg1, long arg2, long arg3,
    long arg4, long arg5, long fid, long eid);

void sbi_set_timer(uint64_t stime_value);
struct sbiret sbi_hart_start(uint64_t hartid, paddr_t start_addr, uint64_t opaque);
uint64_t read_time(void);

#define SBI_EID_SRST           0x53525354L // "SRST"
#define SBI_SRST_SHUTDOWN      0L
#define SBI_SRST_COLD_REBOOT   1L

void system_reset(long type) __attribute__((noreturn));

#define VOS_RELEASE "0.4.0"
#define VOS_VERSION "vOS RV64 Sv39"

// Linux RISC-V (asm-generic/unistd.h) syscall numbers (ADR-03)
#define SYS_getcwd          17
#define SYS_eventfd2        19
#define SYS_epoll_create1   20
#define SYS_epoll_ctl       21
#define SYS_epoll_pwait     22
#define SYS_dup             23
#define SYS_dup3            24
#define SYS_fcntl           25
#define SYS_ioctl           29
#define SYS_mkdirat         34
#define SYS_unlinkat        35
#define SYS_renameat        38
#define SYS_statfs          43
#define SYS_fstatfs         44
#define SYS_truncate        45
#define SYS_ftruncate       46
#define SYS_faccessat       48
#define SYS_chdir           49
#define SYS_fchmod          52
#define SYS_fchmodat        53
#define SYS_openat          56
#define SYS_close           57
#define SYS_pipe2           59
#define SYS_getdents64      61
#define SYS_lseek           62
#define SYS_read            63
#define SYS_write           64
#define SYS_readv           65
#define SYS_writev          66
#define SYS_pread64         67
#define SYS_pwrite64        68
#define SYS_sendfile        71
#define SYS_inotify_init1   26
#define SYS_getcpu          168
#define SYS_msgget          186
#define SYS_msgctl          187
#define SYS_msgrcv          188
#define SYS_msgsnd          189
#define SYS_semget          190
#define SYS_semctl          191
#define SYS_semtimedop      192
#define SYS_semop           193
#define SYS_shmget          194
#define SYS_shmctl          195
#define SYS_shmat           196
#define SYS_shmdt           197
#define SYS_mq_open         180
#define SYS_mq_unlink       181
#define SYS_mq_timedsend    182
#define SYS_mq_timedreceive 183
#define SYS_mq_notify       184
#define SYS_mq_getsetattr   185
#define SYS_inotify_add_watch 27
#define SYS_inotify_rm_watch 28
#define SYS_umount2         39
#define SYS_mount           40
#define SYS_pivot_root      41
#define SYS_chroot          51
#define SYS_splice          76
#define SYS_tee             77
#define SYS_copy_file_range 285
#define SYS_pselect6        72
#define SYS_ppoll           73
#define SYS_signalfd4       74
#define SYS_readlinkat      78
#define SYS_newfstatat      79
#define SYS_fstat           80
#define SYS_fsync           82
#define SYS_fdatasync       83
#define SYS_timerfd_create  85
#define SYS_timerfd_settime 86
#define SYS_timerfd_gettime 87
#define SYS_exit            93
#define SYS_waitid          95
#define SYS_getitimer       102
#define SYS_setitimer       103
#define SYS_timer_create    107
#define SYS_timer_gettime   108
#define SYS_timer_getoverrun 109
#define SYS_timer_settime   110
#define SYS_timer_delete    111
#define SYS_rt_sigtimedwait 137
#define SYS_flock           32
#define SYS_mknodat         33
#define SYS_symlinkat       36
#define SYS_linkat          37
#define SYS_fchdir          50
#define SYS_fchownat        54
#define SYS_fchown          55
#define SYS_sync            81
#define SYS_utimensat       88
#define SYS_setregid        143
#define SYS_setreuid        145
#define SYS_setresuid       147
#define SYS_setresgid       149
#define SYS_getgroups       158
#define SYS_setgroups       159
#define SYS_clock_settime   112
#define SYS_clock_getres    114
#define SYS_setpriority     140
#define SYS_getpriority     141
#define SYS_reboot          142
#define SYS_sethostname     161
#define SYS_sysinfo         179
#define SYS_mremap          216
#define SYS_msync           227
#define SYS_mlock           228
#define SYS_munlock         229
#define SYS_mlockall        230
#define SYS_munlockall      231
#define SYS_exit_group      94
#define SYS_set_tid_address 96
#define SYS_futex           98
#define SYS_nanosleep       101
#define SYS_clock_gettime   113
#define SYS_clock_nanosleep 115
#define SYS_sched_setparam  118
#define SYS_sched_setscheduler 119
#define SYS_sched_getscheduler 120
#define SYS_sched_getparam  121
#define SYS_sched_setaffinity 122
#define SYS_sched_getaffinity 123
#define SYS_sched_get_priority_max 125
#define SYS_sched_get_priority_min 126
#define SYS_sched_rr_get_interval 127
#define SYS_sched_yield     124
#define SYS_kill            129
#define SYS_tkill           130
#define SYS_tgkill          131
#define SYS_sigaltstack     132
#define SYS_rt_sigsuspend   133
#define SYS_rt_sigaction    134
#define SYS_rt_sigprocmask  135
#define SYS_rt_sigpending   136
#define SYS_rt_sigqueueinfo 138
#define SYS_rt_sigreturn    139
#define SYS_rt_tgsigqueueinfo 240
#define SYS_setgid          144
#define SYS_setuid          146
#define SYS_getresuid       148
#define SYS_getresgid       150
#define SYS_times           153
#define SYS_setpgid         154
#define SYS_getpgid         155
#define SYS_getsid          156
#define SYS_setsid          157
#define SYS_uname           160
#define SYS_getrusage       165
#define SYS_umask           166
#define SYS_gettimeofday    169
#define SYS_getpid          172
#define SYS_getppid         173
#define SYS_getuid          174
#define SYS_geteuid         175
#define SYS_getgid          176
#define SYS_getegid         177
#define SYS_gettid          178
#define SYS_socket          198
#define SYS_socketpair      199
#define SYS_bind            200
#define SYS_listen          201
#define SYS_accept          202
#define SYS_connect         203
#define SYS_getsockname     204
#define SYS_getpeername     205
#define SYS_sendto          206
#define SYS_recvfrom        207
#define SYS_setsockopt      208
#define SYS_getsockopt      209
#define SYS_shutdown        210
#define SYS_sendmsg         211
#define SYS_recvmsg         212
#define SYS_brk             214
#define SYS_munmap          215
#define SYS_ptrace          117
#define SYS_personality     92
#define SYS_process_vm_readv  270
#define SYS_process_vm_writev 271
#define SYS_clone           220
#define SYS_execve          221
#define SYS_mmap            222
#define SYS_mprotect        226
#define SYS_madvise         233
#define SYS_accept4         242
#define SYS_recvmmsg        243
#define SYS_wait4           260
#define SYS_prlimit64       261
#define SYS_sendmmsg        269
#define SYS_renameat2       276
#define SYS_getrandom       278
#define SYS_membarrier      283
#define SYS_epoll_pwait2    441
#define SYS_prctl           167
#define SYS_faccessat2      439

// vOS native spawn extension (ADR-04)
#define SYS_vos_spawn       400
#define SYS_vos_spawn_ex    401

// POSIX errno values
#define EPERM     1
#define ENOENT    2
#define ESRCH     3
#define EINTR     4
#define EIO       5
#define E2BIG     7
#define ENOEXEC   8
#define ELIBBAD 80
#define ENOMSG  42
#define EIDRM   43
#define EBADF     9
#define ECHILD    10
#define EAGAIN    11
#define ENOMEM    12
#define EACCES    13
#define EFAULT    14
#define EBUSY     16
#define EEXIST    17
#define EXDEV     18
#define ENOTDIR   20
#define EISDIR    21
#define EINVAL    22
#define EMFILE    24
#define ENOTTY    25
#define ENOSPC    28
#define ESPIPE    29
#define EPIPE     32
#define EDOM      33
#define ERANGE    34
#define ENOSYS    38
#define ENOTEMPTY 39
#define ENXIO     6
#define EFBIG     27
#define EMLINK    31
#define ENAMETOOLONG 36
#define ELOOP     40
#define EOVERFLOW 75
#define ENODEV    19
#define ETXTBSY   26
#define ENFILE    23
#define ENOTSOCK     88
#define EDESTADDRREQ 89
#define EMSGSIZE     90
#define EPROTOTYPE   91
#define ENOPROTOOPT  92
#define EPROTONOSUPPORT 93
#define ESOCKTNOSUPPORT 94
#define EOPNOTSUPP   95
#define EAFNOSUPPORT 97
#define EALREADY     114
#define EINPROGRESS  115
#define ECANCELED    125
#define EADDRINUSE   98
#define ECONNRESET   104
#define ENOBUFS      105
#define EISCONN      106
#define ENOTCONN     107
#define ENETDOWN     100
#define ENETUNREACH  101
#define ETIMEDOUT    110
#define ECONNREFUSED 111

struct iovec {
    uint64_t iov_base;
    uint64_t iov_len;
};

struct timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

void syscall_dispatch(struct trap_frame *f);
