# Kernel Workqueue

vOS's kernel workqueue tracks registered user-space worker threads across blocking and wakeup
transitions so a system thread pool (Phase 27 M4) can maintain target concurrency without busy
polling. It uses a single global lock (`proc_lock`) and a fixed worker table with zero fields added
to `struct process`.

## Calls

Numbers are in vOS's native range (same on RISC-V and AArch64):

| Number | Call | Returns |
| --- | --- | --- |
| 509 | `wq_create(target_running, flags)` | workqueue fd (`WQ_NONBLOCK`, `WQ_CLOEXEC`) |
| 510 | `wq_ctl(fd, op, arg)` | 0 on success (`WQ_CTL_REGISTER`, `UNREGISTER`, `SET_TARGET`, `WAKE`, `STAT`) |
| 511 | `wq_wait(fd, struct wq_event *ev, flags, timeout_ns)` | 0 on wakeup (`WQ_WAIT_PARK`, `WQ_WAIT_EVENT`, `WQ_NONBLOCK`) |

## Modes

- **Worker park mode** (`WQ_WAIT_PARK`, or default for registered threads): the worker parks on the
  workqueue. The kernel wakes it with `WQ_WAKE_WORK` on `wq_ctl(WQ_CTL_WAKE, n)`,
  `WQ_WAKE_CONCURRENCY` when an active worker blocks and `running < target`, or `WQ_WAKE_CLOSED`
  when the workqueue closes.
- **Manager event mode** (`WQ_WAIT_EVENT`, `read()`, or `poll()`): reports accumulated `WQ_EV_BLOCK`,
  `WQ_EV_WAKE`, and `WQ_EV_CLOSED` notices along with `running`, `blocked`, `parked`, `target`,
  `registered`, `block_seq`, and `wake_seq`.

A work notification wakes at most the requested number of sleepers. Unused credits stay
available to a worker that parks after the notification. Closing the queue wakes every waiter.
Registration and removal maintain a thread ID index under the scheduler lock, so an unrelated
sleep or wake only searches one bucket.

When a registered worker thread exits without unregistering, the kernel automatically removes it and
rebalances concurrency if `running < target`.

The worker table holds 256 threads for the whole system, and one process may register at most 32 of
them (`WQ_CTL_REGISTER` answers `EAGAIN` beyond that, `ENOSPC` when the table itself is full). A
program with many threads therefore cannot keep other programs, the pools of vLang's `spawn` among
them, from registering a worker.

## vLang's spawn pool

vLang's runtime, built for vOS (`-DVLANG_VOS` in `toolchain/build_vlangrt.sh`), runs `spawn` tasks on
a workqueue with the CPU count as target. Its workers register and park on it when idle, and
`spawn` wakes one with `WQ_CTL_WAKE`. A worker that blocks in any system call (a read, a port,
a futex) brings a parked one in its place; while tasks are queued the runtime's monitor waits for
`WQ_EV_BLOCK` and adds a worker at once when none is parked. Each task also runs at the QoS class
its spawner requested ([qos.md](qos.md)). `pool_test` checks both.

User space: `user/include/vos_wq.h`; tests: `user/apps/wq_test.c`, `user/apps/pool_test.c`.
