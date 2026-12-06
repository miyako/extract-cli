#include "extract/jsonw.h"

#include <stdio.h>
#include <string.h>

#include "extract/utf.h"

void ux_json_escape(ux_buf *b, const char *str, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    const uint8_t *s = (const uint8_t *)str;
    size_t i = 0, run = 0;
    ux_buf_putc(b, '"');
    while (i < n) {
        uint8_t c = s[i];
        if (c >= 0x20 && c < 0x80 && c != '"' && c != '\\') { i++; run++; continue; }
        if (run) { ux_buf_put(b, s + i - run, run); run = 0; }
        if (c >= 0x80) {
            uint32_t cp;
            size_t k = ux_utf8_next(s + i, n - i, &cp);
            if (cp == UX_REPLACEMENT && k == 1) ux_utf8_put(b, UX_REPLACEMENT);
            else ux_buf_put(b, s + i, k);
            i += k;
            continue;
        }
        switch (c) {
        case '"': ux_buf_put(b, "\\\"", 2); break;
        case '\\': ux_buf_put(b, "\\\\", 2); break;
        case '\n': ux_buf_put(b, "\\n", 2); break;
        case '\r': ux_buf_put(b, "\\r", 2); break;
        case '\t': ux_buf_put(b, "\\t", 2); break;
        case '\b': ux_buf_put(b, "\\b", 2); break;
        case '\f': ux_buf_put(b, "\\f", 2); break;
        default: {
            char e[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
            ux_buf_put(b, e, 6);
        }
        }
        i++;
    }
    if (run) ux_buf_put(b, s + i - run, run);
    ux_buf_putc(b, '"');
}

void ux_jw_init(ux_jw *w, ux_buf *out, int indent)
{
    memset(w, 0, sizeof *w);
    w->out = out;
    w->indent = indent;
}

static void newline(ux_jw *w)
{
    if (!w->indent) return;
    ux_buf_putc(w->out, '\n');
    ux_buf_repeat(w->out, ' ', (size_t)(w->indent * w->depth));
}

/* Emit separator before a value or key. */
static void pre_value(ux_jw *w)
{
    if (w->after_key) { w->after_key = 0; return; }
    if (w->depth > 0) {
        if (w->count[w->depth - 1]) ux_buf_putc(w->out, ',');
        w->count[w->depth - 1] = 1;
        newline(w);
    }
}

static void open(ux_jw *w, char c)
{
    pre_value(w);
    ux_buf_putc(w->out, c);
    if (w->depth >= UX_JW_MAX_DEPTH) { w->overflow = 1; return; }
    w->count[w->depth++] = 0;
}

static void close_(ux_jw *w, char c)
{
    int had;
    if (w->depth == 0) { w->overflow = 1; return; }
    had = w->count[w->depth - 1];
    w->depth--;
    if (had) newline(w);
    ux_buf_putc(w->out, c);
}

void ux_jw_obj(ux_jw *w) { open(w, '{'); }
void ux_jw_obj_end(ux_jw *w) { close_(w, '}'); }
void ux_jw_arr(ux_jw *w) { open(w, '['); }
void ux_jw_arr_end(ux_jw *w) { close_(w, ']'); }

void ux_jw_key(ux_jw *w, const char *key)
{
    pre_value(w);
    ux_json_escape(w->out, key, strlen(key));
    ux_buf_puts(w->out, w->indent ? ": " : ":");
    w->after_key = 1;
}

void ux_jw_str(ux_jw *w, const char *s, size_t n)
{
    pre_value(w);
    ux_json_escape(w->out, s ? s : "", s ? n : 0);
}

void ux_jw_cstr(ux_jw *w, const char *s)
{
    if (!s) { ux_jw_null(w); return; }
    ux_jw_str(w, s, strlen(s));
}

void ux_jw_int(ux_jw *w, long long v)
{
    pre_value(w);
    ux_buf_printf(w->out, "%lld", v);
}

void ux_jw_uint(ux_jw *w, unsigned long long v)
{
    pre_value(w);
    ux_buf_printf(w->out, "%llu", v);
}

void ux_jw_bool(ux_jw *w, int v)
{
    pre_value(w);
    ux_buf_puts(w->out, v ? "true" : "false");
}

void ux_jw_raw(ux_jw *w, const char *literal)
{
    pre_value(w);
    ux_buf_puts(w->out, literal);
}

void ux_jw_null(ux_jw *w)
{
    pre_value(w);
    ux_buf_puts(w->out, "null");
}

void ux_jw_ref(ux_jw *w, const char *ref)
{
    ux_jw_obj(w);
    ux_jw_key(w, "$ref");
    ux_jw_cstr(w, ref);
    ux_jw_obj_end(w);
}
