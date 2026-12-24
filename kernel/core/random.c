// FILE: kernel/core/random.c
// ChaCha20-based random number generator, seeded with the rng-seed that QEMU places in the
// device tree plus timer jitter

#include "random.h"
#include "smp.h"
#include "syscall.h"

static struct spinlock random_lock = SPINLOCK_INIT("random");
static uint32_t key[8];
static uint64_t block_counter;

static inline uint32_t rotl(uint32_t x, int n)
{
    return (x << n) | (x >> (32 - n));
}

#define QUARTER(a, b, c, d)                    \
    do {                                       \
        a += b; d = rotl(d ^ a, 16);           \
        c += d; b = rotl(b ^ c, 12);           \
        a += b; d = rotl(d ^ a, 8);            \
        c += d; b = rotl(b ^ c, 7);            \
    } while (0)

static void chacha_block(uint32_t out[16])
{
    uint64_t t = arch_time();
    uint32_t in[16] = {
        0x61707865, 0x3320646e, 0x79622d32, 0x6b206574,
        key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
        (uint32_t)block_counter, (uint32_t)(block_counter >> 32), (uint32_t)t, (uint32_t)(t >> 32),
    };
    block_counter++;
    uint32_t x[16];
    memcpy(x, in, sizeof(x));
    for (int i = 0; i < 10; i++) {
        QUARTER(x[0], x[4], x[8], x[12]);
        QUARTER(x[1], x[5], x[9], x[13]);
        QUARTER(x[2], x[6], x[10], x[14]);
        QUARTER(x[3], x[7], x[11], x[15]);
        QUARTER(x[0], x[5], x[10], x[15]);
        QUARTER(x[1], x[6], x[11], x[12]);
        QUARTER(x[2], x[7], x[8], x[13]);
        QUARTER(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++) {
        out[i] = x[i] + in[i];
    }
}

// Replace the key so that earlier output cannot be recovered from the current state.
static void rekey(void)
{
    uint32_t block[16];
    chacha_block(block);
    memcpy(key, block, sizeof(key));
}

void random_mix(const void *buf, size_t len)
{
    const uint8_t *in = (const uint8_t *)buf;
    spin_lock(&random_lock);
    for (size_t i = 0; i < len; i++) {
        ((uint8_t *)key)[i % sizeof(key)] ^= in[i];
        if (i % sizeof(key) == sizeof(key) - 1 || i + 1 == len) {
            rekey();
        }
    }
    spin_unlock(&random_lock);
}

void random_bytes(void *buf, size_t len)
{
    uint8_t *out = (uint8_t *)buf;
    spin_lock(&random_lock);
    while (len > 0) {
        uint32_t block[16];
        chacha_block(block);
        size_t n = len < sizeof(block) ? len : sizeof(block);
        memcpy(out, block, n);
        out += n;
        len -= n;
    }
    rekey();
    spin_unlock(&random_lock);
}
