#include "extract/yamlw.h"

#include <string.h>

#include "extract/utf.h"

enum { YW_MAP = '{', YW_SEQ = '[' };

static void indent(ux_yw *w, size_t n)
{
    ux_buf_repeat(w->out, ' ', n);
    if (n) w->line_start = 0;
}

static void newline(ux_yw *w)
{
    if (!w->line_start) ux_buf_putc(w->out, '\n');
    w->line_start = 1;
}

static void yaml_string(ux_yw *w, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    const uint8_t *p = (const uint8_t *)s;
    size_t i = 0;
    ux_buf_putc(w->out, '"');
    w->line_start = 0;
    while (i < n) {
        unsigned char c = p[i];
        if (c >= 0x80) {
            uint32_t cp;
            size_t k = ux_utf8_next(p + i, n - i, &cp);
            if (cp == UX_REPLACEMENT && k == 1) {
                ux_utf8_put(w->out, UX_REPLACEMENT);
            } else if (cp <= 0x9f || (cp >= 0xfdd0 && cp <= 0xfdef) ||
                       (cp & 0xffffu) == 0xfffeu || (cp & 0xffffu) == 0xffffu) {
                char esc[10];
                size_t j, digits = cp <= 0xffff ? 4 : 8;
                esc[0] = '\\';
                esc[1] = digits == 4 ? 'u' : 'U';
                for (j = 0; j < digits; j++)
                    esc[2 + j] = hex[(cp >> ((digits - j - 1) * 4)) & 15];
                ux_buf_put(w->out, esc, 2 + digits);
            } else {
                ux_buf_put(w->out, p + i, k);
            }
            i += k;
            continue;
        }
        switch (c) {
        case '"': ux_buf_puts(w->out, "\\\""); break;
        case '\\': ux_buf_puts(w->out, "\\\\"); break;
        case '\n': ux_buf_puts(w->out, "\\n"); break;
        case '\r': ux_buf_puts(w->out, "\\r"); break;
        case '\t': ux_buf_puts(w->out, "\\t"); break;
        case '\b': ux_buf_puts(w->out, "\\b"); break;
        case '\f': ux_buf_puts(w->out, "\\f"); break;
        default:
            if (c < 0x20 || c == 0x7f) {
                char esc[] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
                ux_buf_put(w->out, esc, sizeof esc);
            } else ux_buf_putc(w->out, c);
        }
        i++;
    }
    ux_buf_putc(w->out, '"');
}

static void pre_value(ux_yw *w)
{
    if (w->depth == 0) return;
    ux_yw_frame *parent = &w->stack[w->depth - 1];
    if (parent->type == YW_MAP) {
        if (!w->after_key) { w->overflow = 1; return; }
        w->after_key = 0;
    } else {
        newline(w);
        indent(w, parent->indent);
        ux_buf_puts(w->out, "- ");
        w->line_start = 0;
        parent->count++;
    }
}

static void open(ux_yw *w, int type)
{
    size_t child_indent = 0;
    int in_sequence;
    pre_value(w);
    if (w->depth >= UX_YW_MAX_DEPTH) { w->overflow = 1; return; }
    in_sequence = w->depth > 0 && w->stack[w->depth - 1].type == YW_SEQ;
    if (w->depth > 0) {
        ux_yw_frame *parent = &w->stack[w->depth - 1];
        if (parent->type == YW_MAP) {
            child_indent = parent->indent + 2;
        } else {
            child_indent = parent->indent + 2;
        }
    }
    if (type == YW_MAP) {
        w->stack[w->depth].first_map_key = in_sequence ? 2 : 1;
    } else {
        w->stack[w->depth].first_map_key = 0;
    }
    w->stack[w->depth].type = type;
    w->stack[w->depth].indent = child_indent;
    w->stack[w->depth].count = 0;
    w->depth++;
}

static void close_(ux_yw *w, int type)
{
    ux_yw_frame *frame;
    if (w->depth == 0 || w->stack[w->depth - 1].type != type) {
        w->overflow = 1;
        return;
    }
    frame = &w->stack[w->depth - 1];
    if (frame->count == 0) {
        if (w->depth > 0 && w->depth < UX_YW_MAX_DEPTH &&
            w->depth > 1 && w->stack[w->depth - 2].type == YW_MAP) {
            ux_buf_putc(w->out, ' ');
            w->line_start = 0;
        }
        ux_buf_puts(w->out, type == YW_MAP ? "{}" : "[]");
        w->line_start = 0;
    }
    w->depth--;
    if (w->depth) newline(w);
}

void ux_yw_init(ux_yw *w, ux_buf *out, int unused_indent)
{
    (void)unused_indent;
    memset(w, 0, sizeof *w);
    w->out = out;
    w->line_start = 1;
}

void ux_yw_obj(ux_yw *w) { open(w, YW_MAP); }
void ux_yw_obj_end(ux_yw *w) { close_(w, YW_MAP); }
void ux_yw_arr(ux_yw *w) { open(w, YW_SEQ); }
void ux_yw_arr_end(ux_yw *w) { close_(w, YW_SEQ); }

void ux_yw_key(ux_yw *w, const char *key)
{
    ux_yw_frame *map;
    if (w->depth == 0 || w->stack[w->depth - 1].type != YW_MAP || w->after_key) {
        w->overflow = 1;
        return;
    }
    map = (void *)&w->stack[w->depth - 1];
    if (map->first_map_key == 1) {
        newline(w);
        indent(w, map->indent);
    } else if (map->first_map_key == 0) {
        newline(w);
        indent(w, map->indent);
    }
    map->first_map_key = 0;
    map->count++;
    yaml_string(w, key, strlen(key));
    ux_buf_putc(w->out, ':');
    w->line_start = 0;
    w->after_key = 1;
}

static void scalar_prefix(ux_yw *w)
{
    pre_value(w);
    if (w->depth > 0) {
        if (w->stack[w->depth - 1].type == YW_MAP) ux_buf_putc(w->out, ' ');
        else w->line_start = 0;
    }
}

void ux_yw_str(ux_yw *w, const char *s, size_t n)
{
    scalar_prefix(w);
    yaml_string(w, s ? s : "", s ? n : 0);
    newline(w);
}

void ux_yw_cstr(ux_yw *w, const char *s)
{
    if (s) ux_yw_str(w, s, strlen(s));
    else ux_yw_null(w);
}

void ux_yw_int(ux_yw *w, long long v)
{
    scalar_prefix(w);
    ux_buf_printf(w->out, "%lld", v);
    w->line_start = 0;
    newline(w);
}

void ux_yw_uint(ux_yw *w, unsigned long long v)
{
    scalar_prefix(w);
    ux_buf_printf(w->out, "%llu", v);
    w->line_start = 0;
    newline(w);
}

void ux_yw_bool(ux_yw *w, int v)
{
    scalar_prefix(w);
    ux_buf_puts(w->out, v ? "true" : "false");
    w->line_start = 0;
    newline(w);
}

void ux_yw_raw(ux_yw *w, const char *literal)
{
    scalar_prefix(w);
    ux_buf_puts(w->out, literal);
    w->line_start = 0;
    newline(w);
}

void ux_yw_null(ux_yw *w)
{
    scalar_prefix(w);
    ux_buf_puts(w->out, "null");
    w->line_start = 0;
    newline(w);
}

void ux_yw_ref(ux_yw *w, const char *ref)
{
    ux_yw_obj(w);
    ux_yw_key(w, "$ref");
    ux_yw_cstr(w, ref);
    ux_yw_obj_end(w);
}
