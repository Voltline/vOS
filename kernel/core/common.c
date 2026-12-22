// FILE: kernel/common.c
// vOS freestanding memory, string, and formatted console I/O routines

#include "common.h"
#include "format.h"
#include "syscall.h"

void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void *memset(void *buf, int c, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    while (n--) {
        *p++ = (uint8_t)c;
    }
    return buf;
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;
    while (*src) {
        *d++ = *src++;
    }
    *d = '\0';
    return dst;
}

int strcmp(const char *s1, const char *s2)
{
    while (*s1 && *s2) {
        if (*s1 != *s2) {
            break;
        }
        s1++;
        s2++;
    }
    return *(const unsigned char *)s1 - *(const unsigned char *)s2;
}

void putchar(char ch)
{
    sbi_call((long)(unsigned char)ch, 0, 0, 0, 0, 0, 0, 1); // Legacy SBI Console Putchar
}

void puts(const char *s)
{
    while (*s) {
        putchar(*s++);
    }
}

void debug_puts(const char *s)
{
    puts(GREEN);
    puts(s);
    putchar('\n');
    puts(CLEAR);
}

static void print_uint(uint64_t value)
{
    uint64_t divisor = 1;
    while (value / divisor > 9) {
        divisor *= 10;
    }
    while (divisor > 0) {
        putchar((char)('0' + value / divisor));
        value %= divisor;
        divisor /= 10;
    }
}

static void print_int(int64_t value)
{
    uint64_t magnitude;
    if (value < 0) {
        putchar('-');
        // Compute magnitude in unsigned arithmetic to avoid INT64_MIN overflow.
        magnitude = (uint64_t)(-(value + 1)) + 1;
    } else {
        magnitude = (uint64_t)value;
    }
    print_uint(magnitude);
}

static void print_hex(uint64_t value, int nibbles)
{
    static const char hex_digits[] = "0123456789abcdef";
    for (int i = nibbles - 1; i >= 0; i--) {
        int nibble = (int)((value >> (i * 4)) & 0xf);
        putchar(hex_digits[nibble]);
    }
}

// Supported specifiers: %%, %s, %c, %d, %u, %x, %ld, %lu, %lx, %p
int printf(const char *fmt, ...)
{
    int count = 0;
    va_list vargs;
    va_start(vargs, fmt);

    while (*fmt) {
        if (*fmt == '%') {
            fmt++;
            bool is_long = false;
            if (*fmt == 'l') {
                is_long = true;
                fmt++;
            }

            switch (*fmt) {
            case '\0':
                putchar('%');
                goto end;
            case '%':
                putchar('%');
                break;
            case 'c': {
                int ch = va_arg(vargs, int);
                putchar((char)ch);
                count++;
                break;
            }
            case 's': {
                const char *s = va_arg(vargs, const char *);
                puts(s ? s : "(null)");
                count++;
                break;
            }
            case 'd': {
                int64_t value = is_long ? va_arg(vargs, int64_t) : (int64_t)va_arg(vargs, int32_t);
                print_int(value);
                count++;
                break;
            }
            case 'u': {
                uint64_t value = is_long ? va_arg(vargs, uint64_t) : (uint64_t)va_arg(vargs, uint32_t);
                print_uint(value);
                count++;
                break;
            }
            case 'x': {
                if (is_long) {
                    uint64_t value = va_arg(vargs, uint64_t);
                    print_hex(value, 16);
                } else {
                    uint32_t value = va_arg(vargs, uint32_t);
                    print_hex((uint64_t)value, 8);
                }
                count++;
                break;
            }
            case 'p': {
                uintptr_t ptr = (uintptr_t)va_arg(vargs, void *);
                puts("0x");
                print_hex((uint64_t)ptr, 16);
                count++;
                break;
            }
            default:
                putchar('%');
                if (is_long) {
                    putchar('l');
                }
                putchar(*fmt);
                break;
            }
        } else {
            putchar(*fmt);
        }
        fmt++;
    }

end:
    va_end(vargs);
    return count;
}
