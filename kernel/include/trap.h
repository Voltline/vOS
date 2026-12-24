// FILE: kernel/include/trap.h
// Traps, the timer, and time since boot; the trap frame itself is in arch_impl.h

#pragma once

#include "arch.h"

#define NSEC_PER_MSEC  1000000UL

void timer_init(void);
uint64_t timer_ticks(void);
uint64_t monotonic_ns(void); // Time since boot; the unit of all sleep deadlines
