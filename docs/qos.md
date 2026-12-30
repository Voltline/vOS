# Per-thread QoS

Phase 27 decision 2: QoS classes are the outer band, `nice` adjusts only within a band, real-time
threads stay outside the bands and are throttled. Everything here is per thread.

## Classes

| Class | Value | For | Band weight | Slice (nice 0) |
| --- | --- | --- | --- | --- |
| `QOS_USER_INTERACTIVE` | 5 | Drawing, input, animation | 8192 | 1 ms |
| `QOS_USER_INITIATED` | 4 | Work the user is waiting for | 3072 | 2 ms |
| `QOS_DEFAULT` | 3 | | 1024 | 3 ms |
| `QOS_UTILITY` | 2 | Long work the user knows about | 256 | 6 ms |
| `QOS_BACKGROUND` | 1 | Work the user does not see | 32 | 12 ms |
| `QOS_UNSPECIFIED` | 0 | Never set (every Linux program) | runs in the default band | |

A thread starts in the class of the thread that created it (`clone()`, `fork()`, and spawned
programs alike) and keeps it across `execve()`. Overrides (below) are not inherited.

## How the bands share a hart

Each hart schedules its ordinary threads on two levels, both EEVDF:

1. **Bands.** Every band with a thread on the hart is an entity with the weight and slice in the
   table. The hart picks the eligible band with the earliest band deadline, so under contention
   the bands share the hart by their weights: a default-band thread gets 4 times what a utility
   one gets, a user-interactive one 256 times what a background one gets. A band that empties
   keeps its lag (bounded like a thread's) for when it comes back.
2. **Threads within the band.** The thread is picked as before Phase 27, by its nice weight
   (Linux's table), with the averages taken over that band's threads only.

So `nice` divides a band's share and cannot move a thread past another band: a utility thread at
nice -20 still gets a quarter of what a default thread at nice 19 gets. A band's shorter slice
also means a thread woken in a more important band preempts a less important one at once.

When only one band is present, as when every thread is unspecified, the band level always picks
it and scheduling is exactly the old single-level EEVDF; Linux programs see no change.

## Real-time threads and priority inheritance

`SCHED_FIFO` and `SCHED_RR` threads are outside the bands and go first, as before. Throttling is
unchanged: they get at most 950 ms of each second while an ordinary thread waits on the hart.
The 50 ms left is shared by the bands present by their weights. PI futexes still raise only
the real-time priority (`pi_boost`) of the owner, from real-time waiters; an ordinary waiter
does not raise the owner's QoS. Port requests do lend their class: the thread that receives a
request runs at least at the requester's effective class until it answers or drops the reply
right ([ports.md](ports.md)). Futexes do not yet.

Order of precedence: real-time priority (the larger of `rt_base` and `pi_boost`), then band
(the larger of the requested class and the strongest override), then nice.

## User interface

`user/include/vos_qos.h`:

- `qos_set(tid, class)` (system call 512): `tid` 0 is the calling thread. Root, or the owner of
  the thread's process, as for `sched_setaffinity()`. Any class may be set; `QOS_UNSPECIFIED`
  goes back to the default band. `EINVAL` for a bad class, `ESRCH`, `EPERM`.
- `qos_get(tid, which)` (513): `QOS_GET_REQUESTED` gives the class set (0 if never),
  `QOS_GET_EFFECTIVE` the class the thread runs in, raised by overrides, never 0.

Linux interfaces, now per thread as on Linux:

- `setpriority(PRIO_PROCESS, tid, nice)` and `nice()` change one thread (0: the caller);
  `PRIO_PGRP` and `PRIO_USER` change every thread of the processes they match.
  `getpriority()` reports the strongest nice value among the threads it names.
- `sched_setattr()` and `sched_getattr()` (274, 275): `SCHED_OTHER`, `SCHED_BATCH`,
  `SCHED_IDLE`, `SCHED_FIFO`, `SCHED_RR`, `sched_nice`, `SCHED_FLAG_KEEP_POLICY`,
  `SCHED_FLAG_KEEP_PARAMS` and `SCHED_FLAG_RESET_ON_FORK` (accepted, not acted on). No
  `SCHED_DEADLINE` (`EINVAL`) and no utilization clamps (`EOPNOTSUPP`). Lowering a nice value
  is for root, as with `setpriority()`.

`/proc/PID/task/TID/status` (and `/proc/PID/status` for the main thread) shows `Qos:` (the class
it runs in), `QosRequested:` and `Nice:`; field 19 of `stat` is the thread's nice value.

## Kernel interface

`kernel/include/qos.h`. None of these sleeps; each takes `proc_lock` (the `_locked` forms need it
held). Changing a class costs O(1) unless the thread's band changes while it waits in a run
queue, which requeues it.

- `sched_set_qos_locked(p, class)` and `sched_set_nice_locked(p, nice)`: what `qos_set()`,
  `setpriority()` and `sched_setattr()` call; for the workqueue and the vLang thread pool, which
  set a worker's class per work item.
- `sched_qos_effective(p)`: the class it runs in, readable without the lock (a snapshot), for
  memory-pressure policy.
- `sched_qos_override_add[_locked](p, class)` / `sched_qos_override_remove[_locked](p, class)`:
  a temporary raise, counted per class so that raises nest and may come from several sources
  (a port server inheriting each request's QoS, then dropping it when it replies). Each add must
  be matched by one remove of the same class; the thread runs in at least the strongest class
  with an override in force. Overrides end with the thread and are not inherited.

## Low memory

Before anything is killed, background programs are suspended (decision 3 of Phase 27). When a
page fault finds no free page and the page cache and compression gave back too little, every
program whose threads all run in `QOS_BACKGROUND` (the effective class, so a thread raised by an
override does not count) is suspended: its threads stop on their way back to user mode, and its
anonymous memory, in use or not, is compressed (or written to the swap area when there is one)
up to 32 MiB a round. Only then come the swap area and the choice of a victim. The protected
processes below are never suspended, nor a traced process, nor the one that is faulting.

A suspended program is not stopped for job control: its parent gets no `SIGCHLD` or `WUNTRACED`
report, and `ps` shows it as `T`. It resumes when free memory is back above a sixth of RAM
(checked every 250 ms), when one of its threads is raised out of the background class (a QoS
override from a waiter, or the user bringing it forward), or on `SIGCONT`; `SIGKILL` ends it as
usual. `/proc/vos/mempressure` counts them: `suspended=` (now), `suspends=`, `resumes=`, and
`suspend_paged_out_kb=`. `regress_test suspend_background`: a 300 MB background program beside
760 MB of shared memory (which is neither committed nor compressed) on a 1 GiB machine is
suspended rather than killed, and runs again about a second after the memory is freed.

The compression pool holds up to 1 GiB of pages before compression (it was 128 MiB, which a
suspended program alone could fill); its slot directories are allocated a page at a time.

When memory still runs out, the kernel kills one process (`proc_oom_kill` in `kernel/proc/signal.c`).
Processes whose main thread asked for `QOS_BACKGROUND` or `QOS_UTILITY` go first, then the one with
the most resident pages. A process can only lower itself into those classes, so they give no way to
shield oneself.

Never chosen: init; a process that a root process marked with `prctl(PR_VOS_SET_OOM_PROTECTED, 1)`
(`0x564f0001`; kept across `execve()` and `setuid()`, not inherited by `fork()`): launchd marks
its services, vsession its greeter and each user's session leader (vshell) before it drops root;
and root's own system daemons by name (init, login, vdisplay, vsession, launchd, dropbear,
telnetd). A name or leading a session no longer protects a process: `prctl(PR_SET_NAME)` and
`setsid()` are open to every program. `PR_VOS_GET_OOM_PROTECTED` (`0x564f0002`) reads the mark.

## Not done

- QoS inheritance through plain (non-PI) futexes: the kernel does not know who will wake a
  plain futex waiter.

## sched_yield() and proc_lock

A thread calling `sched_yield()` in a tight loop used to take `proc_lock` so often that the
other hart waited on the lock for seconds under QEMU. `sched_yield()` now returns without the
lock when its hart's run queue is empty (nothing to yield to), going through the scheduler only
every 64th time so that it may still steal work from a busier hart. `qos_test yield` checks that
a 1 ms sleep on another hart stays prompt beside such a loop.

## Tests

`qos_test` (smoke group `sched`): band shares, no crossing at nice -20/19, nice within three
bands, `SCHED_FIFO` beside ordinary threads, wake-up latency of a user-interactive thread among
default-band hogs, and the interfaces (inheritance, per-thread nice, `sched_setattr()`, `/proc`,
permissions). Arguments run parts: `interface`, `bands`, `crossing`, `nice`, `rt`, `latency`.

## Inheritance through PI futexes and queued requests (Phase 28)

- A thread waiting in `FUTEX_LOCK_PI` lends the lock's owner its effective class while it
  waits; the loan ends when the waiter wakes (lock taken, signal, timeout) or the owner
  unlocks. A thread that takes a lock others already wait for gets their loans. This is the QoS
  side of the real-time priority inheritance that PI futexes already had (`qos_test pi`).
- A port request queued while no receiver waits lends its class to the thread that took the
  port's last message, which is most likely busy with it and will take this one next, until a
  receiver takes the next message; then the request's own loan (above) applies. Counted as
  `lends` in `/proc/vos/ports` (`port_test`).

## Background I/O throttling and SCHED_IDLE (Phase 28)

- **I/O throttling.** A thread of the background class that submits disk I/O is marked; on its
  way back to user space, holding no locks, it waits while threads of a higher class did disk
  I/O within the last 30 ms, at most 250 ms per system call, and not once it has been lent a
  higher class. Waiting after the call rather than in the driver keeps a throttled thread from
  holding a file system lock the threads it yields to need. `/proc/vos/blk` counts the waits
  (`throttled`, `throttled_ms`). `qos_test io`: a background writer doing `write` + `fsync`
  against a default-class one on another hart got 6 writes done to its 1028 in 1.5 s.
- **`SCHED_IDLE`** weighs 3, as on Linux (nice 19 weighs 15), does not preempt on waking, and
  any other ordinary thread preempts it, even inside the minimum run time. `SCHED_BATCH` does not
  preempt on waking. Both stay in their thread's QoS band. `qos_test idle`: nice 19 against
  `SCHED_IDLE` on one hart is 5.4 to 1.
