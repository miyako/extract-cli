/* diag.h - error codes and diagnostics */
#ifndef EXTRACT_DIAG_H
#define EXTRACT_DIAG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UX_OK          = 0,
    UX_E_IO        = 1, /* open/read/write failure            */
    UX_E_FMT       = 2, /* unrecognized or corrupt format     */
    UX_E_CAP       = 3, /* size/depth/timeout cap exceeded    */
    UX_E_PASSWORD  = 4, /* encrypted, wrong or missing pwd    */
    UX_E_CHARSET   = 5, /* undecodable / unknown encoding     */
    UX_E_TOKENIZER = 6, /* GGUF open/parse/encode failure     */
    UX_E_NOMEM     = 7,
    UX_E_ARGS      = 8, /* CLI usage error                    */
    UX_E_INTERNAL  = 9  /* invariant violated                 */
} ux_code;

#define UX_DETAIL_MAX 256

typedef struct {
    ux_code code;
    char    detail[UX_DETAIL_MAX]; /* lowercase, no trailing period */
    size_t  offset;                /* byte offset in input, or (size_t)-1 */
} ux_err;

typedef struct {
    ux_code code;
    size_t  page; /* page/slide/sheet index, 0 if n/a */
    char    detail[UX_DETAIL_MAX];
} ux_warning;

/* Fill err (if non-NULL) and return (int)code. printf-style detail. */
int ux_fail(ux_err *err, ux_code code, size_t offset, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 4, 5)))
#endif
    ;

/* Stable symbolic name, e.g. "E_FMT". */
const char *ux_code_name(ux_code code);

#ifdef __cplusplus
}
#endif
#endif
