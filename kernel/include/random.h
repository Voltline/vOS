// FILE: kernel/include/random.h
// Kernel random number generator (ChaCha20 seeded from timer jitter; see random.c)

#pragma once

#include "common.h"

void random_bytes(void *buf, size_t len);
void random_mix(const void *buf, size_t len);
