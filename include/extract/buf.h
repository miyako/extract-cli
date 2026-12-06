/* buf.h - growable byte buffer used by serializers and decoders */
#ifndef EXTRACT_BUF_H
#define EXTRACT_BUF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char  *p;
    size_t n, cap;
    int    oom; /* sticky allocation failure flag */
} ux_buf;

void ux_buf_init(ux_buf *b);
void ux_buf_free(ux_buf *b);
void ux_buf_reset(ux_buf *b);
int  ux_buf_reserve(ux_buf *b, size_t extra);
void ux_buf_put(ux_buf *b, const void *s, size_t n);
void ux_buf_puts(ux_buf *b, const char *s);
void ux_buf_putc(ux_buf *b, char c);
void ux_buf_repeat(ux_buf *b, char c, size_t n);
void ux_buf_printf(ux_buf *b, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
/* Remove trailing bytes found in set. */
void ux_buf_rtrim(ux_buf *b, const char *set);

#ifdef __cplusplus
}
#endif
#endif
