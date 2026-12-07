/* yamlw.h - streaming YAML 1.2 block-style writer */
#ifndef EXTRACT_YAMLW_H
#define EXTRACT_YAMLW_H

#include "buf.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UX_YW_MAX_DEPTH 64

typedef struct {
    int type; /* '{' or '[' */
    size_t count;
    size_t indent;
    int first_map_key;
} ux_yw_frame;

typedef struct {
    ux_buf *out;
    int depth;
    int after_key;
    int line_start;
    int overflow;
    ux_yw_frame stack[UX_YW_MAX_DEPTH];
} ux_yw;

void ux_yw_init(ux_yw *w, ux_buf *out, int indent);
void ux_yw_obj(ux_yw *w);
void ux_yw_obj_end(ux_yw *w);
void ux_yw_arr(ux_yw *w);
void ux_yw_arr_end(ux_yw *w);
void ux_yw_key(ux_yw *w, const char *key);
void ux_yw_str(ux_yw *w, const char *s, size_t n);
void ux_yw_cstr(ux_yw *w, const char *s);
void ux_yw_int(ux_yw *w, long long v);
void ux_yw_uint(ux_yw *w, unsigned long long v);
void ux_yw_bool(ux_yw *w, int v);
void ux_yw_raw(ux_yw *w, const char *literal);
void ux_yw_null(ux_yw *w);
void ux_yw_ref(ux_yw *w, const char *ref);

#ifdef __cplusplus
}
#endif
#endif
