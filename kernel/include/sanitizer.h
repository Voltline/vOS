// FILE: kernel/include/sanitizer.h
// Kernel sanitizer status and runtime hooks (SSP, UBSAN, KFENCE).

#pragma once

#include "common.h"

// Stack protector (kernel/mm/ssp.c)
void ssp_init(void);
bool ssp_is_enabled(void);
bool ssp_canary_randomized(void);

// UndefinedBehaviorSanitizer (kernel/mm/ubsan.c)
bool ubsan_is_enabled(void);
uint64_t ubsan_report_count(void);
void ubsan_test_begin(void);
uint64_t ubsan_test_end(void);

// /proc/vos/sanitizers interface (kernel/mm/sanitizer_test.c)
size_t sanitizer_proc_status(char *buf, size_t cap);
ssize_t sanitizer_proc_command(const char *cmd, size_t len);
