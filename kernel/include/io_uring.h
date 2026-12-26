// FILE: kernel/include/io_uring.h
// io_uring (Phase 24 step 7): Linux's ABI for a subset of operations, without SQPOLL.

#pragma once

#include "common.h"

#define IORING_SETUP_CQSIZE (1U << 3)
#define IORING_SETUP_CLAMP  (1U << 4)

#define IORING_FEAT_SINGLE_MMAP   (1U << 0)
#define IORING_FEAT_NODROP        (1U << 1)
#define IORING_FEAT_SUBMIT_STABLE (1U << 2)
#define IORING_FEAT_RW_CUR_POS    (1U << 3)

#define IORING_ENTER_GETEVENTS (1U << 0)
#define IORING_SQ_CQ_OVERFLOW  (1U << 1)
#define IORING_TIMEOUT_ABS     (1U << 0)
#define IOSQE_ASYNC            (1U << 4)

#define IORING_OFF_SQ_RING 0ULL
#define IORING_OFF_CQ_RING 0x8000000ULL
#define IORING_OFF_SQES    0x10000000ULL

enum {
    IORING_OP_NOP = 0,
    IORING_OP_READV = 1,
    IORING_OP_WRITEV = 2,
    IORING_OP_FSYNC = 3,
    IORING_OP_POLL_ADD = 6,
    IORING_OP_TIMEOUT = 11,
    IORING_OP_ACCEPT = 13,
    IORING_OP_OPENAT = 18,
    IORING_OP_CLOSE = 19,
    IORING_OP_READ = 22,
    IORING_OP_WRITE = 23,
    IORING_OP_SEND = 26,
    IORING_OP_RECV = 27,
};

struct io_uring_sqe {
    uint8_t opcode;
    uint8_t flags;
    uint16_t ioprio;
    int32_t fd;
    uint64_t off;  // Or addr2 (accept's address length)
    uint64_t addr;
    uint32_t len;
    uint32_t op_flags; // rw_flags, poll32_events, timeout_flags, open_flags, accept_flags, msg_flags
    uint64_t user_data;
    uint16_t buf_index;
    uint16_t personality;
    int32_t file_index;
    uint64_t addr3;
    uint64_t pad;
};
_Static_assert(sizeof(struct io_uring_sqe) == 64, "io_uring_sqe is 64 bytes");

struct io_uring_cqe {
    uint64_t user_data;
    int32_t res;
    uint32_t flags;
};

struct io_sqring_offsets {
    uint32_t head, tail, ring_mask, ring_entries, flags, dropped, array, resv1;
    uint64_t user_addr;
};

struct io_cqring_offsets {
    uint32_t head, tail, ring_mask, ring_entries, overflow, cqes, flags, resv1;
    uint64_t user_addr;
};

struct io_uring_params {
    uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle, features, wq_fd;
    uint32_t resv[3];
    struct io_sqring_offsets sq_off;
    struct io_cqring_offsets cq_off;
};
_Static_assert(sizeof(struct io_uring_params) == 120, "io_uring_params is 120 bytes");

long sys_io_uring_setup(uint32_t entries, vaddr_t params_va);
long sys_io_uring_enter(int fd, uint32_t to_submit, uint32_t min_complete, uint32_t flags);
// One operation, run in the submitter's context (kernel/core/syscall.c)
long io_uring_do_op(const struct io_uring_sqe *sqe);
