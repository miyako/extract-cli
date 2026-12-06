/* md.c - Markdown: CommonMark block structure (headings, paragraphs,
 * lists, block quotes, fenced and indented code) plus GFM tables.
 *
 * Inline markup is reduced to plain text, the way docling stores text
 * items: emphasis markers, link destinations and inline HTML tags are
 * dropped, code spans and escapes keep their literal content.
 */
#include <string.h>

#include "common.h"

#define MD_MAX_LISTS 16

typedef enum { P_NONE, P_PARA, P_ITEM, P_QUOTE } pend_kind;

typedef struct {
    size_t   marker_indent;
    size_t   content_indent;
    int      ordered;
    unsigned list_id;
} md_list;

typedef struct {
    ux_doc       *doc;
    const char   *src;
    size_t        len;
    ux_buf        pend; /* raw lines of the pending paragraph-like block */
    pend_kind     pk;
    size_t        pstart, pend_end;
    md_list       lists[MD_MAX_LISTS];
    int           n_lists;
    int           blank_before; /* previous line was blank */
    int           item_depth, item_ordered;
    unsigned      item_list;
    int           oom;
} md_state;

/* ---------- inline reduction ---------- */

static int is_punct(int c)
{
    return (c >= 33 && c <= 47) || (c >= 58 && c <= 64) || (c >= 91 && c <= 96) || (c >= 123 && c <= 126);
}

static void md_inline(ux_buf *out, const char *s, size_t n, int depth);

/* Link text and code spans are searched within this window, which keeps
 * inline reduction linear on inputs full of unmatched '[' or '`'. */
#define MD_INLINE_WINDOW 4096

/* Find matching ']' for '[' at s[i], honoring nesting and escapes. */
static size_t find_bracket_end(const char *s, size_t n, size_t i)
{
    int nest = 0;
    if (n - i > MD_INLINE_WINDOW) n = i + MD_INLINE_WINDOW;
    for (; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) { i++; continue; }
        if (s[i] == '`') { /* skip code span */
            size_t run = 0, j = i;
            while (j < n && s[j] == '`') { run++; j++; }
            while (j < n) {
                size_t r = 0;
                if (s[j] != '`') { j++; continue; }
                while (j < n && s[j] == '`') { r++; j++; }
                if (r == run) break;
            }
            i = j - 1;
            continue;
        }
        if (s[i] == '[') nest++;
        else if (s[i] == ']' && --nest == 0) return i;
    }
    return (size_t)-1;
}

/* After ']' at s[i]: skip "(dest "title")" or "[ref]". Returns index after it,
 * or i+1 if no link tail follows. */
static size_t skip_link_tail(const char *s, size_t n, size_t i, int *is_link)
{
    size_t j = i + 1;
    *is_link = 0;
    if (n - j > MD_INLINE_WINDOW) n = j + MD_INLINE_WINDOW;
    if (j < n && s[j] == '(') {
        int nest = 1;
        for (j++; j < n; j++) {
            if (s[j] == '\\' && j + 1 < n) { j++; continue; }
            if (s[j] == '(') nest++;
            else if (s[j] == ')' && --nest == 0) { *is_link = 1; return j + 1; }
            else if (s[j] == '\n') break;
        }
        return i + 1;
    }
    if (j < n && s[j] == '[') {
        for (j++; j < n && s[j] != ']' && s[j] != '\n'; j++)
            ;
        if (j < n && s[j] == ']') { *is_link = 1; return j + 1; }
    }
    return i + 1;
}

static void md_inline(ux_buf *out, const char *s, size_t n, int depth)
{
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\\' && i + 1 < n && is_punct((unsigned char)s[i + 1])) {
            ux_buf_putc(out, s[i + 1]);
            i += 2;
            continue;
        }
        if (c == '\\' && i + 1 < n && s[i + 1] == '\n') { ux_buf_putc(out, ' '); i += 2; continue; }
        if (c == '`') {
            size_t run = 0, j = i, k, lim;
            while (j < n && s[j] == '`') { run++; j++; }
            lim = n - j > MD_INLINE_WINDOW ? j + MD_INLINE_WINDOW : n;
            for (k = j; k < lim;) {
                size_t r = 0, st = k;
                if (s[k] != '`') { k++; continue; }
                while (k < lim && s[k] == '`') { r++; k++; }
                if (r == run) {
                    size_t a = j, b = st;
                    if (b - a >= 2 && s[a] == ' ' && s[b - 1] == ' ') { a++; b--; }
                    for (; a < b; a++) ux_buf_putc(out, s[a] == '\n' ? ' ' : s[a]);
                    i = k;
                    goto next;
                }
            }
            ux_buf_put(out, s + i, run); /* unmatched: literal */
            i += run;
            continue;
        }
        if ((c == '[' || (c == '!' && i + 1 < n && s[i + 1] == '[')) && depth < 8) {
            size_t open = c == '!' ? i + 1 : i;
            size_t close = find_bracket_end(s, n, open);
            if (close != (size_t)-1) {
                int is_link;
                size_t after = skip_link_tail(s, n, close, &is_link);
                if (is_link || c == '[') {
                    if (c == '!' && is_link) { /* image: keep nothing */
                        i = after;
                        continue;
                    }
                    if (is_link) {
                        md_inline(out, s + open + 1, close - open - 1, depth + 1);
                        i = after;
                        continue;
                    }
                }
            }
        }
        if (c == '<') {
            /* autolink <scheme:...> or inline HTML tag */
            size_t j = i + 1;
            if (j < n && ((s[j] >= 'a' && s[j] <= 'z') || (s[j] >= 'A' && s[j] <= 'Z') || s[j] == '/' || s[j] == '!')) {
                size_t k = j;
                while (k < n && s[k] != '>' && s[k] != '<' && s[k] != '\n') k++;
                if (k < n && s[k] == '>') {
                    size_t colon = j;
                    while (colon < k && s[colon] != ':' && s[colon] != ' ') colon++;
                    if (colon < k && s[colon] == ':' && s[j] != '/' && s[j] != '!') {
                        ux_buf_put(out, s + j, k - j); /* autolink: keep the URL */
                    } else if (memchr(s + j, '@', k - j) && !memchr(s + j, ' ', k - j)) {
                        ux_buf_put(out, s + j, k - j); /* email autolink */
                    }
                    i = k + 1;
                    continue;
                }
            }
        }
        if (c == '&') {
            size_t k = ux_entity_decode(s + i, n - i, out);
            if (k) { i += k; continue; }
        }
        if (c == '*' || c == '_' || (c == '~' && i + 1 < n && s[i + 1] == '~')) {
            size_t j = i;
            unsigned char prev = i ? (unsigned char)s[i - 1] : ' ';
            unsigned char nxt;
            int left, right;
            while (j < n && (unsigned char)s[j] == c) j++;
            nxt = j < n ? (unsigned char)s[j] : ' ';
            left = !ux_is_space(nxt) && (!is_punct(nxt) || ux_is_space(prev) || is_punct(prev));
            right = !ux_is_space(prev) && (!is_punct(prev) || ux_is_space(nxt) || is_punct(nxt));
            if (c == '_' && left && right) { /* intraword underscore: literal */
                ux_buf_put(out, s + i, j - i);
                i = j;
                continue;
            }
            if (left || right) { i = j; continue; } /* drop delimiter run */
            ux_buf_put(out, s + i, j - i);
            i = j;
            continue;
        }
        if (c == '\n') {
            /* soft or hard line break -> single space */
            while (out->n && out->p[out->n - 1] == ' ') out->n--;
            ux_buf_putc(out, ' ');
            i++;
            while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
            continue;
        }
        ux_buf_putc(out, (char)c);
        i++;
    next:;
    }
}

/* Inline-reduce s and append a block of the given kind. */
static ux_block *emit(md_state *st, ux_kind kind, int level, const char *s, size_t n, size_t start, size_t end)
{
    ux_buf t, c;
    ux_block *b;
    ux_buf_init(&t);
    ux_buf_init(&c);
    md_inline(&t, s, n, 0);
    ux_collapse_ws(&c, t.p ? t.p : "", t.n);
    ux_buf_free(&t);
    if (c.n == 0 && kind != UX_LIST_ITEM) { ux_buf_free(&c); return NULL; }
    b = ux_doc_add_text(st->doc, kind, level, c.p ? c.p : "", c.n);
    ux_buf_free(&c);
    if (!b) { st->oom = 1; return NULL; }
    b->prov.char_start = start;
    b->prov.char_len = end - start;
    return b;
}

static void flush(md_state *st)
{
    if (st->pk == P_NONE) return;
    if (st->pk == P_PARA) {
        emit(st, UX_PARAGRAPH, 0, st->pend.p, st->pend.n, st->pstart, st->pend_end);
    } else if (st->pk == P_QUOTE) {
        emit(st, UX_QUOTE, 0, st->pend.p, st->pend.n, st->pstart, st->pend_end);
    } else if (st->pk == P_ITEM) {
        ux_block *b = emit(st, UX_LIST_ITEM, st->item_depth, st->pend.p ? st->pend.p : "", st->pend.n,
                           st->pstart, st->pend_end);
        if (b) {
            b->ordered = st->item_ordered;
            b->list_id = st->item_list;
        }
    }
    st->pk = P_NONE;
    ux_buf_reset(&st->pend);
}

static void pend_line(md_state *st, pend_kind k, const char *s, size_t n, size_t ls, size_t le)
{
    if (st->pk != k) {
        flush(st);
        st->pk = k;
        st->pstart = ls;
    } else {
        ux_buf_putc(&st->pend, '\n');
    }
    ux_buf_put(&st->pend, s, n);
    st->pend_end = le;
}

/* ---------- line classification ---------- */

static size_t indent_of(const char *s, size_t n)
{
    size_t i, w = 0;
    for (i = 0; i < n; i++) {
        if (s[i] == ' ') w++;
        else if (s[i] == '\t') w += 4 - (w % 4);
        else break;
    }
    return w;
}

/* Byte index after skipping `cols` columns of leading whitespace. */
static size_t skip_cols(const char *s, size_t n, size_t cols)
{
    size_t i = 0, w = 0;
    while (i < n && w < cols && (s[i] == ' ' || s[i] == '\t')) {
        w += s[i] == '\t' ? 4 - (w % 4) : 1;
        i++;
    }
    return i;
}

static int is_blank(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!ux_is_space((unsigned char)s[i])) return 0;
    return 1;
}

static int is_hr(const char *s, size_t n)
{
    size_t i = 0, cnt = 0;
    char m;
    while (i < n && s[i] == ' ') i++;
    if (i > 3 || i >= n) return 0;
    m = s[i];
    if (m != '-' && m != '*' && m != '_') return 0;
    for (; i < n; i++) {
        if (s[i] == m) cnt++;
        else if (s[i] != ' ' && s[i] != '\t') return 0;
    }
    return cnt >= 3;
}

/* Returns heading level and sets ts and te to the content, or 0. */
static int atx_heading(const char *s, size_t n, size_t *ts, size_t *te)
{
    size_t i = 0, lvl = 0, e;
    while (i < n && s[i] == ' ') i++;
    if (i > 3) return 0;
    while (i < n && s[i] == '#') { lvl++; i++; }
    if (lvl < 1 || lvl > 6) return 0;
    if (i < n && s[i] != ' ' && s[i] != '\t') return 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    e = n;
    while (e > i && (s[e - 1] == ' ' || s[e - 1] == '\t')) e--;
    /* optional closing sequence: spaces then #s */
    {
        size_t k = e;
        while (k > i && s[k - 1] == '#') k--;
        if (k == i || s[k - 1] == ' ' || s[k - 1] == '\t') {
            e = k;
            while (e > i && (s[e - 1] == ' ' || s[e - 1] == '\t')) e--;
        }
    }
    *ts = i;
    *te = e;
    return (int)lvl;
}

static int setext_level(const char *s, size_t n)
{
    size_t i = 0;
    char m;
    while (i < n && s[i] == ' ') i++;
    if (i > 3 || i >= n) return 0;
    m = s[i];
    if (m != '=' && m != '-') return 0;
    while (i < n && s[i] == m) i++;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i != n) return 0;
    return m == '=' ? 1 : 2;
}

/* Fence opener: returns fence length, sets char and info string range. */
static size_t fence_open(const char *s, size_t n, char *fc, size_t *is, size_t *ie)
{
    size_t i = 0, len = 0;
    while (i < n && s[i] == ' ') i++;
    if (i > 3 || i >= n || (s[i] != '`' && s[i] != '~')) return 0;
    *fc = s[i];
    while (i < n && s[i] == *fc) { len++; i++; }
    if (len < 3) return 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    *is = i;
    while (i < n && s[i] != ' ' && s[i] != '\t') i++;
    *ie = i;
    if (*fc == '`' && memchr(s + *is, '`', n - *is)) return 0;
    return len;
}

static int fence_close(const char *s, size_t n, char fc, size_t flen)
{
    size_t i = 0, len = 0;
    while (i < n && s[i] == ' ') i++;
    if (i > 3) return 0;
    while (i < n && s[i] == fc) { len++; i++; }
    if (len < flen) return 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    return i == n;
}

/* List marker: returns 1 and fills fields. */
static int list_marker(const char *s, size_t n, size_t *mindent, size_t *content_col, size_t *cstart, int *ordered)
{
    size_t ind = indent_of(s, n), i = skip_cols(s, n, ind), w, sp = 0, j;
    size_t digits = 0;
    if (i >= n) return 0;
    if (s[i] == '-' || s[i] == '*' || s[i] == '+') {
        w = 1;
        *ordered = 0;
    } else {
        while (i + digits < n && digits < 10 && s[i + digits] >= '0' && s[i + digits] <= '9') digits++;
        if (digits == 0 || digits > 9 || i + digits >= n || (s[i + digits] != '.' && s[i + digits] != ')')) return 0;
        w = digits + 1;
        *ordered = 1;
    }
    j = i + w;
    if (j < n && s[j] != ' ' && s[j] != '\t') return 0;
    while (j < n && (s[j] == ' ' || s[j] == '\t') && sp < 5) { sp++; j++; }
    if (j >= n) sp = 1;          /* empty item */
    else if (sp > 4) { sp = 1; j = i + w + 1; } /* indented code inside item */
    *mindent = ind;
    *content_col = ind + w + sp;
    *cstart = j;
    return 1;
}

/* GFM table delimiter row: | --- | :-: | */
static size_t table_delim_cols(const char *s, size_t n)
{
    size_t i = 0, cols = 0;
    while (i < n && ux_is_space((unsigned char)s[i])) i++;
    if (i < n && s[i] == '|') i++;
    while (i < n) {
        size_t dashes = 0;
        while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i >= n) break;
        if (s[i] == ':') i++;
        while (i < n && s[i] == '-') { dashes++; i++; }
        if (i < n && s[i] == ':') i++;
        while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
        if (!dashes) return 0;
        cols++;
        if (i < n && s[i] == '|') i++;
        else if (i < n) return 0;
    }
    return cols;
}

/* Split a table row into cells (unescaped pipes). Writes up to max ranges. */
static size_t table_split(const char *s, size_t n, size_t *cs, size_t *ce, size_t max)
{
    size_t i = 0, k = 0, start;
    int in_code = 0;
    while (i < n && ux_is_space((unsigned char)s[i])) i++;
    while (n > i && ux_is_space((unsigned char)s[n - 1])) n--;
    if (i < n && s[i] == '|') i++;
    if (n > i && s[n - 1] == '|' && !(n >= 2 && s[n - 2] == '\\')) n--;
    start = i;
    for (; i <= n; i++) {
        if (i < n && s[i] == '\\') { i++; continue; }
        if (i < n && s[i] == '`') in_code = !in_code;
        if (i == n || (s[i] == '|' && !in_code)) {
            if (k < max) { cs[k] = start; ce[k] = i; }
            k++;
            start = i + 1;
        }
    }
    return k;
}

static void table_cell(md_state *st, ux_str *dst, const char *s, size_t n)
{
    ux_buf raw, t, c;
    size_t i;
    ux_buf_init(&raw);
    ux_buf_init(&t);
    ux_buf_init(&c);
    for (i = 0; i < n; i++) { /* \| is a literal pipe inside cells */
        if (s[i] == '\\' && i + 1 < n && s[i + 1] == '|') continue;
        ux_buf_putc(&raw, s[i]);
    }
    md_inline(&t, raw.p ? raw.p : "", raw.n, 0);
    ux_collapse_ws(&c, t.p ? t.p : "", t.n);
    *dst = ux_doc_str(st->doc, c.p ? c.p : "", c.n);
    if (c.n && dst->n == 0) st->oom = 1;
    ux_buf_free(&raw);
    ux_buf_free(&t);
    ux_buf_free(&c);
}

#define MD_MAX_COLS 256

int ux_parse_md(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ux_buf text;
    md_state st;
    size_t pos = 0;
    int rc = ux_text_input(data, len, o, UX_CS_UNKNOWN, doc, &text, err);
    if (rc) return rc;

    memset(&st, 0, sizeof st);
    st.doc = doc;
    st.src = text.p ? text.p : "";
    st.len = text.n;
    ux_buf_init(&st.pend);

    while (pos < st.len && !st.oom) {
        const char *line = st.src + pos;
        size_t ls = pos, le, n, ts, te, mind, ccol, cst, ind, off;
        int lvl, ordered;
        char fc;
        size_t flen, is, ie;
        const char *l;
        size_t ln;

        {
            const char *nl = memchr(line, '\n', st.len - pos);
            n = nl ? (size_t)(nl - line) : st.len - pos;
        }
        le = ls + n;
        pos = le < st.len ? le + 1 : le;

        if (is_blank(line, n)) {
            if (st.pk != P_ITEM) flush(&st); /* items may continue after a blank */
            st.blank_before = 1;
            continue;
        }

        ind = indent_of(line, n);

        /* Close lists this line cannot belong to. */
        if (st.n_lists) {
            size_t mi2, cc2, cs2;
            int ord2;
            int is_marker = list_marker(line, n, &mi2, &cc2, &cs2, &ord2) && !is_hr(line, n);
            if (!is_marker && ind < st.lists[st.n_lists - 1].content_indent) {
                if (st.blank_before || st.pk != P_ITEM) {
                    /* pop lists whose content column is deeper than this line */
                    while (st.n_lists && ind < st.lists[st.n_lists - 1].content_indent) st.n_lists--;
                    if (st.pk == P_ITEM) flush(&st);
                }
                /* otherwise: lazy continuation of the item paragraph */
            }
        }

        /* Strip the container indent of the innermost open list. */
        off = st.n_lists ? st.lists[st.n_lists - 1].content_indent : 0;
        if (ind >= off) {
            size_t k = skip_cols(line, n, off);
            l = line + k;
            ln = n - k;
        } else {
            l = line;
            ln = n;
        }
        ind = indent_of(l, ln);

        /* fenced code */
        if ((flen = fence_open(l, ln, &fc, &is, &ie)) != 0) {
            size_t strip = indent_of(l, ln), cstart = pos, cend = pos;
            ux_buf code;
            ux_block *b;
            ux_str lang;
            flush(&st);
            lang = ux_doc_str(doc, l + is, ie - is);
            ux_buf_init(&code);
            while (pos < st.len) {
                const char *cl = st.src + pos;
                const char *nl = memchr(cl, '\n', st.len - pos);
                size_t cn = nl ? (size_t)(nl - cl) : st.len - pos, k;
                size_t cpos = pos;
                pos = nl ? pos + cn + 1 : st.len;
                k = skip_cols(cl, cn, off);
                if (fence_close(cl + k, cn - k, fc, flen)) break;
                if (code.n || cpos > cstart) {
                    if (cpos > cstart) ux_buf_putc(&code, '\n');
                }
                {
                    size_t k2 = k + skip_cols(cl + k, cn - k, strip);
                    ux_buf_put(&code, cl + k2, cn - k2);
                }
                cend = cpos + cn;
            }
            /* first line has no leading newline */
            if (code.n && code.p[0] == '\n') {
                memmove(code.p, code.p + 1, code.n - 1);
                code.n--;
            }
            b = ux_doc_add_text(doc, UX_CODE, 0, code.p ? code.p : "", code.n);
            ux_buf_free(&code);
            if (!b) { st.oom = 1; break; }
            b->lang = lang;
            b->prov.char_start = ls;
            b->prov.char_len = (cend > ls ? cend : le) - ls;
            st.blank_before = 0;
            continue;
        }

        /* indented code (not inside a paragraph) */
        if (ind >= 4 && st.pk == P_NONE) {
            ux_buf code;
            ux_block *b;
            size_t cend = le, k = skip_cols(l, ln, 4);
            ux_buf_init(&code);
            ux_buf_put(&code, l + k, ln - k);
            while (pos < st.len) {
                const char *cl = st.src + pos;
                const char *nl = memchr(cl, '\n', st.len - pos);
                size_t cn = nl ? (size_t)(nl - cl) : st.len - pos, k0 = skip_cols(cl, cn, off);
                if (!is_blank(cl, cn) && indent_of(cl + k0, cn - k0) < 4) break;
                ux_buf_putc(&code, '\n');
                if (!is_blank(cl, cn)) {
                    size_t k2 = k0 + skip_cols(cl + k0, cn - k0, 4);
                    ux_buf_put(&code, cl + k2, cn - k2);
                    cend = pos + cn;
                }
                pos = nl ? pos + cn + 1 : st.len;
            }
            ux_buf_rtrim(&code, "\n");
            b = ux_doc_add_text(doc, UX_CODE, 0, code.p ? code.p : "", code.n);
            ux_buf_free(&code);
            if (!b) { st.oom = 1; break; }
            b->prov.char_start = ls;
            b->prov.char_len = cend - ls;
            st.blank_before = 0;
            continue;
        }

        /* ATX heading */
        if ((lvl = atx_heading(l, ln, &ts, &te)) != 0) {
            flush(&st);
            st.n_lists = 0;
            emit(&st, UX_HEADING, lvl, l + ts, te - ts, ls, le);
            st.blank_before = 0;
            continue;
        }

        /* setext underline turns the pending paragraph into a heading */
        if (st.pk == P_PARA && (lvl = setext_level(l, ln)) != 0) {
            emit(&st, UX_HEADING, lvl, st.pend.p, st.pend.n, st.pstart, le);
            st.pk = P_NONE;
            ux_buf_reset(&st.pend);
            st.blank_before = 0;
            continue;
        }

        if (is_hr(l, ln)) {
            flush(&st);
            st.n_lists = 0;
            st.blank_before = 0;
            continue;
        }

        /* block quote */
        {
            size_t i = 0;
            while (i < ln && l[i] == ' ' && i < 4) i++;
            if (i < 4 && i < ln && l[i] == '>') {
                size_t q = i + 1;
                if (q < ln && l[q] == ' ') q++;
                while (q < ln && l[q] == '>') { /* nested quotes flatten */
                    q++;
                    if (q < ln && l[q] == ' ') q++;
                }
                if (st.pk == P_ITEM) st.n_lists = 0;
                if (is_blank(l + q, ln - q)) flush(&st);
                else pend_line(&st, P_QUOTE, l + q, ln - q, ls, le);
                st.blank_before = 0;
                continue;
            }
            if (st.pk == P_QUOTE && !st.blank_before) { /* lazy continuation */
                pend_line(&st, P_QUOTE, l, ln, ls, le);
                continue;
            }
        }

        /* GFM table: header row followed by a delimiter row */
        if (st.pk != P_PARA && memchr(l, '|', ln) && pos < st.len) {
            const char *nl2 = st.src + pos;
            const char *e2 = memchr(nl2, '\n', st.len - pos);
            size_t n2 = e2 ? (size_t)(e2 - nl2) : st.len - pos;
            size_t k2 = skip_cols(nl2, n2, off);
            size_t dcols = table_delim_cols(nl2 + k2, n2 - k2);
            size_t hs[MD_MAX_COLS], he[MD_MAX_COLS];
            size_t hcols = table_split(l, ln, hs, he, MD_MAX_COLS);
            if (dcols && dcols == hcols && hcols <= MD_MAX_COLS) {
                /* collect body row line ranges */
                size_t rows_cap = 16, nrows = 1, r, c, tend;
                size_t *rs, *re;
                ux_block *b;
                flush(&st);
                pos = e2 ? pos + n2 + 1 : st.len;
                tend = ls + n + 1 + n2;
                rs = (size_t *)ux_arena_alloc(&doc->arena, rows_cap * sizeof(size_t) * 2);
                if (!rs) { st.oom = 1; break; }
                re = rs + rows_cap;
                rs[0] = ls;
                re[0] = le;
                while (pos < st.len) {
                    const char *rl = st.src + pos;
                    const char *e3 = memchr(rl, '\n', st.len - pos);
                    size_t n3 = e3 ? (size_t)(e3 - rl) : st.len - pos;
                    size_t ftmp, itmp, jtmp, ht, het;
                    char ctmp;
                    if (is_blank(rl, n3) || fence_open(rl, n3, &ctmp, &itmp, &jtmp) || atx_heading(rl, n3, &ht, &het))
                        break;
                    (void)ftmp;
                    if (nrows == rows_cap) {
                        size_t *nr = (size_t *)ux_arena_alloc(&doc->arena, rows_cap * 4 * sizeof(size_t));
                        if (!nr) { st.oom = 1; break; }
                        memcpy(nr, rs, rows_cap * sizeof(size_t));
                        memcpy(nr + rows_cap * 2, re, rows_cap * sizeof(size_t));
                        rs = nr;
                        re = nr + rows_cap * 2;
                        rows_cap *= 2;
                    }
                    rs[nrows] = pos;
                    re[nrows] = pos + n3;
                    nrows++;
                    tend = pos + n3;
                    pos = e3 ? pos + n3 + 1 : st.len;
                }
                if (st.oom) break;
                b = ux_doc_new_block(doc, UX_TABLE);
                if (!b || !ux_doc_table_alloc(b, doc, nrows, hcols)) { st.oom = 1; break; }
                b->header_rows = 1;
                for (r = 0; r < nrows; r++) {
                    const char *rl = st.src + rs[r];
                    size_t rn = re[r] - rs[r], k3 = skip_cols(rl, rn, off);
                    size_t cs[MD_MAX_COLS], ce[MD_MAX_COLS], got;
                    got = table_split(rl + k3, rn - k3, cs, ce, MD_MAX_COLS);
                    for (c = 0; c < hcols && c < got; c++)
                        table_cell(&st, &b->cells[r * hcols + c], rl + k3 + cs[c], ce[c] - cs[c]);
                }
                b->prov.char_start = ls;
                b->prov.char_len = tend - ls;
                ux_doc_push(doc, b);
                st.n_lists = 0;
                st.blank_before = 0;
                continue;
            }
        }

        /* list item (a marker interrupting a paragraph must be non-empty;
         * ordered ones must start at 1, per CommonMark) */
        if (list_marker(line, n, &mind, &ccol, &cst, &ordered)) {
            int ok = 1;
            if (st.pk == P_PARA && !st.n_lists) {
                if (cst >= n) ok = 0;
                else if (ordered) {
                    size_t k = skip_cols(line, n, mind);
                    ok = line[k] == '1' && (line[k + 1] == '.' || line[k + 1] == ')');
                }
            }
            if (ok) {
                int sibling = 0;
                flush(&st);
                while (st.n_lists) {
                    md_list *top = &st.lists[st.n_lists - 1];
                    if (mind >= top->content_indent) break; /* nested in top */
                    if (mind + 3 >= top->marker_indent && mind < top->content_indent &&
                        (st.n_lists == 1 || mind >= st.lists[st.n_lists - 2].content_indent)) {
                        sibling = 1;
                        break;
                    }
                    st.n_lists--;
                }
                if (sibling) {
                    md_list *top = &st.lists[st.n_lists - 1];
                    if (top->ordered != ordered) top->list_id = ux_doc_new_list(doc);
                    top->ordered = ordered;
                    top->marker_indent = mind;
                    top->content_indent = ccol;
                } else if (st.n_lists < MD_MAX_LISTS) {
                    md_list *nl = &st.lists[st.n_lists++];
                    nl->marker_indent = mind;
                    nl->content_indent = ccol;
                    nl->ordered = ordered;
                    nl->list_id = ux_doc_new_list(doc);
                } else {
                    st.lists[st.n_lists - 1].content_indent = ccol; /* depth cap */
                }
                st.item_depth = st.n_lists - 1;
                st.item_ordered = ordered;
                st.item_list = st.lists[st.n_lists - 1].list_id;
                st.pk = P_ITEM;
                st.pstart = ls;
                st.pend_end = le;
                ux_buf_reset(&st.pend);
                if (cst < n) ux_buf_put(&st.pend, line + cst, n - cst);
                st.blank_before = 0;
                continue;
            }
        }

        /* paragraph text: continuation of an item, or a new paragraph */
        if (st.pk == P_ITEM) {
            pend_line(&st, P_ITEM, l, ln, ls, le);
        } else {
            if (st.pk != P_PARA && !(st.n_lists && line != l)) st.n_lists = 0;
            pend_line(&st, P_PARA, l, ln, ls, le);
        }
        st.blank_before = 0;
    }
    if (!st.oom) flush(&st);
    ux_buf_free(&st.pend);
    ux_buf_free(&text);
    if (st.oom) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "md: out of memory");
    return 0;
}
