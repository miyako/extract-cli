#include "extract/buf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void ux_buf_init(ux_buf *b)
{
    b->p = NULL;
    b->n = b->cap = 0;
    b->oom = 0;
}

void ux_buf_free(ux_buf *b)
{
    free(b->p);
    ux_buf_init(b);
}

void ux_buf_reset(ux_buf *b)
{
    b->n = 0;
    if (b->p) b->p[0] = '\0';
}

int ux_buf_reserve(ux_buf *b, size_t extra)
{
    size_t want, cap;
    char *p;
    if (b->oom) return 0;
    if (extra > SIZE_MAX - b->n - 1) { b->oom = 1; return 0; }
    want = b->n + extra + 1; /* keep room for a NUL terminator */
    if (want <= b->cap) return 1;
    cap = b->cap ? b->cap : 256;
    while (cap < want) {
        if (cap > SIZE_MAX / 2) { cap = want; break; }
        cap *= 2;
    }
    p = (char *)realloc(b->p, cap);
    if (!p) { b->oom = 1; return 0; }
    b->p = p;
    b->cap = cap;
    return 1;
}

void ux_buf_put(ux_buf *b, const void *s, size_t n)
{
    if (!n || !ux_buf_reserve(b, n)) return;
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

void ux_buf_puts(ux_buf *b, const char *s) { ux_buf_put(b, s, strlen(s)); }

void ux_buf_putc(ux_buf *b, char c)
{
    if (!ux_buf_reserve(b, 1)) return;
    b->p[b->n++] = c;
    b->p[b->n] = '\0';
}

void ux_buf_repeat(ux_buf *b, char c, size_t n)
{
    if (!n || !ux_buf_reserve(b, n)) return;
    memset(b->p + b->n, c, n);
    b->n += n;
    b->p[b->n] = '\0';
}

void ux_buf_printf(ux_buf *b, const char *fmt, ...)
{
    va_list ap;
    int len;
    va_start(ap, fmt);
    len = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (len <= 0 || !ux_buf_reserve(b, (size_t)len)) return;
    va_start(ap, fmt);
    vsnprintf(b->p + b->n, (size_t)len + 1, fmt, ap);
    va_end(ap);
    b->n += (size_t)len;
}

void ux_buf_rtrim(ux_buf *b, const char *set)
{
    while (b->n && strchr(set, b->p[b->n - 1])) b->n--;
    if (b->p) b->p[b->n] = '\0';
}
