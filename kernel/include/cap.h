// FILE: kernel/include/cap.h
// Capsicum-style capability rights on open file descriptors (Phase 24 step 8)

#pragma once

#include "common.h"

#define CAP_READ         (1ULL << 0)
#define CAP_WRITE        (1ULL << 1)
#define CAP_SEEK         (1ULL << 2)
#define CAP_FSTAT        (1ULL << 3)
#define CAP_FSTATFS      (1ULL << 4)
#define CAP_FTRUNCATE    (1ULL << 5)
#define CAP_FSYNC        (1ULL << 6)
#define CAP_FCHMOD       (1ULL << 7)
#define CAP_FCHOWN       (1ULL << 8)
#define CAP_FUTIMES      (1ULL << 9)
#define CAP_FCHDIR       (1ULL << 10)
#define CAP_LOOKUP       (1ULL << 11)
#define CAP_CREATE       (1ULL << 12)
#define CAP_UNLINKAT     (1ULL << 13)
#define CAP_RENAMEAT     (1ULL << 14)
#define CAP_IOCTL        (1ULL << 15)
#define CAP_FCNTL        (1ULL << 16)
#define CAP_FLOCK        (1ULL << 17)
#define CAP_EVENT        (1ULL << 18)
#define CAP_MMAP_R       (1ULL << 19)
#define CAP_MMAP_W       (1ULL << 20)
#define CAP_MMAP_X       (1ULL << 21)
#define CAP_BIND         (1ULL << 22)
#define CAP_CONNECT      (1ULL << 23)
#define CAP_LISTEN       (1ULL << 24)
#define CAP_ACCEPT       (1ULL << 25)
#define CAP_GETSOCKNAME  (1ULL << 26)
#define CAP_SOCKOPT      (1ULL << 27)

#define CAP_ALL          ((1ULL << 28) - 1ULL)

#define CAP_MMAP         (CAP_MMAP_R | CAP_MMAP_W)
#define CAP_MMAP_RW      (CAP_MMAP_R | CAP_MMAP_W)
#define CAP_MMAP_RWX     (CAP_MMAP_R | CAP_MMAP_W | CAP_MMAP_X)

#define CAP_DIR_RO       (CAP_READ | CAP_SEEK | CAP_FSTAT | CAP_LOOKUP | CAP_EVENT)
#define CAP_FILE_RO      (CAP_READ | CAP_SEEK | CAP_FSTAT | CAP_MMAP_R | CAP_EVENT)
#define CAP_SOCKET_RW    (CAP_READ | CAP_WRITE | CAP_FSTAT | CAP_EVENT | CAP_GETSOCKNAME | CAP_SOCKOPT)
