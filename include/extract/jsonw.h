/* jsonw.h - streaming JSON writer with correct escaping */
#ifndef EXTRACT_JSONW_H
#define EXTRACT_JSONW_H

#include <stddef.h>
#include <stdint.h>
#include "buf.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UX_JW_MAX_DEPTH 64

typedef struct {
    ux_buf *out;
    int     indent;  /* spaces per level, 0 = compact */
    int     depth;
    int     overflow;
    uint8_t count[UX_JW_MAX_DEPTH]; /* 0 = no element yet at this level */
    uint8_t after_key;
} ux_jw;

void ux_jw_init(ux_jw *w, ux_buf *out, int indent);
void ux_jw_obj(ux_jw *w);
void ux_jw_obj_end(ux_jw *w);
void ux_jw_arr(ux_jw *w);
void ux_jw_arr_end(ux_jw *w);
void ux_jw_key(ux_jw *w, const char *key);
void ux_jw_str(ux_jw *w, const char *s, size_t n);
void ux_jw_cstr(ux_jw *w, const char *s); /* NULL writes null */
void ux_jw_int(ux_jw *w, long long v);
void ux_jw_uint(ux_jw *w, unsigned long long v);
void ux_jw_bool(ux_jw *w, int v);
void ux_jw_null(ux_jw *w);
void ux_jw_raw(ux_jw *w, const char *literal); /* a pre-formatted number */
/* {"$ref": ref} */
void ux_jw_ref(ux_jw *w, const char *ref);

/* Append s as a JSON string literal (with quotes) to b. */
void ux_json_escape(ux_buf *b, const char *s, size_t n);

#ifdef __cplusplus
}
#endif
#endif
