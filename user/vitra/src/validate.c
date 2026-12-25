// validate.c - reports misuse on stderr when the device validates ($VITRA_VALIDATE=1)
#include "internal.h"

#include <stdarg.h>
#include <stdio.h>

void vt_warn(const vitra_device *dev, const char *call, const char *fmt, ...)
{
    if (dev && !dev->validate) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "vitra: %s: ", call);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
