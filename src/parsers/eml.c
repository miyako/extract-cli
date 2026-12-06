/* eml.c - RFC 5322 / MIME messages and MHTML archives
 *
 * The message is split into a tree of MIME entities (multipart bodies at
 * their boundaries, message/rfc822 bodies as nested messages). An e-mail
 * is written as docling's email backend writes it, with the body parts
 * chosen the way mailparser chooses them; an MHTML archive is the HTML
 * root of its multipart/related part, converted as an HTML file.
 */
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "mail.h"
#include "extract/codepage.h"
#include "extract/utf.h"

#define MAX_PARTS 4096

typedef struct {
    const char *hdr, *body;
    size_t      hn, bn;
    char        type[40], sub[40]; /* lower case */
    int         child, next;       /* -1 = none */
    int         multipart;         /* has children (multipart or message/rfc822) */
} part;

typedef struct {
    part *v;
    int   n, cap;
    int   max_depth;
} tree;

typedef struct {
    ux_buf plain_bodies, html_bodies, other_bodies; /* each text followed by a NUL */
    int    n_plain, n_html, n_other;
    ux_buf flows; /* one byte per plain part: 0 fixed, 1 flowed, 2 flowed delsp=yes */
} bodies;

/* ------------------------------------------------------------ headers */

static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int ci_neq_n(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (lc((unsigned char)a[i]) != lc((unsigned char)b[i])) return 1;
    return 0;
}

static int is_header_line(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n && s[i] != ':' && (unsigned char)s[i] > 32 && (unsigned char)s[i] < 127) i++;
    return i > 0 && i < n && s[i] == ':';
}

/* Header block and body of an entity: the header ends at an empty line
 * (consumed) or at the first line that is not a header field. */
static void split_entity(const char *s, size_t n, part *p)
{
    size_t i = 0;
    int first = 1;
    while (i < n) {
        size_t ls = i, le;
        while (i < n && s[i] != '\n') i++;
        le = i;
        if (le > ls && s[le - 1] == '\r') le--;
        if (le == ls) { /* empty line */
            p->hdr = s;
            p->hn = ls;
            i = i < n ? i + 1 : i;
            p->body = s + i;
            p->bn = n - i;
            return;
        }
        if (!((!first && (s[ls] == ' ' || s[ls] == '\t')) || is_header_line(s + ls, le - ls))) {
            p->hdr = s;
            p->hn = ls;
            p->body = s + ls;
            p->bn = n - ls;
            return;
        }
        first = 0;
        if (i < n) i++;
    }
    p->hdr = s;
    p->hn = n;
    p->body = s + n;
    p->bn = 0;
}

static int header(const part *p, const char *name, ux_buf *out)
{
    ux_buf_reset(out);
    return ux_mail_header(p->hdr, p->hn, name, out);
}

/* first token of a header value, lower case ("attachment", "base64") */
static void main_token(const ux_buf *v, char *out, size_t cap)
{
    size_t i = 0, k = 0;
    while (i < v->n && (v->p[i] == ' ' || v->p[i] == '\t')) i++;
    while (i < v->n && v->p[i] != ';' && v->p[i] != ' ' && v->p[i] != '\t' && k + 1 < cap)
        out[k++] = (char)lc((unsigned char)v->p[i++]);
    out[k] = '\0';
}

static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = lc(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* A parameter of a structured header value, with RFC 2231 extended and
 * continued values; decoded to UTF-8. Returns 1 if present. */
static int param(const ux_buf *v, const char *name, ux_buf *out)
{
    size_t nl = strlen(name), i = 0;
    int found = 0, cp = 0, ext_seen = 0;
    ux_buf raw;
    ux_buf_init(&raw);
    ux_buf_reset(out);
    /* skip the main value */
    while (i < v->n && v->p[i] != ';') {
        if (v->p[i] == '"') {
            i++;
            while (i < v->n && v->p[i] != '"') i += v->p[i] == '\\' ? 2 : 1;
        }
        i++;
    }
    while (i < v->n) {
        size_t ks, ke, k;
        int ext = 0, match = 1;
        ux_buf val;
        if (v->p[i] == ';' || v->p[i] == ' ' || v->p[i] == '\t' || v->p[i] == '\r' || v->p[i] == '\n') {
            i++;
            continue;
        }
        ks = i;
        while (i < v->n && v->p[i] != '=' && v->p[i] != ';') i++;
        ke = i;
        while (ke > ks && (v->p[ke - 1] == ' ' || v->p[ke - 1] == '\t')) ke--;
        if (i >= v->n || v->p[i] != '=') continue;
        i++;
        while (i < v->n && (v->p[i] == ' ' || v->p[i] == '\t')) i++;
        ux_buf_init(&val);
        if (i < v->n && v->p[i] == '"') {
            i++;
            while (i < v->n && v->p[i] != '"') {
                if (v->p[i] == '\\' && i + 1 < v->n) i++;
                ux_buf_putc(&val, v->p[i++]);
            }
            i++;
        } else {
            while (i < v->n && v->p[i] != ';') ux_buf_putc(&val, v->p[i++]);
            while (val.n && (val.p[val.n - 1] == ' ' || val.p[val.n - 1] == '\t')) val.n--;
        }
        /* name, name*, name*0, name*0* */
        if (ke - ks < nl) match = 0;
        for (k = 0; match && k < nl; k++)
            if (lc((unsigned char)v->p[ks + k]) != lc((unsigned char)name[k])) match = 0;
        if (match && ke - ks > nl) {
            const char *r = v->p + ks + nl;
            size_t rn = ke - ks - nl, j = 1;
            if (r[0] != '*') match = 0;
            while (match && j < rn && r[j] >= '0' && r[j] <= '9') j++;
            if (match && j < rn && r[j] == '*' && j + 1 == rn) ext = 1;
            else if (match && j == 1 && rn == 1) ext = 1;
            else if (match && j != rn) match = 0;
        }
        if (match) {
            const char *s = val.p ? val.p : "";
            size_t sn = val.n, q;
            if (ext && !ext_seen) { /* charset'language'value on the first segment */
                const char *a = memchr(s, '\'', sn);
                const char *b = a ? memchr(a + 1, '\'', sn - (size_t)(a + 1 - s)) : NULL;
                if (a && b) {
                    cp = ux_cp_from_name(s, (size_t)(a - s));
                    sn -= (size_t)(b + 1 - s);
                    s = b + 1;
                }
                ext_seen = 1;
            }
            if (!found || ke - ks > nl) {
                if (!found) ux_buf_reset(&raw);
                for (q = 0; q < sn; q++) {
                    if (ext && s[q] == '%' && q + 2 < sn && hexv((unsigned char)s[q + 1]) >= 0 &&
                        hexv((unsigned char)s[q + 2]) >= 0) {
                        ux_buf_putc(&raw, (char)(hexv((unsigned char)s[q + 1]) * 16 + hexv((unsigned char)s[q + 2])));
                        q += 2;
                    } else {
                        ux_buf_putc(&raw, s[q]);
                    }
                }
            }
            found = 1;
        }
        ux_buf_free(&val);
    }
    if (found) {
        if (cp) ux_cp_decode(out, (const uint8_t *)(raw.p ? raw.p : ""), raw.n, cp);
        else ux_mail_decode_words(out, raw.p ? raw.p : "", raw.n, 65001);
    }
    ux_buf_free(&raw);
    return found;
}

/* ------------------------------------------------------------ MIME tree */

static void content_type(part *p, const char *def_type, const char *def_sub)
{
    ux_buf v;
    size_t i = 0, k;
    ux_buf_init(&v);
    strcpy(p->type, def_type);
    strcpy(p->sub, def_sub);
    if (header(p, "content-type", &v)) {
        char t[40], s[40];
        while (i < v.n && (v.p[i] == ' ' || v.p[i] == '\t')) i++;
        for (k = 0; i < v.n && v.p[i] != '/' && v.p[i] != ';' && v.p[i] > ' ' && k + 1 < sizeof t; i++)
            t[k++] = (char)lc((unsigned char)v.p[i]);
        t[k] = '\0';
        if (i < v.n && v.p[i] == '/' && k) {
            for (i++, k = 0; i < v.n && v.p[i] != ';' && v.p[i] > ' ' && k + 1 < sizeof s; i++)
                s[k++] = (char)lc((unsigned char)v.p[i]);
            s[k] = '\0';
            if (k) { /* an invalid value keeps the default, as in Python */
                strcpy(p->type, t);
                strcpy(p->sub, s);
            }
        }
    }
    ux_buf_free(&v);
}

static int add_part(tree *t, const char *s, size_t n, const char *dt, const char *ds)
{
    part *p;
    if (t->n >= MAX_PARTS) return -1;
    if (t->n == t->cap) {
        int cap = t->cap ? t->cap * 2 : 16;
        part *nv = realloc(t->v, (size_t)cap * sizeof *nv);
        if (!nv) return -1;
        t->v = nv;
        t->cap = cap;
    }
    p = &t->v[t->n];
    memset(p, 0, sizeof *p);
    p->child = p->next = -1;
    split_entity(s, n, p);
    content_type(p, dt, ds);
    return t->n++;
}

/* is line s[0..n) a delimiter "--boundary" (2) or "--boundary--" (3)? */
static int delimiter(const char *s, size_t n, const char *b, size_t bn)
{
    size_t i;
    if (n < bn + 2 || s[0] != '-' || s[1] != '-' || memcmp(s + 2, b, bn) != 0) return 0;
    i = bn + 2;
    if (i + 1 < n + 0 && s[i] == '-' && s[i + 1] == '-') {
        i += 2;
        while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
        return i == n ? 3 : 0;
    }
    if (i + 1 == n && s[i] == '-') return 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    return i == n ? 2 : 0;
}

static void build(tree *t, int idx, int depth);

static void link_child(tree *t, int parent, int c, int *last)
{
    if (c < 0) return;
    if (*last < 0) t->v[parent].child = c;
    else t->v[*last].next = c;
    *last = c;
}

static void build_multipart(tree *t, int idx, int depth)
{
    ux_buf v, b;
    const char *s;
    size_t n, i = 0, start = 0;
    int in_part = 0, last = -1, digest;
    ux_buf_init(&v);
    ux_buf_init(&b);
    header(&t->v[idx], "content-type", &v);
    if (!param(&v, "boundary", &b) || !b.n) goto done;
    s = t->v[idx].body;
    n = t->v[idx].bn;
    digest = strcmp(t->v[idx].sub, "digest") == 0;
    while (i < n) {
        size_t ls = i, le, prev_end;
        int kind;
        while (i < n && s[i] != '\n') i++;
        le = i;
        if (le > ls && s[le - 1] == '\r') le--;
        if (i < n) i++;
        kind = delimiter(s + ls, le - ls, b.p, b.n);
        if (!kind) continue;
        t->v[idx].multipart = 1;
        if (in_part) {
            /* the line break before the delimiter belongs to it */
            prev_end = ls;
            if (prev_end > start && s[prev_end - 1] == '\n') prev_end--;
            if (prev_end > start && s[prev_end - 1] == '\r') prev_end--;
            {
                int c = add_part(t, s + start, prev_end - start, digest ? "message" : "text",
                                 digest ? "rfc822" : "plain");
                link_child(t, idx, c, &last);
                if (c >= 0) build(t, c, depth + 1);
            }
        }
        if (kind == 3) { in_part = 0; break; }
        in_part = 1;
        start = i;
    }
    if (in_part && start <= n) { /* no closing delimiter */
        int c = add_part(t, s + start, n - start, digest ? "message" : "text", digest ? "rfc822" : "plain");
        link_child(t, idx, c, &last);
        if (c >= 0) build(t, c, depth + 1);
    }
done:
    ux_buf_free(&v);
    ux_buf_free(&b);
}

static void build(tree *t, int idx, int depth)
{
    if (depth >= t->max_depth) return;
    if (strcmp(t->v[idx].type, "multipart") == 0) {
        build_multipart(t, idx, depth);
    } else if (strcmp(t->v[idx].type, "message") == 0 && strcmp(t->v[idx].sub, "rfc822") == 0) {
        int c = add_part(t, t->v[idx].body, t->v[idx].bn, "text", "plain");
        if (c >= 0) {
            t->v[idx].child = c;
            t->v[idx].multipart = 1;
            build(t, c, depth + 1);
        }
    }
}

/* transfer-decoded payload, then text in UTF-8 */
static void payload(const part *p, ux_buf *out)
{
    ux_buf v;
    char cte[32];
    ux_buf_init(&v);
    header(p, "content-transfer-encoding", &v);
    main_token(&v, cte, sizeof cte);
    if (strcmp(cte, "base64") == 0) ux_b64_decode(out, p->body, p->bn);
    else if (strcmp(cte, "quoted-printable") == 0) ux_qp_decode(out, p->body, p->bn, 0);
    else ux_buf_put(out, p->body, p->bn);
    ux_buf_free(&v);
}

static void part_text(const part *p, ux_buf *out)
{
    ux_buf raw, v, cs;
    int cp = 65001;
    ux_buf_init(&raw);
    ux_buf_init(&v);
    ux_buf_init(&cs);
    payload(p, &raw);
    if (header(p, "content-type", &v) && param(&v, "charset", &cs) && cs.n) {
        cp = ux_cp_from_name(cs.p, cs.n);
        if (cp == 20127) cp = 65001; /* ASCII: 8-bit bytes are read as UTF-8 */
    }
    /* an unknown charset: UTF-8, invalid sequences replaced (mailparser) */
    if (cp && cp != 65001 && ux_cp_supported(cp))
        ux_cp_decode(out, (const uint8_t *)(raw.p ? raw.p : ""), raw.n, cp);
    else
        ux_utf8_sanitize(out, (const uint8_t *)(raw.p ? raw.p : ""), raw.n);
    ux_buf_free(&raw);
    ux_buf_free(&v);
    ux_buf_free(&cs);
}

/* ------------------------------------------------------------ e-mail body */

static void disposition(const part *p, char *out, size_t cap, int *has_filename)
{
    ux_buf v, f;
    ux_buf_init(&v);
    ux_buf_init(&f);
    out[0] = '\0';
    *has_filename = 0;
    if (header(p, "content-disposition", &v)) {
        main_token(&v, out, cap);
        if (param(&v, "filename", &f) && f.n) *has_filename = 1;
    }
    if (!*has_filename && header(p, "content-type", &v) && param(&v, "name", &f) && f.n) *has_filename = 1;
    ux_buf_free(&v);
    ux_buf_free(&f);
}

/* mailparser's walk: which leaf parts are body text */
static void collect(const tree *t, int idx, int inside_att, bodies *b, int depth)
{
    const part *p = &t->v[idx];
    char disp[24];
    int named;
    if (depth > t->max_depth) return;
    disposition(p, disp, sizeof disp, &named);
    if (p->multipart) {
        int c, att = inside_att || (disp[0] && strcmp(disp, "inline") != 0) ||
                     (strcmp(disp, "inline") != 0 && named);
        for (c = p->child; c >= 0; c = t->v[c].next) collect(t, c, att, b, depth + 1);
        return;
    }
    {
        int is_att = 0, inline_body;
        ux_buf cid;
        ux_buf_init(&cid);
        inline_body = !inside_att && strcmp(disp, "inline") == 0 && strcmp(p->type, "text") == 0 &&
                      (strcmp(p->sub, "plain") == 0 || strcmp(p->sub, "html") == 0);
        if (named) is_att = 1;
        else if (header(p, "content-id", &cid) && cid.n && strcmp(p->sub, "html") != 0 && strcmp(p->sub, "plain") != 0)
            is_att = 1;
        else if (strcmp(p->sub, "rtf") == 0) is_att = 1;
        else if (strcmp(disp, "attachment") == 0) is_att = 1;
        ux_buf_free(&cid);
        if (!is_att || inline_body) {
            ux_buf txt;
            ux_buf_init(&txt);
            part_text(p, &txt);
            if (txt.n) {
                ux_buf *dst;
                if (strcmp(p->sub, "html") == 0) { dst = &b->html_bodies; b->n_html++; }
                else if (strcmp(p->sub, "plain") == 0) {
                    ux_buf v, f;
                    char fl = 0;
                    ux_buf_init(&v);
                    ux_buf_init(&f);
                    dst = &b->plain_bodies;
                    b->n_plain++;
                    /* flowed only for real text/plain body parts (docling's own test) */
                    if (strcmp(p->type, "text") == 0 && header(p, "content-type", &v) && param(&v, "format", &f) &&
                        f.n == 6 && ci_neq_n(f.p, "flowed", 6) == 0) {
                        fl = 1;
                        if (param(&v, "delsp", &f) && f.n == 3 && ci_neq_n(f.p, "yes", 3) == 0) fl = 2;
                    }
                    ux_buf_putc(&b->flows, fl);
                    ux_buf_free(&v);
                    ux_buf_free(&f);
                } else { dst = &b->other_bodies; b->n_other++; }
                ux_buf_put(dst, txt.p, txt.n);
                ux_buf_putc(dst, '\0');
            }
            ux_buf_free(&txt);
        }
    }
}

/* RFC 3676 4.2, as docling's _unflow */
static void unflow(ux_buf *out, const char *s, size_t n, int delsp)
{
    ux_buf pending, norm;
    size_t i = 0, pending_depth = 0;
    int have_pending = 0, first_line = 1;
    ux_buf_init(&pending);
    ux_buf_init(&norm);
    for (i = 0; i < n; i++) { /* CRLF and CR to LF */
        if (s[i] == '\r') {
            ux_buf_putc(&norm, '\n');
            if (i + 1 < n && s[i + 1] == '\n') i++;
        } else {
            ux_buf_putc(&norm, s[i]);
        }
    }
#define EMIT_LINE(p_, n_) do { if (!first_line) ux_buf_putc(out, '\n'); first_line = 0; ux_buf_put(out, (p_) ? (p_) : "", (n_)); } while (0)
    i = 0;
    for (;;) {
        size_t ls = i, le, depth = 0, k;
        const char *st;
        size_t sn;
        int joins, flowing, is_sig;
        while (i < norm.n && norm.p[i] != '\n') i++;
        le = i;
        k = ls;
        while (k < le && norm.p[k] == '>') k++;
        depth = k - ls;
        if (k < le && norm.p[k] == ' ') k++;
        st = norm.p + k;
        sn = le - k;
        is_sig = sn == 3 && memcmp(st, "-- ", 3) == 0;
        joins = have_pending && depth == pending_depth && sn != 0 && !is_sig;
        if (have_pending && !joins) {
            EMIT_LINE(pending.p, pending.n);
            ux_buf_reset(&pending);
            have_pending = 0;
        }
        {
            ux_buf piece;
            ux_buf_init(&piece);
            if (!joins) {
                size_t q;
                for (q = 0; q < depth; q++) ux_buf_putc(&piece, '>');
                if (depth) ux_buf_putc(&piece, ' ');
            }
            ux_buf_put(&piece, st, sn);
            flowing = sn && st[sn - 1] == ' ' && !is_sig;
            if (flowing) {
                ux_buf_put(&pending, piece.p, delsp ? piece.n - 1 : piece.n);
                have_pending = 1;
                pending_depth = depth;
            } else {
                ux_buf_put(&pending, piece.p ? piece.p : "", piece.n);
                EMIT_LINE(pending.p ? pending.p : "", pending.n);
                ux_buf_reset(&pending);
                have_pending = 0;
            }
            ux_buf_free(&piece);
        }
        if (i >= norm.n) break;
        i++;
    }
    if (have_pending) EMIT_LINE(pending.p ? pending.p : "", pending.n);
#undef EMIT_LINE
    ux_buf_free(&pending);
    ux_buf_free(&norm);
}

static void add_body(ux_doc *d, const bodies *b, const ux_parse_opts *o)
{
    size_t off, count = 0;
    int k;
    if (b->n_plain) {
        for (k = 0, off = 0; k < b->n_plain; k++) {
            const char *s = b->plain_bodies.p + off;
            size_t n = strlen(s);
            char fl = b->flows.p[k];
            if (fl) {
                ux_buf u;
                ux_buf_init(&u);
                unflow(&u, s, n, fl == 2);
                count += ux_mail_text_body(d, u.p ? u.p : "", u.n);
                ux_buf_free(&u);
            } else {
                count += ux_mail_text_body(d, s, n);
            }
            off += n + 1;
        }
        if (count) return;
    }
    if (b->n_html) {
        for (k = 0, off = 0; k < b->n_html; k++) {
            const char *s = b->html_bodies.p + off;
            size_t n = strlen(s);
            count += ux_mail_html_body(d, s, n, o);
            off += n + 1;
        }
        if (count) return;
    }
    /* mailparser's whole-message body */
    {
        ux_buf all;
        const ux_buf *src[3];
        int j, first = 1;
        src[0] = &b->plain_bodies;
        src[1] = &b->html_bodies;
        src[2] = &b->other_bodies;
        ux_buf_init(&all);
        for (j = 0; j < 3; j++) {
            for (off = 0; off < src[j]->n;) {
                const char *s = src[j]->p + off;
                size_t n = strlen(s);
                if (!first) ux_buf_puts(&all, "\n--- mail_boundary ---\n");
                first = 0;
                ux_buf_put(&all, s, n);
                off += n + 1;
            }
        }
        if (all.n) ux_mail_text_body(d, all.p, all.n);
        ux_buf_free(&all);
    }
}

/* ------------------------------------------------------------ date */

static const char *const months[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                     "jul", "aug", "sep", "oct", "nov", "dec"};
static const char *const wdays[] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun"};

static int64_t days_from_civil(int64_t y, int m, int d)
{
    int64_t era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/* mailparser's parse_mail_date: comments and folding removed, then
 * [wday ,] day mon year hh:mm[:ss] zone; the result in UTC */
static int parse_date(const char *raw, size_t n, int64_t *out)
{
    char t[128];
    size_t k = 0, i, p = 0;
    int depth = 0, esc = 0, gap = 0, day, mon = -1, hour, min, sec = 0, off = 0, wd = -1, year, ylen;
    for (i = 0; i < n; i++) {
        char c = raw[i];
        if (depth) {
            if (esc) esc = 0;
            else if (c == '\\') esc = 1;
            else if (c == '(') depth++;
            else if (c == ')') depth--;
            continue;
        }
        if (c == '(') { depth = 1; gap = 1; }
        else if (c == ')') return 0;
        else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') gap = 1;
        else {
            if (gap && k) { if (k + 1 >= sizeof t) return 0; t[k++] = ' '; }
            gap = 0;
            if (k + 1 >= sizeof t) return 0;
            t[k++] = c;
        }
    }
    if (depth) return 0;
    t[k] = '\0';
#define SP() while (p < k && t[p] == ' ') p++
#define ISD(c) ((c) >= '0' && (c) <= '9')
    /* optional weekday */
    if (k >= 3) {
        int w;
        for (w = 0; w < 7; w++)
            if (lc((unsigned char)t[0]) == wdays[w][0] && lc((unsigned char)t[1]) == wdays[w][1] &&
                lc((unsigned char)t[2]) == wdays[w][2]) {
                size_t q = 3;
                while (q < k && t[q] == ' ') q++;
                if (q < k && t[q] == ',') {
                    p = q + 1;
                    wd = w;
                }
                break;
            }
    }
    SP();
    if (p >= k || !ISD(t[p])) return 0;
    day = t[p++] - '0';
    if (p < k && ISD(t[p])) day = day * 10 + t[p++] - '0';
    SP();
    if (p + 3 > k) return 0;
    for (i = 0; i < 12; i++)
        if (lc((unsigned char)t[p]) == months[i][0] && lc((unsigned char)t[p + 1]) == months[i][1] &&
            lc((unsigned char)t[p + 2]) == months[i][2]) { mon = (int)i + 1; break; }
    if (mon < 0) return 0;
    p += 3;
    SP();
    /* year: two or more digits; the hour follows (maybe without a space) */
    {
        size_t ys = p, ye;
        while (p < k && ISD(t[p])) p++;
        ye = p;
        if (p >= k) return 0;
        if (t[p] == ':') { /* "202609:15": the regex gives the last two digits to the hour */
            if (ye - ys < 4) return 0;
            ye -= 2;
            p = ye;
        }
        if (ye - ys < 2) return 0;
        {
            size_t z = ys;
            while (z < ye && t[z] == '0') z++;
            if (ye - z > 4) return 0;
            year = 0;
            for (; z < ye; z++) year = year * 10 + t[z] - '0';
        }
        ylen = (int)(ye - ys);
        if (ylen == 2) year += year < 50 ? 2000 : 1900;
        else if (ylen == 3) year += 1900;
    }
    SP();
    if (p + 2 > k || !ISD(t[p]) || !ISD(t[p + 1])) return 0;
    hour = (t[p] - '0') * 10 + t[p + 1] - '0';
    p += 2;
    SP();
    if (p >= k || t[p] != ':') return 0;
    p++;
    SP();
    if (p + 2 > k || !ISD(t[p]) || !ISD(t[p + 1])) return 0;
    min = (t[p] - '0') * 10 + t[p + 1] - '0';
    p += 2;
    {
        size_t save = p;
        SP();
        if (p < k && t[p] == ':') {
            p++;
            SP();
            if (p + 2 > k || !ISD(t[p]) || !ISD(t[p + 1])) return 0;
            sec = (t[p] - '0') * 10 + t[p + 1] - '0';
            p += 2;
        } else {
            p = save;
        }
    }
    {
        size_t zs;
        int had_space = p < k && t[p] == ' ';
        SP();
        zs = p;
        if (p < k && (t[p] == '+' || t[p] == '-')) {
            p++;
            while (p < k && ISD(t[p])) p++;
            if (p != k) return 0;
            if (p - zs != 5 || !had_space) return 0;
            if ((t[zs + 3] - '0') * 10 + t[zs + 4] - '0' > 59) return 0;
            off = ((t[zs + 1] - '0') * 10 + t[zs + 2] - '0') * 60 + (t[zs + 3] - '0') * 10 + t[zs + 4] - '0';
            if (t[zs] == '-') off = -off;
        } else {
            static const struct { const char *z; int off; } zones[] = {
                {"ut", 0}, {"gmt", 0}, {"est", -300}, {"edt", -240}, {"cst", -360}, {"cdt", -300},
                {"mst", -420}, {"mdt", -360}, {"pst", -480}, {"pdt", -420}};
            size_t zl, z;
            while (p < k && ((t[p] | 0x20) >= 'a' && (t[p] | 0x20) <= 'z')) p++;
            zl = p - zs;
            if (!zl || p != k) return 0;
            if (zl == 1 && (t[zs] | 0x20) == 'j') return 0;
            for (z = 0; z < sizeof zones / sizeof zones[0]; z++)
                if (strlen(zones[z].z) == zl && ci_neq_n(t + zs, zones[z].z, zl) == 0) off = zones[z].off;
        }
    }
#undef SP
#undef ISD
    {
        static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        int leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
        if (day < 1 || day > mdays[mon - 1] + (mon == 2 && leap)) return 0;
        if (year < 1900) return 0;
        if (hour > 23 || min > 59 || sec > 60) return 0;
    }
    (void)wd;
    *out = days_from_civil(year, mon, day) * 86400 + hour * 3600 + min * 60 + (sec > 59 ? 59 : sec) - off * 60 +
           (sec == 60);
    return 1;
}

/* ------------------------------------------------------------ entry points */

static int build_tree(tree *t, const uint8_t *data, size_t len, const ux_parse_opts *o, ux_err *err)
{
    memset(t, 0, sizeof *t);
    t->max_depth = o && o->max_depth > 0 ? o->max_depth : 64;
    if (add_part(t, (const char *)data, len, "text", "plain") < 0)
        return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "email: out of memory");
    build(t, 0, 0);
    return 0;
}

int ux_parse_eml(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    tree t;
    bodies b;
    ux_buf v, s;
    int rc;
    int64_t when;
    static const char *const fields[][2] = {{"from", "From"}, {"to", "To"}, {"cc", "Cc"}};
    size_t f;
    if ((rc = build_tree(&t, data, len, o, err)) != 0) return rc;
    ux_buf_init(&v);
    ux_buf_init(&s);
    memset(&b, 0, sizeof b);
    ux_buf_init(&b.plain_bodies);
    ux_buf_init(&b.html_bodies);
    ux_buf_init(&b.other_bodies);
    ux_buf_init(&b.flows);

    if (header(&t.v[0], "subject", &v)) {
        ux_mail_decode_words(&s, v.p ? v.p : "", v.n, 65001);
        ux_mail_title(doc, s.p ? s.p : "", s.n);
    }
    for (f = 0; f < 3; f++) {
        ux_buf_reset(&s);
        if (header(&t.v[0], fields[f][0], &v) && ux_mail_addresses(&s, v.p ? v.p : "", v.n, 65001))
            ux_mail_field(doc, fields[f][1], s.p, s.n);
    }
    if (header(&t.v[0], "date", &v) && parse_date(v.p ? v.p : "", v.n, &when)) {
        char iso[40];
        ux_mail_iso_date(iso, sizeof iso, when, 0);
        ux_mail_field(doc, "Date", iso, strlen(iso));
    }
    collect(&t, 0, 0, &b, 0);
    add_body(doc, &b, o);

    ux_buf_free(&v);
    ux_buf_free(&s);
    ux_buf_free(&b.plain_bodies);
    ux_buf_free(&b.html_bodies);
    ux_buf_free(&b.other_bodies);
    ux_buf_free(&b.flows);
    free(t.v);
    return 0;
}

static int html_root(const tree *t, int idx)
{
    const part *p = &t->v[idx];
    int c, best = -1;
    if (strcmp(p->type, "text") == 0 && strcmp(p->sub, "html") == 0) return idx;
    if (strcmp(p->type, "multipart") != 0 || strcmp(p->sub, "alternative") != 0) return -1;
    /* the last alternative with an HTML representation */
    for (c = p->child; c >= 0; c = t->v[c].next) {
        int r = html_root(t, c);
        if (r >= 0) best = r;
    }
    return best;
}

static void strip_cid(ux_buf *b)
{
    size_t s = 0, e = b->n;
    while (s < e && (b->p[s] == ' ' || b->p[s] == '\t' || b->p[s] == '<')) s++;
    while (e > s && (b->p[e - 1] == ' ' || b->p[e - 1] == '\t' || b->p[e - 1] == '>')) e--;
    memmove(b->p, b->p + s, e - s);
    b->n = e - s;
}

int ux_parse_mhtml(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    tree t;
    int rc, rel = -1, root = -1, i;
    ux_buf v, start, html, cs;
    if ((rc = build_tree(&t, data, len, o, err)) != 0) return rc;
    ux_buf_init(&v);
    ux_buf_init(&start);
    ux_buf_init(&html);
    ux_buf_init(&cs);
    for (i = 0; i < t.n; i++) /* tree order is walk order */
        if (strcmp(t.v[i].type, "multipart") == 0 && strcmp(t.v[i].sub, "related") == 0) { rel = i; break; }
    if (rel < 0) {
        if (strcmp(t.v[0].type, "text") == 0 && strcmp(t.v[0].sub, "html") == 0) root = 0;
    } else if (t.v[rel].child >= 0) {
        int entity = t.v[rel].child, c;
        header(&t.v[rel], "content-type", &v);
        if (param(&v, "start", &start) && start.n) {
            strip_cid(&start);
            entity = -1;
            for (c = t.v[rel].child; c >= 0; c = t.v[c].next) {
                if (header(&t.v[c], "content-id", &v)) {
                    strip_cid(&v);
                    if (v.n == start.n && memcmp(v.p, start.p, v.n) == 0) { entity = c; break; }
                }
            }
        }
        if (entity >= 0) root = html_root(&t, entity);
    }
    if (root < 0) {
        rc = ux_fail(err, UX_E_FMT, UX_NOPOS, "mhtml: no HTML root part");
    } else {
        ux_buf raw;
        ux_buf_init(&raw);
        payload(&t.v[root], &raw);
        if (header(&t.v[root], "content-type", &v) && param(&v, "charset", &cs) && cs.n &&
            ux_cp_supported(ux_cp_from_name(cs.p, cs.n))) {
            /* transcoded to UTF-8; the BOM overrides any <meta charset> */
            ux_buf_put(&html, "\xEF\xBB\xBF", 3);
            ux_cp_decode(&html, (const uint8_t *)(raw.p ? raw.p : ""), raw.n, ux_cp_from_name(cs.p, cs.n));
        } else {
            ux_buf_put(&html, raw.p ? raw.p : "", raw.n);
        }
        ux_buf_free(&raw);
        if (!html.n) rc = ux_fail(err, UX_E_FMT, UX_NOPOS, "mhtml: the HTML root part is empty");
        else rc = ux_parse_html((const uint8_t *)html.p, html.n, o, doc, err);
    }
    ux_buf_free(&v);
    ux_buf_free(&start);
    ux_buf_free(&html);
    ux_buf_free(&cs);
    free(t.v);
    return rc;
}
