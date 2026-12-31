// FILE: kernel/include/proc.h
// Process/Thread Control Block (PCB/TCB), shared proc_group, futex, signals, and SMP scheduler

#pragma once

#include "common.h"
#include "smp.h"
#include "timer.h"
#include "trap.h"
#include "qos.h"
#include "vfs.h"

#define PROC_MAX          4096 // Processes and threads, a guard against fork bombs
#define PROC_MAX_FDS      4096 // Hard limit of RLIMIT_NOFILE
#define PROC_NOFILE_SOFT  1024 // Default soft limit, FD_SETSIZE for select()
#define PROC_RLIMITS      16   // RLIMIT_* resources, as in Linux
#define RLIMIT_CPU 0
#define RLIMIT_FSIZE 1
#define RLIMIT_DATA 2
#define RLIMIT_STACK 3
#define RLIMIT_CORE 4
#define RLIMIT_NPROC 6
#define RLIMIT_NOFILE 7
#define RLIMIT_MEMLOCK 8
#define RLIMIT_AS 9
#define RLIMIT_SIGPENDING 11
#define RLIMIT_MSGQUEUE 12
#define PROC_RLIM_INFINITY (~0UL)
#define PROC_FDS_INITIAL  64   // Descriptor tables start this large and double
#define PROC_ARG_MAX      131072UL // Total size of argument and environment strings
#define PROC_MAX_ARGS     4096     // Entries in each of argv and envp
#define PROC_CMDLINE_MAX  4096UL
#define PROC_MAX_GROUPS   256
#define PROC_KSTACK_PAGES 4
#define PROC_KSTACK_SIZE  (PROC_KSTACK_PAGES * 4096UL)

#define FD_CLOEXEC 1U
#define WNOHANG    1
#define WUNTRACED  2
#define WEXITED    4
#define WCONTINUED 8
#define WNOWAIT    0x01000000

// User virtual address layout (the low 256 GiB of a 39-bit address space):
//   0x00_00010000 ..               program, followed by the brk heap (below USER_BRK_LIMIT)
//   RAM_BASE      .. 0x02_00000000 kernel (RAM and device registers, platform.h), not accessible
//   0x02_00000000 ..               mmap region
//   0x3f_ff7fe000 .. 0x3f_ffffe000 stack (populated on demand)
//   0x3f_ffffe000                  signal return trampoline
#define USER_MMAP_BASE    0x200000000UL
#define USER_STACK_TOP    0x3fffffe000UL
#define USER_STACK_SIZE   (8UL * 1024 * 1024)
#define USER_SIGTRAMP_VA  USER_STACK_TOP

// Signal constants (Linux RISC-V). Signals are numbered 1..64; masks use bit (sig - 1).
#define NSIG        65
#define SIGMASK(s)  (1UL << ((s) - 1))
#define SIG_DFL     0UL
#define SIG_IGN     1UL
#define SIGHUP      1
#define SIGINT      2
#define SIGQUIT     3
#define SIGILL      4
#define SIGTRAP     5
#define SIGBUS      7
#define SIGFPE      8
#define SIGKILL     9
#define SIGUSR1     10
#define SIGSEGV     11
#define SIGUSR2     12
#define SIGPIPE     13
#define SIGALRM     14
#define SIGTERM     15
#define SIGCHLD     17
#define SIGCONT     18
#define SIGSTOP     19
#define SIGTSTP     20
#define SIGTTIN     21
#define SIGTTOU     22
#define SIGURG      23
#define SIGXCPU     24
#define SIGXFSZ     25
#define SIGVTALRM   26
#define SIGPROF     27
#define SIGWINCH    28
#define SIGRTMIN    32 // Signals from here on queue

#define SIG_UNMASKABLE (SIGMASK(SIGKILL) | SIGMASK(SIGSTOP))
#define SIG_STOP_MASK  (SIGMASK(SIGSTOP) | SIGMASK(SIGTSTP) | SIGMASK(SIGTTIN) | SIGMASK(SIGTTOU))

#define SA_NOCLDSTOP 0x00000001UL
#define SA_NOCLDWAIT 0x00000002UL
#define SA_ONSTACK   0x08000000UL
#define SA_RESTART   0x10000000UL
#define SA_NODEFER   0x40000000UL
#define SA_RESETHAND 0x80000000UL

#define SS_ONSTACK 1
#define SS_DISABLE 2

#define SIG_BLOCK   0
#define SIG_UNBLOCK 1
#define SIG_SETMASK 2

// siginfo si_code values
#define SI_USER       0
#define SI_KERNEL     0x80
#define SI_TKILL      (-6)
#define SI_QUEUE      (-1)
#define SI_TIMER      (-2)
#define ILL_ILLOPC    1
#define TRAP_BRKPT    1
#define BUS_ADRALN    1
#define BUS_ADRERR    2
#define SEGV_MAPERR   1
#define SEGV_ACCERR   2
#define CLD_EXITED    1
#define CLD_KILLED    2
#define CLD_STOPPED   5
#define CLD_CONTINUED 6

// Kernel-internal results of interrupted syscalls; signal_deliver() turns them into a
// transparent restart or -EINTR and they never reach user space.
#define ERESTARTSYS    512 // Restart unless a handler without SA_RESTART runs
#define ERESTARTNOHAND 514 // Restart only if no handler runs

// Clone flags (Linux)
#define CLONE_VM             0x00000100UL
#define CLONE_FS             0x00000200UL
#define CLONE_FILES          0x00000400UL
#define CLONE_SIGHAND        0x00000800UL
#define CLONE_THREAD         0x00010000UL
#define CLONE_SETTLS         0x00080000UL
#define CLONE_PARENT_SETTID  0x00100000UL
#define CLONE_CHILD_CLEARTID 0x00200000UL
#define CLONE_CHILD_SETTID   0x01000000UL

// Futex operations (Linux)
#define FUTEX_WAIT           0
#define FUTEX_WAKE           1
#define FUTEX_REQUEUE        3
#define FUTEX_CMP_REQUEUE    4
#define FUTEX_LOCK_PI        6
#define FUTEX_UNLOCK_PI      7
#define FUTEX_TRYLOCK_PI     8
#define FUTEX_WAIT_BITSET    9
#define FUTEX_WAKE_BITSET    10
#define FUTEX_PRIVATE_FLAG   128
#define FUTEX_CLOCK_REALTIME 256
#define FUTEX_CMD_MASK       (~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME))
#define FUTEX_WAITERS        0x80000000U
#define FUTEX_OWNER_DIED     0x40000000U
#define FUTEX_TID_MASK       0x3fffffffU

enum proc_state {
    PROC_UNUSED = 0,
    PROC_RUNNABLE,
    PROC_RUNNING,
    PROC_SLEEPING,
    PROC_STOPPED,
    PROC_EXITED,
    PROC_ZOMBIE_THREAD,
};


struct proc_sigaction {
    vaddr_t handler;
    uint64_t flags;
    uint64_t mask;
};

struct ksiginfo {
    int code;
    int pid;        // SI_TIMER: timer ID
    uint32_t uid;   // SI_TIMER: overrun count
    int status;     // SIGCHLD
    uint64_t value; // si_value, for negative codes
    vaddr_t addr;   // Faults
};

struct sigpending;

struct sigqueued {
    struct sigqueued *next;
    struct sigpending *queue; // Where the signal is pending, or NULL
    int sig;
    int *last_overrun; // Set if this is part of a timer: receives the overrun count on delivery
    struct ksiginfo info;
};

#define SIGQUEUE_MAX 1024 // Real-time signals queued per thread and per process

// Pending signals of a thread or process, in order of arrival (protected by proc_lock)
struct sigpending {
    uint64_t set;
    struct sigqueued *head;
    int rt_count; // Queued by processes, not timers
};

#define ITIMER_COUNT 3 // ITIMER_REAL, ITIMER_VIRTUAL, ITIMER_PROF

#define PROC_AUXV_WORDS 40

struct proc_group {
    int tgid;
    int pgid;
    int sid;
    uint32_t umask;
    bool execed;     // Has called execve(), so its parent can no longer move it
    bool no_ctty;    // Gave up its controlling terminal with TIOCNOTTY; inherited by fork()
    bool cap_mode;   // Capsicum capability mode; inherited across fork() and never cleared
    uint32_t personality; // personality(); ADDR_NO_RANDOMIZE turns address randomization off
    uint64_t auxv[PROC_AUXV_WORDS]; // The auxiliary vector of the program, for /proc/PID/auxv
    uint16_t auxv_words;
    uint32_t membarrier_registered; // MEMBARRIER_CMD_REGISTER_* commands; cleared by execve()
    int refcount;    // Process table slots referencing this group
    int live;        // Threads that have not exited yet
    bool dead;       // All threads exited; waitable by the parent
    int exec_tid;    // Thread performing execve(); all others must exit
    bool exiting;    // exit_group() or a fatal signal is in progress
    int exit_status; // wait4()-encoded status
    bool stopped;
    int stop_sig;
    bool stop_report; // Unreported WUNTRACED event
    bool orphan_watch; // Stopped when a process of its session began to exit
    bool cont_report; // Unreported WCONTINUED event
    uint32_t stop_gen; // Counts group stops, which tracees report once each
    struct ptrace_notice *notices; // Exits of tracees for this process to collect with wait4()
    struct sigpending pending;
    struct ktimer itimers[ITIMER_COUNT];
    struct posix_timer *timers;
    int timer_count;
    int next_timer_id;
    uint64_t utime, stime, cutime, cstime; // In timebase units
    // getrusage(): faults and peak resident pages of address spaces the process has left
    // behind (exec, exit), context switches of all threads, and the same for waited-for children
    uint64_t minflt, maxrss_pages, nvcsw, nivcsw;
    uint64_t cminflt, cmaxrss_pages, cnvcsw, cnivcsw;
    uint64_t start_tick;
    char comm[16];   // Program name
    // Never an OOM victim: set by a root process for itself (prctl PR_VOS_SET_OOM_PROTECTED), kept
    // across execve() and setuid(), not inherited by fork()
    bool oom_protected;
    // Suspended by the kernel under memory pressure (Phase 27 decision 3): its threads stop on
    // their way back to user mode until memory is free again. Not a job-control stop: the parent
    // is not told, and SIGCONT, SIGKILL or a raised QoS ends it.
    bool pressure_frozen;
    char *cmdline;   // NUL-separated arguments, truncated to PROC_CMDLINE_MAX
    size_t cmdline_len;
    char *exe_path;
    struct spinlock lock;
    struct mm *mm; // NULL once the process has exited; changes hold proc_lock
    struct vnode *cwd; // Referenced; NULL means the root directory
    struct vnode *root; // chroot(); referenced, NULL means the real root
    struct shm_attach *shm_attach; // System V shared memory attached (kernel/proc/ipc.c)
    struct sem_undo *sem_undo;     // SEM_UNDO adjustments owed at exit
    uint32_t uid, euid, suid;
    uint32_t gid, egid, sgid;
    int ngroups;
    uint32_t groups[PROC_MAX_GROUPS];
    // Descriptor table, grown under `lock`; readers outside the owning thread take `lock`.
    struct file **fds;
    uint8_t *fd_flags;
    int fd_cap;
    uint64_t nofile_cur, nofile_max; // RLIMIT_NOFILE
    // getrlimit()/setrlimit() for the other resources ([0] soft, [1] hard), except RLIMIT_DATA and
    // RLIMIT_AS, which the address space keeps. Inherited by fork() and kept across execve().
    // Enforced: RLIMIT_CPU, RLIMIT_FSIZE and RLIMIT_NPROC; the rest are kept only.
    uint64_t rlim[PROC_RLIMITS][2];
    uint64_t xcpu_next; // RLIMIT_CPU: CPU seconds at which the next SIGXCPU is due (0: at the limit)
    struct proc_sigaction sigactions[NSIG];
};

struct process {
    int pid;        // Unique thread ID (tid); equals tgid for main thread
    int tgid;       // Thread group ID (POSIX pid)
    int parent_pid;
    bool is_thread;
    enum proc_state state;
    bool orphan;    // Reparented to init, which does not wait for it
    bool auto_reap; // Exited with nobody to wait for it
    paddr_t root_pt;
    paddr_t kstack;
    struct proc_group *group;
    vaddr_t clear_child_tid;
    vaddr_t robust_list;
    uint64_t utime, stime; // In timebase units
    uint64_t nvcsw, nivcsw; // Voluntary and involuntary context switches

    // Scheduling: allowed harts (0: all), policy (SCHED_OTHER, SCHED_FIFO, SCHED_RR), and the
    // real-time priority, 1 to 99 for FIFO and RR. Protected by proc_lock.
    uint64_t cpu_mask;
    int policy;
    int rt_priority; // Effective: the larger of rt_base and pi_boost
    int rt_base;     // As set by sched_setscheduler()
    int pi_boost;    // Inherited from waiters on a PI futex this thread owns (0: none)
    bool io_throttle; // Did disk I/O at the background class: may wait before returning to user
    // While this thread waits for a PI futex, the QoS class it lends the owner (0: none)
    struct process *pi_qos_owner;
    int pi_qos_tid;
    uint8_t pi_qos;
    // QoS (kernel/include/qos.h): the class asked for with qos_set(), the class it runs in (the
    // larger of that and the strongest override in force; 0 only until first set, which counts
    // as QOS_DEFAULT), and the overrides in force per class. The nice value (-20 to 19) weighs it within its band; like
    // Linux, it belongs to the thread, not the process. All protected by proc_lock.
    int8_t nice;
    uint8_t qos;
    uint8_t qos_eff;
    uint16_t qos_override[QOS_CLASSES];
    // EEVDF (Phase 24): virtual runtime and virtual deadline, in nanoseconds weighted by nice
    // (a nice-0 thread's advance at the rate of real time) and measured within its QoS band on
    // its hart; the lag kept while the thread is in no run queue; links in a hart's run queue.
    // All protected by proc_lock.
    uint64_t vruntime, vdeadline;
    int64_t lag;
    uint64_t exec_start; // When it last started running or was last charged (monotonic ns)
    uint64_t rr_used;    // Time used of the current SCHED_RR quantum
    uint64_t picked_ns;  // When a hart last switched to it (monotonic ns)
    struct process *rq_next, *rq_prev;
    int rq_hart;   // 1 + the hart whose run queue holds it; 0 while running or not runnable
    int last_hart; // 1 + the hart it last ran on; 0 if it never ran
    bool placed;   // Its vruntime belongs to a run queue (false: new, or back from real time)
    bool yielded;  // sched_yield(): go behind the others once
    // From being picked until its hart has switched away from it: its registers are still in
    // use, so no other hart may run it (the switch itself runs without proc_lock)
    bool on_cpu;
    uint8_t ns_depth; // vfs.c: how deep this thread holds ns_lock (0: not at all)
    bool ns_write;    // ... and whether for writing
    // Sleeping: links in the wait queue of wait_chan's hash bucket, and in the list of sleepers
    // with a deadline (protected by proc_lock)
    struct process *wq_next, *wq_prev;
    struct process *tm_next, *tm_prev;
    int wq_bucket; // 1 + the bucket, 0 if in none
    bool timed;    // In the list of sleepers with a deadline
    struct poll_table *poll_table; // While poll(), select(), or epoll_wait() scans: what wakes it

    // Sleep state (protected by the scheduler lock)
    uint64_t wait_chan;
    uint64_t wake_time; // Deadline (0 = none)
    uint64_t wake_realtime; // Wall-clock time of wake_time, so that setting the clock moves it (0 = none)
    bool sleep_intr;
    int wake_reason;

    // Signal state
    struct sigpending pending;
    uint64_t sig_mask;
    uint64_t saved_mask; // Mask to restore after sigsuspend/ppoll/pselect
    bool restore_mask;
    uint64_t sigwait_set;
    vaddr_t altstack_sp;
    size_t altstack_size;

    // Files used by the current syscall. They stay referenced until it returns, so another
    // thread can close the descriptors meanwhile.
    struct file *held[4];
    int nheld;

    // Syscall restart state
    bool in_syscall;
    bool restarting;
    uint64_t syscall_a0;
    uint64_t restart_deadline;

    uint64_t fp[ARCH_FP_WORDS] __attribute__((aligned(16))); // Saved user FP registers
    void *vec;  // Lazily allocated architecture vector state (RVV), or NULL
    void *kcov; // Active /dev/kcov coverage buffer, or NULL
    // ptrace (protected by proc_lock)
    int tracer;              // Process ID of the tracer, 0 if not traced
    uint32_t ptrace_opts;    // PTRACE_O_*
    bool ptrace_seized;      // Attached with PTRACE_SEIZE
    bool ptrace_stopped;     // In a ptrace stop until the tracer resumes it
    bool ptrace_report;      // The stop has not been reported by wait4() yet
    bool ptrace_listen;      // Resumed by PTRACE_LISTEN: stays in its group stop
    uint8_t ptrace_resume;   // How the tracer last resumed it: PTRACE_CONT, _SYSCALL, ...
    uint8_t ptrace_kind;     // PTRACE_STOP_*
    int ptrace_status;       // wait4() status of the stop
    int ptrace_sig;          // Signal to deliver once resumed from a signal-delivery stop
    int ptrace_info_sig;     // Signal described by ptrace_info
    int ptrace_event;        // Event stop to enter on the way back to user mode
    uint32_t stop_gen_seen;  // Group stop already reported to the tracer
    uint64_t ptrace_msg;     // PTRACE_GETEVENTMSG
    struct ksiginfo ptrace_info;
    vaddr_t step_addr;       // Single step on RISC-V: breakpoint at the next instruction
    uint16_t step_insn;      // The instruction bytes it replaced
    bool stepping;
    bool ptrace_interrupt;   // PTRACE_INTERRUPT: enter an event stop as soon as possible
    struct cpu_context ctx;
    struct trap_frame *initial_tf;

    struct process *next_proc, *prev_proc; // proc_list
};

void proc_init(void);
void proc_init_secondary(uint64_t hartid);
struct process *proc_current(void);
int proc_spawn_path(const char *path, int argc, const char *const *argv);
int proc_spawn_path_env(const char *path, int argc, const char *const *argv,
                        int envc, const char *const *envp);
int proc_clone(struct trap_frame *parent_tf, uint64_t flags, vaddr_t child_stack,
               vaddr_t ptid_va, uint64_t tls, vaddr_t ctid_va);
int proc_execve(struct trap_frame *tf, const char *path, int argc, const char *const *argv,
                int envc, const char *const *envp);
int proc_wait(int target_pid, int options, int *out_wstatus, struct ksiginfo *info);
int proc_setpgid(int pid, int pgid);
int proc_getpgid(int pid);
int proc_getsid(int pid);
int proc_setsid(void);
uint32_t proc_umask(uint32_t new_mask);
long proc_priority(int which, int who, bool set, int nice);
long proc_sched_setaffinity(int tid, uint64_t mask);
// System V IPC (kernel/proc/ipc.c)
long ipc_shmget(int32_t key, size_t size, int flags);
long ipc_shmat(int id, vaddr_t addr, int flags);
long ipc_shmdt(vaddr_t addr);
long ipc_shmctl(int id, int cmd, vaddr_t buf_va);
long ipc_msgget(int32_t key, int flags);
long ipc_msgsnd(int id, vaddr_t msgp, size_t len, int flags);
long ipc_msgrcv(int id, vaddr_t msgp, size_t len, int64_t type, int flags);
long ipc_msgctl(int id, int cmd, vaddr_t buf_va);
long ipc_semget(int32_t key, int nsems, int flags);
long ipc_semtimedop(int id, vaddr_t sops_va, size_t nops, vaddr_t timeout_va);
long ipc_semctl(int id, int num, int cmd, uint64_t arg);
void ipc_fork(struct proc_group *child, struct proc_group *parent);
void ipc_drop_attachments(struct proc_group *g);
void ipc_exit(struct proc_group *g);
long proc_sched_getaffinity(int tid, uint64_t *mask);
long proc_sched_set(int tid, int policy, int priority);
long proc_sched_get(int tid, int *policy, int *priority);
// sched_setattr() and sched_getattr() (Linux struct sched_attr; no SCHED_DEADLINE, no util clamps)
#define SCHED_FLAG_RESET_ON_FORK  0x01
#define SCHED_FLAG_KEEP_POLICY    0x08
#define SCHED_FLAG_KEEP_PARAMS    0x10
#define SCHED_FLAG_UTIL_CLAMP_MIN 0x20
#define SCHED_FLAG_UTIL_CLAMP_MAX 0x40
long proc_sched_setattr(int tid, uint32_t policy, uint64_t flags, int nice, uint32_t priority);
long proc_sched_getattr(int tid, uint32_t *policy, int *nice, uint32_t *priority);
long proc_futex_wait(vaddr_t uaddr, uint32_t expected, uint64_t deadline);
long proc_futex_wake(vaddr_t uaddr, int max_wake);
long proc_futex_requeue(vaddr_t uaddr, vaddr_t uaddr2, int max_wake, int max_requeue);
long proc_futex_lock_pi(vaddr_t uaddr, uint64_t deadline, bool trylock);
long proc_futex_unlock_pi(vaddr_t uaddr);
void proc_exit_thread(int wstatus) __attribute__((noreturn));
void proc_exit_group(int wstatus) __attribute__((noreturn));
bool proc_exited(int pid, int *out_wstatus);

// ptrace (kernel/proc/ptrace.c)
#define PTRACE_TRACEME     0
#define PTRACE_PEEKTEXT    1
#define PTRACE_PEEKDATA    2
#define PTRACE_PEEKUSER    3
#define PTRACE_POKETEXT    4
#define PTRACE_POKEDATA    5
#define PTRACE_POKEUSER    6
#define PTRACE_CONT        7
#define PTRACE_KILL        8
#define PTRACE_SINGLESTEP  9
#define PTRACE_ATTACH      16
#define PTRACE_DETACH      17
#define PTRACE_SYSCALL     24
#define PTRACE_SETOPTIONS  0x4200
#define PTRACE_GETEVENTMSG 0x4201
#define PTRACE_GETSIGINFO  0x4202
#define PTRACE_SETSIGINFO  0x4203
#define PTRACE_GETREGSET   0x4204
#define PTRACE_SETREGSET   0x4205
#define PTRACE_SEIZE       0x4206
#define PTRACE_INTERRUPT   0x4207
#define PTRACE_LISTEN      0x4208
#define PTRACE_O_TRACESYSGOOD 0x01
#define PTRACE_O_TRACEFORK    0x02
#define PTRACE_O_TRACEVFORK   0x04
#define PTRACE_O_TRACECLONE   0x08
#define PTRACE_O_TRACEEXEC    0x10
#define PTRACE_O_TRACEVFORKDONE 0x20
#define PTRACE_O_TRACEEXIT    0x40
#define PTRACE_O_EXITKILL     0x100000
#define PTRACE_O_MASK         0x10007f
#define PTRACE_EVENT_FORK  1
#define PTRACE_EVENT_VFORK 2
#define PTRACE_EVENT_CLONE 3
#define PTRACE_EVENT_EXEC  4
#define PTRACE_EVENT_EXIT  6
#define PTRACE_EVENT_STOP  128
enum { PTRACE_STOP_SIGNAL = 1, PTRACE_STOP_GROUP, PTRACE_STOP_SYSCALL, PTRACE_STOP_EVENT };
#define CLONE_VFORK 0x00004000UL
#define CLD_TRAPPED 4
#define TRAP_TRACE  2

long proc_ptrace(long request, int pid, vaddr_t addr, uint64_t data);
bool ptrace_syscall_entry(struct trap_frame *f); // False if the tracer cancelled the call
void ptrace_syscall_exit(struct trap_frame *f);
bool ptrace_step_trap(struct trap_frame *f);     // True if a breakpoint of a single step hit
void ptrace_note_clone(uint64_t flags, int child);
void ptrace_note_exec(int old_tid);
bool ptrace_may_access(const struct process *target); // ptrace attach and /proc/PID/mem permission
// Read or write the memory of thread `tid`'s process for /proc/PID/mem. Returns bytes copied.
long proc_mem_access(int tid, vaddr_t va, void *buf, size_t len, bool write);
long proc_process_vm(int pid, vaddr_t local_va, size_t local_count, vaddr_t remote_va,
                     size_t remote_count, uint64_t flags, bool write);

// Scheduler (kernel/proc/sched.c)
void proc_yield(void);
void proc_sched_yield(void); // sched_yield(): let the others of the hart go first
bool proc_run_one(void);  // Run one process from the idle context; false if none is runnable
void proc_tick(void);
enum cpu_time { TIME_USER, TIME_SYS, TIME_IDLE };
void proc_account(enum cpu_time kind); // Charge the time since the last call

#define LOAD_SCALE 65536UL
struct sched_info {
    uint64_t load[3]; // 1, 5, and 15 minutes, scaled by LOAD_SCALE
    uint64_t context_switches;
    uint64_t forks;
    int running;
    int total;
    int last_pid;
};
void sched_get_info(struct sched_info *info);
// Sleep on `chan` until woken, releasing `lk` (may be NULL) atomically and re-acquiring it.
// Returns 0, -ETIMEDOUT once `deadline` (monotonic_ns(), 0 = none) passes, or, if `intr`, -EINTR.
int proc_sleep(const void *chan, struct spinlock *lk, uint64_t deadline, bool intr);
void proc_wakeup(const void *chan);
void proc_wakeup_one(const void *chan); // Wakes the first sleeper only
bool proc_running_now(const struct process *p); // Some hart runs p now (p need not be alive)
bool proc_spin_on_owner(const volatile int *held, struct process *const volatile *owner);
// Wake `chan` sleepers and every poll()/select() caller.
void proc_wakeup_io(const void *chan);
uint64_t proc_poll_generation(void);
int proc_poll_sleep(uint64_t generation, uint64_t deadline);

// Poll tables: while a poller scans its descriptors, each file's poll operation names the wait
// channels whose proc_wakeup_io() may change its readiness, with poll_register(). The poller
// then sleeps woken by those channels alone, not by every pollable change in the system. A
// scan that polls a file which named none (or more than fit) falls back to the global poll
// generation.
#define POLL_TABLE_SUBS 24
struct poll_table;
struct poll_sub {
    uint64_t chan;
    struct poll_table *pt;
    struct poll_sub *next, *prev;
    unsigned bucket;
};
struct poll_table {
    int n;
    uint32_t calls;
    bool complete;
    struct poll_sub subs[POLL_TABLE_SUBS];
};
void poll_register(const void *chan); // From a poll operation: `chan` wakes this poller
void poll_table_begin(struct poll_table *pt);
void poll_table_end(void);
uint32_t poll_table_calls(void);       // vfs_poll_events(): before a file's poll operation ...
void poll_table_check(uint32_t calls); // ... and after: a file that named nothing
int proc_poll_sleep_table(struct poll_table *pt, uint64_t generation, uint64_t deadline);
// Make `pt` the table that poll operations fill (NULL: none); returns the one it replaces
struct poll_table *poll_table_swap(struct poll_table *pt);

// Sleeping lock for operations too long to spin on
struct mutex {
    struct spinlock lk;
    bool held;
};
#define MUTEX_INIT(n) { .lk = SPINLOCK_INIT(n), .held = false }
void mutex_lock(struct mutex *m);
bool mutex_trylock(struct mutex *m);
void mutex_unlock(struct mutex *m);

// Signals (kernel/proc/signal.c)
int proc_send_signal(int target_pid, int sig);
int proc_send_thread_signal(int tgid, int tid, int sig);
int proc_send_pgrp_signal(int pgid, int sig);
// Select and kill the highest-RSS unprotected process on OOM.
// Returns 0 if no victim exists, 1 if the faulting mm was killed, 2 if another process was killed.
int proc_oom_kill(struct mm *faulting_mm, int *killed_pid, char killed_comm[16], size_t *killed_rss_pages);
// Suspend background programs for memory. Returns the programs suspended now or before, with a
// reference to each one's address space in `mms` (drop it with mm_destroy()).
int proc_pressure_suspend(struct mm *faulting_mm, struct mm **mms, int max);
void proc_pressure_thaw_locked(struct proc_group *g); // proc_lock held
void proc_pressure_stats(uint64_t *suspended_now, uint64_t *suspends, uint64_t *thaws);
int proc_sigqueue(int tgid, int tid, int sig, const struct ksiginfo *info); // tid 0: any thread
void signal_force(int sig, int code, vaddr_t addr);
void signal_deliver(struct trap_frame *f);
void signal_return(struct trap_frame *f);
bool signal_blocked_or_ignored(int sig);
void proc_signal_hangup(int sid, int pgid); // To a session leader (0: none) and a group
bool proc_pgrp_orphaned(int pgid);
bool proc_pgrp_in_session(int pgid, int sid);
long proc_sigtimedwait(uint64_t set, uint64_t deadline, struct ksiginfo *info);
uint64_t proc_sigpending(void);
// Discard pending instances of `sig` if the process now ignores it.
void signal_ignore_pending(struct proc_group *g, int sig);
void siginfo_to_user(uint32_t out[32], int sig, const struct ksiginfo *info);
void siginfo_from_user(struct ksiginfo *info, const uint32_t in[32]);

int proc_fd_alloc(struct process *p, struct file *f);
bool proc_fd_available(struct process *p); // A descriptor is free at the moment
// RLIMIT_NOFILE of the current process; new limits may be NULL.
int proc_nofile_limit(const uint64_t *new_lim, uint64_t *old_lim);
// getrlimit()/setrlimit() of process group `g` for a resource in its rlim table; either may be NULL
int proc_rlimit(struct proc_group *g, int resource, const uint64_t *new_lim, uint64_t *old_lim);
uint64_t proc_rlimit_cur(const struct proc_group *g, int resource); // The soft limit
// RLIMIT_CPU for the current process, on its way back to user mode: SIGXCPU at the soft limit and
// once a second after it, SIGKILL at the hard limit
void proc_cpu_limit_check(void);
// Read or replace the 16-byte process name (comm) under the process lock.
void proc_get_comm(struct process *p, char name[16]);
void proc_set_comm(struct process *p, const char name[16]);
int proc_fd_alloc_flags(struct process *p, struct file *f, uint8_t fd_flags);
// Look up a descriptor for the duration of the current syscall.
struct file *proc_fd_get(struct process *p, int fd);
// Look up a descriptor of the current process; the caller must vfs_close() the result.
struct file *proc_fd_ref(int fd);
bool proc_fd_is_open(int fd);
void proc_release_held(void);
int proc_fd_get_flags(struct process *p, int fd);
int proc_fd_set_flags(struct process *p, int fd, uint8_t fd_flags);
int proc_fd_close(struct process *p, int fd);
int proc_fd_dup(struct process *p, int oldfd);
int proc_fd_dup_min(struct process *p, int oldfd, int min_fd, bool cloexec);
int proc_fd_dup2(struct process *p, int oldfd, int newfd);
int proc_fd_dup3(struct process *p, int oldfd, int newfd, bool cloexec);
