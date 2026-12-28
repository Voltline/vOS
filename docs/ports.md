# Ports: vOS's native message interface

A port is a message queue in the kernel. Processes hold **rights** to it, and the rights are file
descriptors: one table, so `close`, `dup`, `fork`, `exec` (with `O_CLOEXEC`), `poll`, `epoll`,
`io_uring` (`POLL_ADD`), and Capsicum rights all work on ports as they do on other files. The Linux
interfaces stay as they are; ports sit next to them (decision 1 of Phase 27).

## Rights

| Right | What it allows | How it is made |
| --- | --- | --- |
| Receive | Take messages off the queue. | `port_create()` |
| Send | Put messages on the queue; any number of them may exist. | `port_send_right()` from the receive right, `port_lookup()`, or received in a message |
| Send-once | One send, then it is spent. Used for replies. | `port_call()` makes one for each request |

- A receive right never travels in a message (nor through `SCM_RIGHTS`); it moves to another program
  only by `fork` and `exec`. So no queue can hold the right that keeps it alive, and ports need no
  garbage collector. launchd hands a service its port this way.
- Closing the receive right destroys the port: queued messages are discarded, and sending through
  any right to it fails with `EPIPE`.
- A send-once right that is closed without being used tells its waiter so: `port_call()` returns
  `EPIPE` when the server drops the request without answering.

## Messages

```c
struct port_msg {
    uint32_t id;         // Chosen by the protocol: an operation number
    uint32_t flags;      // PORT_MSG_*; on receipt also PORT_MSG_HAS_REGION
    uint64_t data;       // Address of the inline bytes
    uint32_t size;       // Inline bytes to send; on receipt the message's size
    uint32_t capacity;   // On receipt: room at `data`
    uint64_t fds;        // Address of an int32 array: descriptors to carry, or room for them
    uint32_t nfds;       // Descriptors to send; on receipt the message's count
    uint32_t fd_capacity;// On receipt: room at `fds`
    int32_t  reply;      // Send: a send-once right to pass on (moved), or -1; receipt: its new fd or -1
    uint32_t reserved0;
    uint64_t region;     // Out-of-line memory: page-aligned address; on receipt where it was mapped
    uint64_t region_len; // Bytes, a multiple of the page size; 0 for none
    int32_t  pid, uid, gid; // Filled on receipt: the sender's process id, effective uid and gid
    uint32_t reserved1;
};
```

- **Inline data** is copied, up to `PORT_INLINE_MAX` (64 KiB).
- **Descriptors**, up to `PORT_FDS_MAX` (16): send rights and ordinary files are duplicated, as with
  `SCM_RIGHTS`; each arrives as a new descriptor (close-on-exec if the receiver asks with
  `PORT_RECV_CLOEXEC`). Receive rights are refused with `EINVAL`.
- **A memory region**, up to 256 MiB, must lie in private anonymous memory. The kernel takes its
  pages without copying them: sender and receiver share them copy-on-write, and the receiver finds
  them mapped read-write at a new address. With `PORT_MSG_MOVE` the sender's range is unmapped as
  well.
- If a message does not fit (`size > capacity` or `nfds > fd_capacity`), `port_recv()` fails with
  `EMSGSIZE`, leaves the message queued, and stores what it needs in `size` and `nfds`.
- The queue holds at most `PORT_QUEUE_MAX` (64) messages; a send to a full port waits, or fails
  with `EAGAIN` under `PORT_NONBLOCK`.

## Calls

Numbers are in vOS's own range, the same on RISC-V and AArch64. `timeout_ns` is relative; 0 waits
without limit. `flags` may hold `PORT_NONBLOCK` and, on receipt, `PORT_RECV_CLOEXEC`.

| Number | Call | Returns |
| --- | --- | --- |
| 500 | `port_create(flags)` | a receive right; flags `PORT_CLOEXEC`, `PORT_NONBLOCK` |
| 501 | `port_send_right(recv_fd, flags)` | a new send right |
| 502 | `port_send(fd, const struct port_msg *m, flags, timeout_ns)` | 0; through a send or send-once right |
| 503 | `port_recv(recv_fd, struct port_msg *m, flags, timeout_ns)` | 0 |
| 504 | `port_call(send_fd, const struct port_msg *req, struct port_msg *reply, timeout_ns)` | 0: sends `req` with a fresh send-once right and waits for the answer to it |
| 505 | `port_send_short(fd, id, w0, w1, w2, w3)` | 0: a short message in registers; `PORT_NONBLOCK` goes in the upper half of `id` |
| 506 | `port_recv_short(recv_fd, flags)` | the id, with the four words in the next four argument registers |
| 507 | `port_publish(send_fd, path, mode)` | 0: names the port in the file system |
| 508 | `port_lookup(path, flags)` | a send right to the port named by `path` |

- **Short messages** carry an id and four 64-bit words and travel in registers both ways
  (`a1`..`a4` on RISC-V, `x1`..`x4` on AArch64, after the call returns): no buffer is copied.
  `port_recv()` sees a short message as 32 bytes of data; `port_recv_short()` on a message that is
  not short fails with `EMSGSIZE` and leaves it queued. Every argument register carries a word, so
  a short send has no timeout: on a full queue it waits until there is room, and only
  `PORT_NONBLOCK` makes it give up with `EAGAIN`. The flag travels in the upper half of `id`
  (`port_send_short_flags()` in `<vos/port.h>` does that); any other bit there is `EINVAL`.
- **Names.** `port_publish()` creates a socket-type node at `path` with `mode` (less the umask);
  `port_lookup()` needs write permission on it, as connecting to a Unix socket does. A published
  port counts as having a sender until it is destroyed. Remove the name with `unlink()`.
- **Readiness.** A receive right is readable (`POLLIN`) while messages are queued, and reports
  `POLLHUP` while no send right exists (all were closed and the port is not published; then
  `port_recv()` on an empty queue returns `EPIPE`). A send right is writable (`POLLOUT`) while
  there is room, and reports `POLLERR` once the port is destroyed.
- **Capsicum.** Receiving needs `CAP_READ`, sending `CAP_WRITE`, waiting `CAP_EVENT`.
- Errors: `EBADF` (not a right of the needed kind), `EPIPE`, `EAGAIN`, `ETIMEDOUT`, `EINTR`,
  `EMSGSIZE`, `EINVAL`, `EFAULT`, `ENOMEM`.

## Scheduling

- **QoS inheritance.** Every message carries its sender's effective QoS class
  ([qos.md](qos.md)). A request (a message with a reply right, as `port_call()` sends) lends it to
  the thread that receives it: that thread runs at least at the requester's class until the reply
  right is used or closed, then goes back to its own. So a background server answering an
  interactive client works in the interactive band meanwhile. A request still queued lends
  nothing yet.
- **Direct handoff.** `port_call()` gives up its hart as soon as it has sent the request, and a
  server thread waiting in `port_recv()` is handed it: woken into the caller's hart queue and run
  next there, with no other hart woken and no inter-processor interrupt. The answer, sent through
  the send-once right while the caller waits, hands the hart back the same way. This applies when
  both threads are ordinary (not real-time) and the woken one may run on that hart; otherwise it
  is woken as usual. A call round trip went from about 4.9 to 1.8 microseconds (AArch64 under
  HVF, `port_test`).
- `/proc/vos/ports` counts `calls`, `handoffs`, and `boosts` (requests that lent a class).

## Later

- Moving receive rights in messages, if a use appears, with a collector for cycles.

User space: `<vos/port.h>` declares the calls and the structure; `user/apps/port_test.c` tests them.
