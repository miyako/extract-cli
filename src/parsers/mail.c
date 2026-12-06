/* mail.c - output shared by the e-mail parsers */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "mail.h"
#include "extract/codepage.h"
#include "extract/serializer.h"
#include "extract/utf.h"

void ux_mail_single_line(ux_buf *out, const char *s, size_t n)
{
    size_t i;
    int pend = 0, any = 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0) continue;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f' || c == 0x1C ||
            c == 0x1D || c == 0x1E || c == 0x1F) {
            pend = 1;
            continue;
        }
        /* U+0085, U+2028, U+2029 also break lines in str.split() */
        if (c == 0xC2 && i + 1 < n && (unsigned char)s[i + 1] == 0x85) { pend = 1; i++; continue; }
        if (c == 0xE2 && i + 2 < n && (unsigned char)s[i + 1] == 0x80 &&
            ((unsigned char)s[i + 2] == 0xA8 || (unsigned char)s[i + 2] == 0xA9)) { pend = 1; i += 2; continue; }
        if (pend && any) ux_buf_putc(out, ' ');
        pend = 0;
        any = 1;
        ux_buf_putc(out, (char)c);
    }
}

void ux_mail_put_name(ux_buf *out, const char *name, size_t n)
{
    size_t i;
    int special = 0;
    for (i = 0; i < n; i++)
        if (strchr("[]()<>@,:;\"\\", name[i]) && name[i]) { special = 1; break; }
    if (!special) { ux_buf_put(out, name, n); return; }
    ux_buf_putc(out, '"');
    for (i = 0; i < n; i++) {
        if (name[i] == '"' || name[i] == '\\') ux_buf_putc(out, '\\');
        ux_buf_putc(out, name[i]);
    }
    ux_buf_putc(out, '"');
}

void ux_mail_put_mailbox(ux_buf *out, const char *name, size_t nn, const char *addr, size_t an)
{
    ux_buf nm;
    ux_buf_init(&nm);
    ux_mail_single_line(&nm, name ? name : "", name ? nn : 0);
    if (nm.n) {
        ux_mail_put_name(out, nm.p, nm.n);
        if (an) {
            ux_buf_puts(out, " <");
            ux_buf_put(out, addr, an);
            ux_buf_putc(out, '>');
        }
    } else if (an) {
        ux_buf_put(out, addr, an);
    }
    ux_buf_free(&nm);
}

void ux_mail_iso_date(char *out, size_t cap, int64_t t, int off)
{
    int64_t days, secs, z, era, doe, yoe, y, doy, mp, dd, m;
    t += (int64_t)off * 60;
    days = t >= 0 ? t / 86400 : -((-t + 86399) / 86400);
    secs = t - days * 86400;
    z = days + 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    dd = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    snprintf(out, cap, "%04lld-%02lld-%02lldT%02lld:%02lld:%02lld%c%02d:%02d", (long long)y, (long long)m,
             (long long)dd, (long long)(secs / 3600), (long long)(secs / 60 % 60), (long long)(secs % 60),
             off < 0 ? '-' : '+', (off < 0 ? -off : off) / 60, (off < 0 ? -off : off) % 60);
}

void ux_mail_title(ux_doc *d, const char *s, size_t n)
{
    ux_buf b;
    ux_buf_init(&b);
    ux_mail_single_line(&b, s, n);
    if (b.n) ux_doc_add_text(d, UX_HEADING, 1, b.p, b.n);
    ux_buf_free(&b);
}

void ux_mail_field(ux_doc *d, const char *label, const char *s, size_t n)
{
    ux_buf b;
    if (!n) return;
    ux_buf_init(&b);
    ux_buf_puts(&b, label);
    ux_buf_puts(&b, ": ");
    ux_buf_put(&b, s, n);
    ux_doc_add_text(d, UX_PARAGRAPH, 0, b.p, b.n);
    ux_buf_free(&b);
}

static int blank_line(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!ux_is_space((unsigned char)s[i])) return 0;
    return 1;
}

static size_t add_para(ux_doc *d, const char *s, size_t n)
{
    while (n && ux_is_space((unsigned char)*s)) { s++; n--; }
    while (n && ux_is_space((unsigned char)s[n - 1])) n--;
    return n && ux_doc_add_text(d, UX_PARAGRAPH, 0, s, n) ? 1 : 0;
}

size_t ux_mail_text_body(ux_doc *d, const char *s, size_t n)
{
    ux_buf t;
    size_t i = 0, count = 0;
    ux_buf_init(&t);
    /* CRLF and lone CR become LF */
    for (i = 0; i < n; i++) {
        if (s[i] == '\r') {
            ux_buf_putc(&t, '\n');
            if (i + 1 < n && s[i + 1] == '\n') i++;
        } else if (s[i]) {
            ux_buf_putc(&t, s[i]);
        }
    }
    /* paragraphs end at lines holding only white space */
    {
        size_t ps = (size_t)-1, pe = 0;
        i = 0;
        for (;;) {
            size_t ls = i, le;
            while (i < t.n && t.p[i] != '\n') i++;
            le = i;
            if (blank_line(t.p + ls, le - ls)) {
                if (ps != (size_t)-1) count += add_para(d, t.p + ps, pe - ps);
                ps = (size_t)-1;
            } else {
                if (ps == (size_t)-1) ps = ls;
                pe = le;
            }
            if (i >= t.n) break;
            i++;
        }
        if (ps != (size_t)-1) count += add_para(d, t.p + ps, pe - ps);
    }
    ux_buf_free(&t);
    return count;
}

size_t ux_mail_html_body(ux_doc *d, const char *html, size_t n, const ux_parse_opts *o)
{
    ux_doc sub;
    ux_err err;
    ux_buf src, md;
    ux_ser_opts so;
    ux_parse_opts po = *o;
    size_t count = 0;
    ux_doc_init(&sub, d->arena.limit);
    ux_buf_init(&src);
    ux_buf_init(&md);
    /* the text is already UTF-8: a BOM makes the parser ignore <meta charset> */
    ux_buf_put(&src, "\xEF\xBB\xBF", 3);
    ux_buf_put(&src, html, n);
    po.charset = UX_CS_UNKNOWN;
    memset(&err, 0, sizeof err);
    if (ux_parse_html((const uint8_t *)src.p, src.n, &po, &sub, &err) == 0) {
        memset(&so, 0, sizeof so);
        so.md_raw = 1;
        if (ux_ser_md(&sub, &so, &md) == 0) count = ux_mail_text_body(d, md.p ? md.p : "", md.n);
    }
    ux_doc_free(&sub);
    ux_buf_free(&src);
    ux_buf_free(&md);
    return count;
}

/* ------------------------------------------------------- MIME helpers */

void ux_b64_decode(ux_buf *out, const char *s, size_t n)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t i;
    for (i = 0; i < n; i++) {
        int c = (unsigned char)s[i], v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+' || c == '-') v = 62;
        else if (c == '/' || c == '_') v = 63;
        else if (c == '=') break;
        else continue;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            ux_buf_putc(out, (char)((acc >> bits) & 0xFF));
        }
    }
}

static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

void ux_qp_decode(ux_buf *out, const char *s, size_t n, int q_mode)
{
    size_t i;
    for (i = 0; i < n; i++) {
        char c = s[i];
        if (c == '=' && i + 2 < n && hexv((unsigned char)s[i + 1]) >= 0 && hexv((unsigned char)s[i + 2]) >= 0) {
            ux_buf_putc(out, (char)(hexv((unsigned char)s[i + 1]) * 16 + hexv((unsigned char)s[i + 2])));
            i += 2;
        } else if (c == '=' && !q_mode) {
            /* soft line break: '=' then optional white space then a newline */
            size_t k = i + 1;
            while (k < n && (s[k] == ' ' || s[k] == '\t')) k++;
            if (k < n && s[k] == '\r') k++;
            if (k < n && s[k] == '\n') { i = k; continue; }
            if (k >= n) { i = k; continue; }
            ux_buf_putc(out, c);
        } else if (c == '_' && q_mode) {
            ux_buf_putc(out, ' ');
        } else {
            ux_buf_putc(out, c);
        }
    }
}

static void put_raw(ux_buf *out, const char *s, size_t n, int cp)
{
    if (ux_utf8_valid((const uint8_t *)s, n)) ux_utf8_sanitize(out, (const uint8_t *)s, n);
    else ux_cp_decode(out, (const uint8_t *)s, n, cp ? cp : 1252);
}

/* one encoded word at s: returns its length (0 if not one) */
static size_t encoded_word(const char *s, size_t n, ux_buf *out, int fallback_cp)
{
    size_t i = 2, cs0, cs1, t0, t1;
    char enc;
    int cp;
    ux_buf raw;
    if (n < 8 || s[0] != '=' || s[1] != '?') return 0;
    cs0 = i;
    while (i < n && s[i] != '?' && s[i] > ' ') i++;
    if (i + 2 >= n || s[i] != '?') return 0;
    cs1 = i;
    enc = (char)(s[i + 1] | 0x20);
    if ((enc != 'b' && enc != 'q') || s[i + 2] != '?') return 0;
    t0 = i + 3;
    for (t1 = t0; t1 + 1 < n; t1++) {
        if (s[t1] == '?' && s[t1 + 1] == '=') break;
        if (s[t1] == ' ' || s[t1] == '\n' || s[t1] == '\r' || s[t1] == '\t') return 0;
    }
    if (t1 + 1 >= n) return 0;
    {
        char cs[64];
        size_t cl = cs1 - cs0, k;
        if (cl >= sizeof cs) cl = sizeof cs - 1;
        memcpy(cs, s + cs0, cl);
        cs[cl] = '\0';
        for (k = 0; k < cl; k++)
            if (cs[k] == '*') { cs[k] = '\0'; break; } /* RFC 2231 language suffix */
        cp = ux_cp_from_name(cs, strlen(cs));
    }
    ux_buf_init(&raw);
    if (enc == 'b') ux_b64_decode(&raw, s + t0, t1 - t0);
    else ux_qp_decode(&raw, s + t0, t1 - t0, 1);
    if (cp) ux_cp_decode(out, (const uint8_t *)(raw.p ? raw.p : ""), raw.n, cp);
    else put_raw(out, raw.p ? raw.p : "", raw.n, fallback_cp);
    ux_buf_free(&raw);
    return t1 + 2;
}

static int all_ws(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') return 0;
    return 1;
}

void ux_mail_decode_words(ux_buf *out, const char *s, size_t n, int fallback_cp)
{
    size_t i = 0, seg = 0;
    int prev_word = 0;
    while (i < n) {
        if (s[i] == '=' && i + 1 < n && s[i + 1] == '?') {
            ux_buf w;
            size_t len;
            ux_buf_init(&w);
            len = encoded_word(s + i, n - i, &w, fallback_cp);
            if (len) {
                /* white space between two encoded words is dropped */
                if (!(prev_word && all_ws(s + seg, i - seg))) put_raw(out, s + seg, i - seg, fallback_cp);
                ux_buf_put(out, w.p ? w.p : "", w.n);
                ux_buf_free(&w);
                i += len;
                seg = i;
                prev_word = 1;
                continue;
            }
            ux_buf_free(&w);
        }
        i++;
    }
    put_raw(out, s + seg, n - seg, fallback_cp);
}

/* ------------------------------------------------------- addresses */

typedef struct {
    ux_buf name, words, comment, addr;
    int    have_angle;
} mail_box;

static void box_reset(mail_box *b)
{
    ux_buf_reset(&b->name);
    ux_buf_reset(&b->words);
    ux_buf_reset(&b->comment);
    ux_buf_reset(&b->addr);
    b->have_angle = 0;
}

/* finish one mailbox: getaddresses() semantics, then mailparser's rule
 * that a mailbox needs an '@' */
static int box_emit(mail_box *b, ux_buf *out, int cp)
{
    ux_buf nm, dec, addr;
    const ux_buf *src;
    int ok = 0;
    ux_buf_init(&nm);
    ux_buf_init(&dec);
    ux_buf_init(&addr);
    if (b->have_angle) {
        src = b->name.n ? &b->name : &b->comment;
        ux_mail_single_line(&addr, b->addr.p ? b->addr.p : "", b->addr.n);
    } else {
        /* bare addr-spec: its words without spaces; the comment is the name */
        size_t i;
        for (i = 0; i < b->words.n; i++)
            if (b->words.p[i] != ' ') ux_buf_putc(&addr, b->words.p[i]);
        src = &b->comment;
    }
    if (addr.n && memchr(addr.p, '@', addr.n)) {
        ux_mail_decode_words(&dec, src->p ? src->p : "", src->n, cp);
        ux_mail_single_line(&nm, dec.p ? dec.p : "", dec.n);
        if (out->n) ux_buf_puts(out, ", ");
        ux_mail_put_mailbox(out, nm.p, nm.n, addr.p, addr.n);
        ok = 1;
    }
    ux_buf_free(&nm);
    ux_buf_free(&dec);
    ux_buf_free(&addr);
    box_reset(b);
    return ok;
}

size_t ux_mail_addresses(ux_buf *out, const char *s, size_t n, int cp)
{
    mail_box b;
    size_t i = 0, count = 0;
    ux_buf_init(&b.name);
    ux_buf_init(&b.words);
    ux_buf_init(&b.comment);
    ux_buf_init(&b.addr);
    b.have_angle = 0;
    while (i < n) {
        char c = s[i];
        if (c == '"') { /* quoted string: part of the display name */
            i++;
            if (b.name.n) ux_buf_putc(&b.name, ' ');
            while (i < n && s[i] != '"') {
                if (s[i] == '\\' && i + 1 < n) i++;
                ux_buf_putc(&b.name, s[i]);
                i++;
            }
            i++;
        } else if (c == '(') { /* comment, nested */
            int depth = 1;
            i++;
            if (b.comment.n) ux_buf_putc(&b.comment, ' ');
            while (i < n && depth) {
                if (s[i] == '\\' && i + 1 < n) { ux_buf_putc(&b.comment, s[i + 1]); i += 2; continue; }
                if (s[i] == '(') depth++;
                else if (s[i] == ')' && --depth == 0) break;
                ux_buf_putc(&b.comment, s[i]);
                i++;
            }
            i++;
        } else if (c == '<') {
            i++;
            b.have_angle = 1;
            ux_buf_reset(&b.addr);
            while (i < n && s[i] != '>') ux_buf_putc(&b.addr, s[i++]);
            i++;
            /* words before the angle bracket are the display name */
            if (b.words.n) {
                if (b.name.n) ux_buf_putc(&b.name, ' ');
                ux_buf_put(&b.name, b.words.p, b.words.n);
                ux_buf_reset(&b.words);
            }
        } else if (c == ',' || c == ';') {
            if (box_emit(&b, out, cp)) count++;
            i++;
        } else if (c == ':' && !b.have_angle) { /* group name: dropped */
            box_reset(&b);
            i++;
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (b.words.n && b.words.p[b.words.n - 1] != ' ') ux_buf_putc(&b.words, ' ');
            i++;
        } else {
            if (b.have_angle) { /* text after <addr>: part of the name */
                if (b.name.n) ux_buf_putc(&b.name, ' ');
                while (i < n && !strchr(" \t\r\n,;<(\"", s[i])) ux_buf_putc(&b.name, s[i++]);
                continue;
            }
            ux_buf_putc(&b.words, c);
            i++;
        }
    }
    if (box_emit(&b, out, cp)) count++;
    ux_buf_free(&b.name);
    ux_buf_free(&b.words);
    ux_buf_free(&b.comment);
    ux_buf_free(&b.addr);
    return count;
}

int ux_mail_header(const char *h, size_t n, const char *name, ux_buf *out)
{
    size_t nl = strlen(name), i = 0;
    while (i < n) {
        size_t ls = i, k;
        int match = 1;
        if (h[i] == '\r' || h[i] == '\n') break; /* end of the header block */
        for (k = 0; k < nl; k++)
            if (ls + k >= n || (h[ls + k] | 0x20) != (name[k] | 0x20)) { match = 0; break; }
        if (match && ls + nl < n && h[ls + nl] == ':') {
            i = ls + nl + 1;
            while (i < n && (h[i] == ' ' || h[i] == '\t')) i++;
            for (;;) {
                while (i < n && h[i] != '\r' && h[i] != '\n') ux_buf_putc(out, h[i++]);
                if (i < n && h[i] == '\r') i++;
                if (i < n && h[i] == '\n') i++;
                if (i < n && (h[i] == ' ' || h[i] == '\t')) continue; /* folded line */
                break;
            }
            return 1;
        }
        /* skip this header and its continuation lines */
        for (;;) {
            while (i < n && h[i] != '\n') i++;
            if (i < n) i++;
            if (i < n && (h[i] == ' ' || h[i] == '\t')) continue;
            break;
        }
    }
    return 0;
}

size_t ux_mail_rtf_body(ux_doc *d, const char *rtf, size_t n, const ux_parse_opts *o)
{
    (void)d; (void)rtf; (void)n; (void)o;
    return 0;
}
