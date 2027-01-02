// FILE: kernel/common.c
// vOS freestanding memory, string, and formatted console I/O routines

#include "common.h"
#include "format.h"
#include "kasan.h"
#include "syscall.h"

void *memcpy(void *dst, const void *src, size_t n)
{
    kasan_check_range(dst, n, true, (uintptr_t)__builtin_return_address(0));
    kasan_check_range(src, n, false, (uintptr_t)__builtin_return_address(0));
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void *memset(void *buf, int c, size_t n)
{
    kasan_check_range(buf, n, true, (uintptr_t)__builtin_return_address(0));
    uint8_t *p = (uint8_t *)buf;
    while (n--) {
        *p++ = (uint8_t)c;
    }
    return buf;
}

void *memmove(void *dst, const void *src, size_t n)
{
    kasan_check_range(dst, n, true, (uintptr_t)__builtin_return_address(0));
    kasan_check_range(src, n, false, (uintptr_t)__builtin_return_address(0));
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (n--) {
            *d++ = *s++;
        }
    } else {
        while (n--) {
            d[n] = s[n];
        }
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (x[i] != y[i]) {
            return x[i] - y[i];
        }
    }
    return 0;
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
    arch_console_putc(ch);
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

// Writes `value` in `base` backwards from the end of buf; returns the first digit
static char *format_uint(char *end, uint64_t value, unsigned base)
{
    static const char digits[] = "0123456789abcdef";
    char *p = end;
    do {
        *--p = digits[value % base];
        value /= base;
    } while (value);
    return p;
}

// Prints `len` characters of s padded to `width`: on the left with spaces, or zeros after
// any sign when zero_pad is set, or on the right with spaces when left is set
static void print_padded(const char *s, int len, int width, bool left, bool zero_pad)
{
    int pad = width > len ? width - len : 0;
    if (left) {
        for (int i = 0; i < len; i++) putchar(s[i]);
        while (pad--) putchar(' ');
        return;
    }
    if (zero_pad && len > 0 && s[0] == '-') {
        putchar('-');
        s++;
        len--;
    }
    while (pad--) putchar(zero_pad ? '0' : ' ');
    for (int i = 0; i < len; i++) putchar(s[i]);
}

// Supported: %%, %c, %s, %d, %i, %u, %x, %p, with the flags '-' and '0', a field width (digits
// or '*'), and the lengths l, ll, z. %p is always "0x" and 16 hex digits.
int printf(const char *fmt, ...)
{
    int count = 0;
    va_list vargs;
    va_start(vargs, fmt);

    while (*fmt) {
        if (*fmt != '%') {
            putchar(*fmt++);
            continue;
        }
        const char *spec = fmt++;
        bool left = false, zero_pad = false;
        for (;; fmt++) {
            if (*fmt == '-') left = true;
            else if (*fmt == '0') zero_pad = true;
            else break;
        }
        int width = 0;
        if (*fmt == '*') {
            width = va_arg(vargs, int);
            if (width < 0) { left = true; width = -width; }
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        bool is_long = false;
        if (*fmt == 'l') {
            is_long = true;
            fmt++;
            if (*fmt == 'l') fmt++;
        } else if (*fmt == 'z') {
            is_long = true;
            fmt++;
        }

        char buf[24];
        char *end = buf + sizeof(buf);
        switch (*fmt) {
        case '\0':
            putchar('%');
            goto end;
        case '%':
            putchar('%');
            break;
        case 'c': {
            char ch = (char)va_arg(vargs, int);
            print_padded(&ch, 1, width, left, false);
            count++;
            break;
        }
        case 's': {
            const char *str = va_arg(vargs, const char *);
            if (!str) str = "(null)";
            int len = 0;
            while (str[len]) len++;
            print_padded(str, len, width, left, false);
            count++;
            break;
        }
        case 'd':
        case 'i': {
            int64_t value = is_long ? va_arg(vargs, int64_t) : (int64_t)va_arg(vargs, int32_t);
            // Magnitude in unsigned arithmetic, so INT64_MIN does not overflow
            uint64_t magnitude = value < 0 ? (uint64_t)(-(value + 1)) + 1 : (uint64_t)value;
            char *p = format_uint(end, magnitude, 10);
            if (value < 0) *--p = '-';
            print_padded(p, (int)(end - p), width, left, zero_pad && !left);
            count++;
            break;
        }
        case 'u':
        case 'x': {
            uint64_t value = is_long ? va_arg(vargs, uint64_t) : (uint64_t)va_arg(vargs, uint32_t);
            char *p = format_uint(end, value, *fmt == 'x' ? 16 : 10);
            print_padded(p, (int)(end - p), width, left, zero_pad && !left);
            count++;
            break;
        }
        case 'p': {
            uintptr_t ptr = (uintptr_t)va_arg(vargs, void *);
            char *p = format_uint(end, (uint64_t)ptr, 16);
            puts("0x");
            for (int i = (int)(end - p); i < 16; i++) putchar('0');
            print_padded(p, (int)(end - p), 0, false, false);
            count++;
            break;
        }
        default:
            // Unknown: print the conversion as written
            while (spec <= fmt) putchar(*spec++);
            break;
        }
        fmt++;
    }

end:
    va_end(vargs);
    return count;
}
