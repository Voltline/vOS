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

When a registered worker thread exits without unregistering, the kernel automatically removes it and
rebalances concurrency if `running < target`.

User space: `user/include/vos_wq.h`; tests: `user/apps/wq_test.c`.
