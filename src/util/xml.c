#include "extract/xml.h"

#include <string.h>

#include "extract/utf.h"

static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

void ux_xml_init(ux_xml *x, const char *s, size_t n, int max_depth)
{
    size_t bom;
    memset(x, 0, sizeof *x);
    ux_buf_init(&x->text);
    ux_buf_init(&x->decoded);
    x->max_depth = max_depth > 0 ? max_depth : 256;
    {
        ux_charset cs = ux_sniff_bom((const uint8_t *)s, n, &bom);
        if (cs == UX_CS_UTF8) { s += bom; n -= bom; }
        else if (cs != UX_CS_UNKNOWN || (n >= 4 && s[0] == '<' && s[1] == 0) || (n >= 4 && s[0] == 0 && s[1] == '<')) {
            ux_decode_text(&x->decoded, (const uint8_t *)s, n, cs, NULL);
            s = x->decoded.p ? x->decoded.p : "";
            n = x->decoded.n;
        }
    }
    x->s = s;
    x->n = n;
}

void ux_xml_free(ux_xml *x)
{
    ux_buf_free(&x->text);
    ux_buf_free(&x->decoded);
}

/* Decode entities in s[0..n) into out. */
static void decode(ux_buf *out, const char *s, size_t n)
{
    size_t i = 0, run = 0;
    while (i < n) {
        if (s[i] != '&' && s[i] != '\r') { i++; run++; continue; }
        if (run) ux_buf_put(out, s + i - run, run);
        run = 0;
        if (s[i] == '\r') { /* XML end-of-line handling: CR LF and CR become LF */
            if (!(i + 1 < n && s[i + 1] == '\n')) ux_buf_putc(out, '\n');
            i++;
            continue;
        }
        {
            size_t j = i + 1;
            while (j < n && j - i < 12 && s[j] != ';') j++;
            if (j < n && s[j] == ';') {
                const char *e = s + i + 1;
                size_t el = j - i - 1;
                if (el == 3 && !memcmp(e, "amp", 3)) ux_buf_putc(out, '&');
                else if (el == 2 && !memcmp(e, "lt", 2)) ux_buf_putc(out, '<');
                else if (el == 2 && !memcmp(e, "gt", 2)) ux_buf_putc(out, '>');
                else if (el == 4 && !memcmp(e, "quot", 4)) ux_buf_putc(out, '"');
                else if (el == 4 && !memcmp(e, "apos", 4)) ux_buf_putc(out, '\'');
                else if (el >= 2 && e[0] == '#') {
                    unsigned long v = 0;
                    size_t k = 1;
                    int hex = 0, ok = 1;
                    if (e[1] == 'x' || e[1] == 'X') { hex = 1; k = 2; }
                    if (k >= el) ok = 0;
                    for (; k < el && ok; k++) {
                        char c = e[k];
                        if (c >= '0' && c <= '9') v = v * (hex ? 16 : 10) + (unsigned long)(c - '0');
                        else if (hex && c >= 'a' && c <= 'f') v = v * 16 + (unsigned long)(c - 'a' + 10);
                        else if (hex && c >= 'A' && c <= 'F') v = v * 16 + (unsigned long)(c - 'A' + 10);
                        else ok = 0;
                        if (v > 0x10FFFF) ok = 0;
                    }
                    if (ok && v) ux_utf8_put(out, (uint32_t)v);
                    else if (!ok) ux_buf_put(out, s + i, j + 1 - i);
                } else {
                    ux_buf_put(out, s + i, j + 1 - i); /* unknown entity: literal */
                }
                i = j + 1;
                continue;
            }
        }
        ux_buf_putc(out, '&');
        i++;
    }
    if (run) ux_buf_put(out, s + i - run, run);
}

static void set_name(ux_xml *x, const char *q, size_t qn)
{
    const char *c = memchr(q, ':', qn);
    x->qname = q;
    x->qname_len = qn;
    if (c) {
        x->name = c + 1;
        x->name_len = qn - (size_t)(c + 1 - q);
    } else {
        x->name = q;
        x->name_len = qn;
    }
}

int ux_xml_next(ux_xml *x)
{
    const char *s = x->s;
    size_t n = x->n;
    if (x->pending_end) {
        x->pending_end = 0;
        x->depth--;
        x->empty = 0;
        return UX_XML_END;
    }
    for (;;) {
        size_t i = x->pos;
        if (i >= n) return UX_XML_EOF;
        if (s[i] != '<') {
            size_t j = i;
            while (j < n && s[j] != '<') j++;
            ux_buf_reset(&x->text);
            decode(&x->text, s + i, j - i);
            x->pos = j;
            if (x->depth == 0) continue; /* whitespace outside the root */
            return UX_XML_TEXT;
        }
        if (i + 3 < n && s[i + 1] == '!' && s[i + 2] == '-' && s[i + 3] == '-') {
            size_t j = i + 4;
            while (j + 2 < n && !(s[j] == '-' && s[j + 1] == '-' && s[j + 2] == '>')) j++;
            x->pos = j + 3 <= n ? j + 3 : n;
            continue;
        }
        if (i + 8 < n && !memcmp(s + i, "<![CDATA[", 9)) {
            size_t j = i + 9;
            while (j + 2 < n && !(s[j] == ']' && s[j + 1] == ']' && s[j + 2] == '>')) j++;
            ux_buf_reset(&x->text);
            ux_buf_put(&x->text, s + i + 9, (j < n ? j : n) - (i + 9));
            x->pos = j + 3 <= n ? j + 3 : n;
            return UX_XML_TEXT;
        }
        if (i + 1 < n && s[i + 1] == '?') {
            size_t j = i + 2;
            while (j + 1 < n && !(s[j] == '?' && s[j + 1] == '>')) j++;
            x->pos = j + 2 <= n ? j + 2 : n;
            continue;
        }
        if (i + 1 < n && s[i + 1] == '!') { /* DOCTYPE, possibly with an internal subset */
            size_t j = i + 2;
            int br = 0;
            while (j < n && (s[j] != '>' || br > 0)) {
                if (s[j] == '[') br++;
                else if (s[j] == ']') br--;
                j++;
            }
            x->pos = j < n ? j + 1 : n;
            continue;
        }
        {
            size_t j = i + 1, ns;
            int closing = 0;
            if (j < n && s[j] == '/') { closing = 1; j++; }
            ns = j;
            while (j < n && !is_ws(s[j]) && s[j] != '>' && s[j] != '/') j++;
            if (j == ns) return UX_XML_ERROR;
            set_name(x, s + ns, j - ns);
            if (closing) {
                while (j < n && s[j] != '>') j++;
                x->pos = j < n ? j + 1 : n;
                if (x->depth > 0) x->depth--;
                x->empty = 0;
                return UX_XML_END;
            }
            x->attrs = s + j;
            while (j < n && s[j] != '>') {
                if (s[j] == '"' || s[j] == '\'') {
                    char q = s[j++];
                    while (j < n && s[j] != q) j++;
                }
                if (j < n) j++;
            }
            if (j >= n) return UX_XML_ERROR;
            x->attrs_len = (size_t)(s + j - x->attrs);
            x->empty = x->attrs_len && x->attrs[x->attrs_len - 1] == '/';
            if (x->empty) x->attrs_len--;
            x->pos = j + 1;
            if (++x->depth > x->max_depth) return UX_XML_ERROR;
            if (x->empty) x->pending_end = 1;
            return UX_XML_START;
        }
    }
}

int ux_xml_is(const ux_xml *x, const char *local)
{
    size_t n = strlen(local);
    return x->name_len == n && memcmp(x->name, local, n) == 0;
}

static int find_attr(const ux_xml *x, const char *want, int qualified, ux_buf *out)
{
    const char *a = x->attrs;
    size_t n = x->attrs_len, i = 0, wl = strlen(want);
    while (i < n) {
        size_t ks, ke;
        while (i < n && is_ws(a[i])) i++;
        ks = i;
        while (i < n && a[i] != '=' && !is_ws(a[i])) i++;
        ke = i;
        while (i < n && is_ws(a[i])) i++;
        if (i >= n || a[i] != '=') { i++; continue; }
        i++;
        while (i < n && is_ws(a[i])) i++;
        if (i < n && (a[i] == '"' || a[i] == '\'')) {
            char q = a[i++];
            size_t vs = i;
            const char *k = a + ks;
            size_t kl = ke - ks;
            while (i < n && a[i] != q) i++;
            if (qualified != 1) {
                const char *c = memchr(k, ':', kl);
                if (c && !(kl > 6 && !memcmp(k, "xmlns:", 6))) { kl -= (size_t)(c + 1 - k); k = c + 1; }
                else if (qualified == 2) kl = 0; /* prefixed names only */
            }
            if (kl == wl && !memcmp(k, want, wl)) {
                if (out) {
                    ux_buf_reset(out);
                    decode(out, a + vs, i - vs);
                    if (!ux_buf_reserve(out, 1)) return 0;
                    out->p[out->n] = '\0';
                }
                return 1;
            }
            i++;
        }
    }
    return 0;
}

int ux_xml_attr(const ux_xml *x, const char *local, ux_buf *out) { return find_attr(x, local, 0, out); }
int ux_xml_qattr(const ux_xml *x, const char *qname, ux_buf *out) { return find_attr(x, qname, 1, out); }
int ux_xml_pattr(const ux_xml *x, const char *local, ux_buf *out) { return find_attr(x, local, 2, out); }

void ux_xml_skip(ux_xml *x)
{
    int target = x->depth - 1, ev;
    if (x->empty) { ux_xml_next(x); return; }
    while ((ev = ux_xml_next(x)) != UX_XML_EOF && ev != UX_XML_ERROR)
        if (ev == UX_XML_END && x->depth == target) return;
}
