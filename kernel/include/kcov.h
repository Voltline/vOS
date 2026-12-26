// FILE: kernel/include/kcov.h
// kcov: per-thread kernel PC coverage collection exposed via /dev/kcov.

#pragma once

#include "common.h"

#define KCOV_INIT_TRACE  0x80086301UL // _IOR('c', 1, unsigned long)
#define KCOV_ENABLE      0x00006364UL // _IO('c', 100)
#define KCOV_DISABLE     0x00006365UL // _IO('c', 101)
#define KCOV_TRACE_PC    0UL

struct process;
struct vnode_ops;

void kcov_init(void);
const struct vnode_ops *kcov_dev_ops(void);
void kcov_task_exit(struct process *p);
bool kcov_is_enabled(void);
