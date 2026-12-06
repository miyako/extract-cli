/* html.c - HTML to IR without a DOM.
 *
 * A forgiving tokenizer streams tags and text; a small state machine maps
 * h1-h6, p, li (ul/ol nesting), table/tr/td/th (with colspan/rowspan),
 * pre, blockquote and generic block containers onto IR blocks.
 * script/style/template/head content is skipped. Charset: BOM, then
 * <meta charset>, then the --charset option, then UTF-8 / Windows-1252.
 */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"

#define H_MAX_LIST 16
#define H_MAX_COLS 512
#define H_MAX_ROWS 100000

typedef struct {
    ux_buf  text;     /* cell text, whitespace collapsed later */
    size_t  colspan, rowspan;
    int     header;
} h_cell;

typedef struct {
    h_cell *cells;
    size_t  n, cap;
} h_row;

typedef struct {
    h_row  *rows;
    size_t  n, cap;
    int     in_cell;
    int     thead;      /* inside <thead> */
    size_t  nested;     /* depth of tables nested inside a cell */
} h_table;

typedef struct {
    ux_doc   *doc;
    ux_buf    acc;       /* inline text of the current block */
    int       acc_kind;  /* UX_PARAGRAPH, UX_HEADING, UX_LIST_ITEM, UX_QUOTE */
    int       acc_level;
    size_t    acc_start;
    int       pre;       /* inside <pre> */
    ux_buf    pre_buf;
    size_t    pre_start;
    int       quote;     /* blockquote depth */
    struct { unsigned id; int ordered; } lists[H_MAX_LIST];
    int       n_lists;
    int       in_li;     /* li text pending at current list depth */
    h_table  *table;     /* outermost open table, NULL if none */
    int       skip;      /* inside script/style/... */
    char      skip_tag[16];
    int       in_title;
    ux_buf    title;
    int       oom;
    int       max_depth;
} h_state;

/* ---------- block emission ---------- */

static void emit_acc(h_state *st)
{
    ux_buf c;
    ux_block *b;
    int kind = st->acc_kind;
    ux_buf_init(&c);
    ux_collapse_ws(&c, st->acc.p ? st->acc.p : "", st->acc.n);
    ux_buf_reset(&st->acc);
    if (c.n == 0 && kind != UX_LIST_ITEM) { ux_buf_free(&c); return; }
    if (c.n == 0 && kind == UX_LIST_ITEM && !st->in_li) { ux_buf_free(&c); return; }
    if (st->quote && kind == UX_PARAGRAPH) kind = UX_QUOTE;
    b = ux_doc_add_text(st->doc, (ux_kind)kind, st->acc_level, c.p ? c.p : "", c.n);
    ux_buf_free(&c);
    if (!b) { st->oom = 1; return; }
    if (kind == UX_LIST_ITEM && st->n_lists) {
        /* lists nested deeper than H_MAX_LIST share the deepest slot */
        int top = (st->n_lists > H_MAX_LIST ? H_MAX_LIST : st->n_lists) - 1;
        b->list_id = st->lists[top].id;
        b->ordered = st->lists[top].ordered;
        b->level = top;
    }
}

/* Flush pending inline text and start a new block of the given kind. */
static void begin_block(h_state *st, int kind, int level)
{
    if (st->table && st->table->in_cell) return; /* blocks inside cells become cell text */
    if (st->acc.n) emit_acc(st);
    else if (st->acc_kind == UX_LIST_ITEM && st->in_li) emit_acc(st);
    st->in_li = 0;
    st->acc_kind = kind;
    st->acc_level = level;
}

static void end_block(h_state *st)
{
    if (st->table && st->table->in_cell) {
        ux_buf_putc(&st->table->rows[st->table->n - 1].cells[st->table->rows[st->table->n - 1].n - 1].text, ' ');
        return;
    }
    if (st->acc.n || (st->acc_kind == UX_LIST_ITEM && st->in_li)) emit_acc(st);
    st->in_li = 0;
    /* text after a closed block inside an li continues the li? keep simple:
     * it becomes a paragraph (or a quote inside blockquote). */
    st->acc_kind = UX_PARAGRAPH;
    st->acc_level = 0;
}

static ux_buf *text_sink(h_state *st)
{
    if (st->in_title) return &st->title;
    if (st->pre) return &st->pre_buf;
    if (st->table && st->table->in_cell) {
        h_row *r = &st->table->rows[st->table->n - 1];
        return &r->cells[r->n - 1].text;
    }
    return &st->acc;
}

/* ---------- tables ---------- */

static void table_free(h_table *t)
{
    size_t r, c;
    if (!t) return;
    for (r = 0; r < t->n; r++) {
        for (c = 0; c < t->rows[r].n; c++) ux_buf_free(&t->rows[r].cells[c].text);
        free(t->rows[r].cells);
    }
    free(t->rows);
    free(t);
}

static void table_row(h_state *st)
{
    h_table *t = st->table;
    if (t->n >= H_MAX_ROWS) return;
    if (t->n == t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 16;
        h_row *nr = (h_row *)realloc(t->rows, cap * sizeof *nr);
        if (!nr) { st->oom = 1; return; }
        t->rows = nr;
        t->cap = cap;
    }
    memset(&t->rows[t->n], 0, sizeof(h_row));
    t->n++;
    t->in_cell = 0;
}

static size_t attr_num(const char *v, size_t vn)
{
    size_t i, x = 0;
    for (i = 0; i < vn && isdigit((unsigned char)v[i]) && x < 100000; i++) x = x * 10 + (size_t)(v[i] - '0');
    return x;
}

static void table_cell(h_state *st, int header, size_t colspan, size_t rowspan)
{
    h_table *t = st->table;
    h_row *r;
    if (t->n == 0) table_row(st);
    if (st->oom || t->n == 0) return;
    r = &t->rows[t->n - 1];
    if (r->n >= H_MAX_COLS) { t->in_cell = 0; return; }
    if (r->n == r->cap) {
        size_t cap = r->cap ? r->cap * 2 : 8;
        h_cell *nc = (h_cell *)realloc(r->cells, cap * sizeof *nc);
        if (!nc) { st->oom = 1; return; }
        r->cells = nc;
        r->cap = cap;
    }
    memset(&r->cells[r->n], 0, sizeof(h_cell));
    ux_buf_init(&r->cells[r->n].text);
    r->cells[r->n].colspan = colspan ? (colspan > 1000 ? 1000 : colspan) : 1;
    r->cells[r->n].rowspan = rowspan ? (rowspan > 65534 ? 65534 : rowspan) : 1;
    r->cells[r->n].header = header || t->thead;
    r->n++;
    t->in_cell = 1;
}

/* Lay the rows out on a grid, honoring spans; spanned cells repeat the text
 * (as docling's grid does). */
static void table_finish(h_state *st)
{
    h_table *t = st->table;
    size_t r, c, rows = 0, cols = 0, k;
    unsigned char *occ = NULL;
    ux_block *b;
    int all_header_row0 = 1;

    st->table = NULL;
    if (!t) return;
    /* drop empty trailing rows */
    for (r = 0; r < t->n; r++)
        if (t->rows[r].n) rows = r + 1;
    for (r = 0; r < rows; r++) {
        size_t w = 0;
        for (c = 0; c < t->rows[r].n; c++) w += t->rows[r].cells[c].colspan;
        if (w > cols) cols = w;
    }
    if (cols > H_MAX_COLS) cols = H_MAX_COLS;
    if (!rows || !cols) { table_free(t); return; }
    /* rowspans may extend the table */
    {
        size_t extra = rows;
        for (r = 0; r < rows; r++)
            for (c = 0; c < t->rows[r].n; c++)
                if (r + t->rows[r].cells[c].rowspan > extra) extra = r + t->rows[r].cells[c].rowspan;
        if (extra > rows + 1000) extra = rows + 1000;
        rows = extra;
    }
    b = ux_doc_new_block(st->doc, UX_TABLE);
    occ = (unsigned char *)calloc(rows * cols, 1);
    if (!b || !occ || !ux_doc_table_alloc(b, st->doc, rows, cols)) {
        st->oom = 1;
        free(occ);
        table_free(t);
        return;
    }
    for (r = 0; r < t->n && r < rows; r++) {
        size_t col = 0;
        for (c = 0; c < t->rows[r].n; c++) {
            h_cell *cell = &t->rows[r].cells[c];
            ux_buf clean;
            ux_str s;
            size_t dr, dc;
            while (col < cols && occ[r * cols + col]) col++;
            if (col >= cols) break;
            ux_buf_init(&clean);
            ux_collapse_ws(&clean, cell->text.p ? cell->text.p : "", cell->text.n);
            s = ux_doc_str(st->doc, clean.p ? clean.p : "", clean.n);
            ux_buf_free(&clean);
            if (r == 0 && !cell->header) all_header_row0 = 0;
            for (dr = 0; dr < cell->rowspan && r + dr < rows; dr++)
                for (dc = 0; dc < cell->colspan && col + dc < cols; dc++) {
                    occ[(r + dr) * cols + col + dc] = 1;
                    b->cells[(r + dr) * cols + col + dc] = s;
                }
            col += cell->colspan;
        }
        if (r == 0 && t->rows[0].n == 0) all_header_row0 = 0;
    }
    /* trim rows that ended up completely empty at the end */
    while (b->rows > 1) {
        int empty = 1;
        for (k = 0; k < cols; k++)
            if (b->cells[(b->rows - 1) * cols + k].n) { empty = 0; break; }
        if (!empty) break;
        b->rows--;
    }
    b->header_rows = all_header_row0 ? 1 : 0;
    ux_doc_push(st->doc, b);
    free(occ);
    table_free(t);
}

/* ---------- tokenizer helpers ---------- */

static int ci_eq(const char *a, size_t an, const char *b)
{
    size_t i;
    if (strlen(b) != an) return 0;
    for (i = 0; i < an; i++)
        if (tolower((unsigned char)a[i]) != b[i]) return 0;
    return 1;
}

/* Find attribute value by name within a tag body. */
static int get_attr(const char *s, size_t n, const char *name, const char **v, size_t *vn)
{
    size_t i = 0;
    while (i < n) {
        size_t ks, ke;
        while (i < n && (ux_is_space((unsigned char)s[i]) || s[i] == '/')) i++;
        ks = i;
        while (i < n && !ux_is_space((unsigned char)s[i]) && s[i] != '=' && s[i] != '>' && s[i] != '/') i++;
        ke = i;
        while (i < n && ux_is_space((unsigned char)s[i])) i++;
        if (i < n && s[i] == '=') {
            size_t vs, ve;
            i++;
            while (i < n && ux_is_space((unsigned char)s[i])) i++;
            if (i < n && (s[i] == '"' || s[i] == '\'')) {
                char q = s[i++];
                vs = i;
                while (i < n && s[i] != q) i++;
                ve = i;
                if (i < n) i++;
            } else {
                vs = i;
                while (i < n && !ux_is_space((unsigned char)s[i]) && s[i] != '>') i++;
                ve = i;
            }
            if (ci_eq(s + ks, ke - ks, name)) { *v = s + vs; *vn = ve - vs; return 1; }
        } else if (ke == ks) {
            i++;
        } else if (ci_eq(s + ks, ke - ks, name)) {
            *v = "";
            *vn = 0;
            return 1;
        }
    }
    return 0;
}

/* Charset from <meta charset=...> or http-equiv content, in the first 4 KiB. */
static ux_charset meta_charset(const uint8_t *d, size_t n)
{
    size_t lim = n < 4096 ? n : 4096, i;
    for (i = 0; i + 5 < lim; i++) {
        if (d[i] == '<' && (d[i + 1] | 0x20) == 'm' && (d[i + 2] | 0x20) == 'e' && (d[i + 3] | 0x20) == 't' &&
            (d[i + 4] | 0x20) == 'a') {
            size_t e = i;
            const char *v;
            size_t vn;
            while (e < lim && d[e] != '>') e++;
            if (get_attr((const char *)d + i + 5, e - i - 5, "charset", &v, &vn)) {
                ux_charset cs = ux_charset_from_name(v, vn);
                if (cs == UX_CS_LATIN1 || cs == UX_CS_ASCII) cs = UX_CS_CP1252; /* WHATWG */
                if (cs != UX_CS_UNKNOWN) return cs;
            }
            if (get_attr((const char *)d + i + 5, e - i - 5, "content", &v, &vn)) {
                size_t k;
                for (k = 0; k + 8 <= vn; k++) {
                    if (strncmp(v + k, "charset=", 8) == 0 || strncmp(v + k, "CHARSET=", 8) == 0) {
                        size_t s = k + 8, t = s;
                        ux_charset cs;
                        while (t < vn && v[t] != ';' && !ux_is_space((unsigned char)v[t])) t++;
                        cs = ux_charset_from_name(v + s, t - s);
                        if (cs == UX_CS_LATIN1 || cs == UX_CS_ASCII) cs = UX_CS_CP1252;
                        if (cs != UX_CS_UNKNOWN) return cs;
                    }
                }
            }
        }
    }
    return UX_CS_UNKNOWN;
}

static void put_text(h_state *st, const char *s, size_t n)
{
    ux_buf *sink = text_sink(st);
    size_t i = 0;
    while (i < n) {
        if (s[i] == '&') {
            size_t k = ux_entity_decode(s + i, n - i, sink);
            if (k) { i += k; continue; }
        }
        ux_buf_putc(sink, s[i]);
        i++;
    }
}

static int is_block_tag(const char *t, size_t n)
{
    static const char *const tags[] = {"div", "section", "article", "main", "header", "footer", "nav",
                                       "aside", "address", "figure", "figcaption", "form", "fieldset",
                                       "details", "summary", "dl", "dt", "dd", "center", "hgroup",
                                       "caption", "legend", "body", "html", NULL};
    int k;
    for (k = 0; tags[k]; k++)
        if (ci_eq(t, n, tags[k])) return 1;
    return 0;
}

static void handle_tag(h_state *st, const char *name, size_t nn, const char *attrs, size_t an, int closing,
                       int self_closing)
{
    char tag[16];
    size_t i;
    if (nn >= sizeof tag) return;
    for (i = 0; i < nn; i++) tag[i] = (char)tolower((unsigned char)name[i]);
    tag[nn] = '\0';

    if (!closing && (!strcmp(tag, "script") || !strcmp(tag, "style") || !strcmp(tag, "template") ||
                     !strcmp(tag, "noscript") || !strcmp(tag, "svg") || !strcmp(tag, "math") ||
                     !strcmp(tag, "iframe") || !strcmp(tag, "object") || !strcmp(tag, "textarea") ||
                     !strcmp(tag, "select"))) {
        if (!self_closing) {
            st->skip = 1;
            memcpy(st->skip_tag, tag, nn + 1);
        }
        return;
    }
    if (!strcmp(tag, "title")) {
        st->in_title = !closing && !self_closing;
        return;
    }
    if (!strcmp(tag, "head")) return;

    if (tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6' && tag[2] == '\0') {
        if (st->table && st->table->in_cell) return;
        if (!closing) begin_block(st, UX_HEADING, tag[1] - '0');
        else end_block(st);
        return;
    }
    if (!strcmp(tag, "p")) {
        if (st->in_li && !closing) { /* <li><p>text</p></li> keeps li text */
            return;
        }
        if (!closing) begin_block(st, UX_PARAGRAPH, 0);
        else if (!st->in_li) end_block(st);
        return;
    }
    if (!strcmp(tag, "br")) {
        ux_buf *sink = text_sink(st);
        ux_buf_putc(sink, st->pre ? '\n' : ' ');
        return;
    }
    if (!strcmp(tag, "hr")) {
        if (!st->table) end_block(st);
        return;
    }
    if (!strcmp(tag, "ul") || !strcmp(tag, "ol") || !strcmp(tag, "menu")) {
        if (st->table && st->table->in_cell) return;
        if (!closing) {
            if (st->acc.n || st->in_li) emit_acc(st);
            st->in_li = 0;
            if (st->n_lists < H_MAX_LIST) {
                st->lists[st->n_lists].id = ux_doc_new_list(st->doc);
                st->lists[st->n_lists].ordered = tag[0] == 'o';
            }
            st->n_lists++;
            st->acc_kind = UX_PARAGRAPH;
        } else {
            end_block(st);
            if (st->n_lists) st->n_lists--;
        }
        return;
    }
    if (!strcmp(tag, "li")) {
        if (st->table && st->table->in_cell) {
            if (!closing) ux_buf_putc(text_sink(st), ' ');
            return;
        }
        if (!closing) {
            int depth = st->n_lists;
            if (!depth) { /* stray li: treat as an unordered list of one */
                st->lists[0].id = ux_doc_new_list(st->doc);
                st->lists[0].ordered = 0;
                st->n_lists = depth = 1;
            }
            if (st->acc.n || st->in_li) emit_acc(st);
            st->acc_kind = UX_LIST_ITEM;
            st->acc_level = (depth > H_MAX_LIST ? H_MAX_LIST : depth) - 1;
            st->in_li = 1;
        } else {
            end_block(st);
        }
        return;
    }
    if (!strcmp(tag, "pre")) {
        if (st->table && st->table->in_cell) return;
        if (!closing && !st->pre) {
            begin_block(st, UX_PARAGRAPH, 0);
            st->pre = 1;
            ux_buf_reset(&st->pre_buf);
        } else if (closing && st->pre) {
            ux_block *b;
            size_t s0 = 0;
            st->pre = 0;
            /* a newline right after <pre> is ignored (HTML spec) */
            if (st->pre_buf.n && st->pre_buf.p[0] == '\n') s0 = 1;
            ux_buf_rtrim(&st->pre_buf, "\n \t");
            if (st->pre_buf.n > s0) {
                b = ux_doc_add_text(st->doc, UX_CODE, 0, st->pre_buf.p + s0, st->pre_buf.n - s0);
                if (!b) st->oom = 1;
            }
            ux_buf_reset(&st->pre_buf);
        }
        return;
    }
    if (!strcmp(tag, "blockquote")) {
        if (st->table && st->table->in_cell) return;
        end_block(st);
        if (!closing) st->quote++;
        else if (st->quote) st->quote--;
        return;
    }
    if (!strcmp(tag, "table")) {
        if (!closing) {
            if (st->table) {
                if (st->table->in_cell) st->table->nested++;
                return;
            }
            end_block(st);
            st->table = (h_table *)calloc(1, sizeof(h_table));
            if (!st->table) st->oom = 1;
        } else if (st->table) {
            if (st->table->nested) { st->table->nested--; return; }
            table_finish(st);
        }
        return;
    }
    if (st->table && st->table->nested) {
        /* nested table: its cells are separated by spaces in the outer cell */
        if (!strcmp(tag, "td") || !strcmp(tag, "th") || !strcmp(tag, "tr")) ux_buf_putc(text_sink(st), ' ');
        return;
    }
    if (st->table) {
        if (!strcmp(tag, "thead")) { st->table->thead = !closing; return; }
        if (!strcmp(tag, "tr")) {
            if (!closing) table_row(st);
            else st->table->in_cell = 0;
            return;
        }
        if (!strcmp(tag, "td") || !strcmp(tag, "th")) {
            if (!closing) {
                const char *v;
                size_t vn, cs = 1, rs = 1;
                if (get_attr(attrs, an, "colspan", &v, &vn)) cs = attr_num(v, vn);
                if (get_attr(attrs, an, "rowspan", &v, &vn)) rs = attr_num(v, vn);
                table_cell(st, tag[1] == 'h', cs, rs);
            } else {
                st->table->in_cell = 0;
            }
            return;
        }
        if (!strcmp(tag, "caption")) return;
    }
    if (!strcmp(tag, "img")) {
        return; /* pictures are not represented yet */
    }
    if (is_block_tag(tag, nn)) {
        if (st->table && st->table->in_cell) { ux_buf_putc(text_sink(st), ' '); return; }
        if (st->in_li) { /* block wrapper inside li: keep li text */
            ux_buf_putc(&st->acc, ' ');
            return;
        }
        end_block(st);
        return;
    }
    /* td/tr outside tables or other inline tags: separate words where needed */
    if (!strcmp(tag, "td") || !strcmp(tag, "th")) ux_buf_putc(text_sink(st), ' ');
}

int ux_parse_html(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ux_buf src;
    h_state st;
    size_t i = 0, bom = 0;
    const char *s;
    size_t n;
    ux_charset cs = UX_CS_UNKNOWN;
    int rc;

    if (ux_sniff_bom(data, len, &bom) == UX_CS_UNKNOWN && o->charset == UX_CS_UNKNOWN)
        cs = meta_charset(data, len);
    rc = ux_text_input(data, len, o, cs, doc, &src, err);
    if (rc) return rc;

    memset(&st, 0, sizeof st);
    st.doc = doc;
    st.acc_kind = UX_PARAGRAPH;
    st.max_depth = o->max_depth;
    ux_buf_init(&st.acc);
    ux_buf_init(&st.pre_buf);
    ux_buf_init(&st.title);
    s = src.p ? src.p : "";
    n = src.n;

    while (i < n && !st.oom) {
        if (st.skip) { /* raw text element: jump to its end tag */
            size_t tl = strlen(st.skip_tag), k;
            for (k = i; k + 2 + tl <= n; k++)
                if (s[k] == '<' && s[k + 1] == '/' && ci_eq(s + k + 2, tl, st.skip_tag) &&
                    (k + 2 + tl == n || !isalnum((unsigned char)s[k + 2 + tl])))
                    break;
            if (k + 2 + tl > n) break;
            i = k;
        }
        if (s[i] != '<') {
            size_t j = i;
            while (j < n && s[j] != '<') j++;
            if (!st.skip) put_text(&st, s + i, j - i);
            i = j;
            continue;
        }
        /* comment */
        if (i + 3 < n && s[i + 1] == '!' && s[i + 2] == '-' && s[i + 3] == '-') {
            const char *e = NULL;
            size_t k;
            for (k = i + 4; k + 2 < n; k++)
                if (s[k] == '-' && s[k + 1] == '-' && s[k + 2] == '>') { e = s + k; break; }
            i = e ? (size_t)(e - s) + 3 : n;
            continue;
        }
        /* CDATA */
        if (i + 8 < n && memcmp(s + i, "<![CDATA[", 9) == 0) {
            size_t k = i + 9, e = n;
            for (; k + 2 < n; k++)
                if (s[k] == ']' && s[k + 1] == ']' && s[k + 2] == '>') { e = k; break; }
            if (!st.skip) ux_buf_put(text_sink(&st), s + i + 9, e - i - 9);
            i = e < n ? e + 3 : n;
            continue;
        }
        /* doctype / processing instruction */
        if (i + 1 < n && (s[i + 1] == '!' || s[i + 1] == '?')) {
            while (i < n && s[i] != '>') i++;
            i++;
            continue;
        }
        {
            size_t j = i + 1, ns, ne, as, ae;
            int closing = 0, self_closing = 0;
            if (j < n && s[j] == '/') { closing = 1; j++; }
            if (j >= n || !isalpha((unsigned char)s[j])) {
                /* not a tag: literal '<' */
                if (!st.skip) ux_buf_putc(text_sink(&st), '<');
                i++;
                continue;
            }
            ns = j;
            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '-' || s[j] == ':')) j++;
            ne = j;
            as = j;
            /* scan to '>' honoring quoted attribute values */
            while (j < n && s[j] != '>') {
                if (s[j] == '"' || s[j] == '\'') {
                    char q = s[j++];
                    while (j < n && s[j] != q) j++;
                }
                if (j < n) j++;
            }
            ae = j;
            if (ae > as && s[ae - 1] == '/') self_closing = 1;
            i = j < n ? j + 1 : n;

            {
                const char *nm = s + ns;
                size_t nn = ne - ns;
                const char *colon = memchr(nm, ':', nn); /* drop XML namespace prefix */
                if (colon) { nn -= (size_t)(colon + 1 - nm); nm = colon + 1; }
                if (st.skip) {
                    if (closing && ci_eq(nm, nn, st.skip_tag)) st.skip = 0;
                    continue;
                }
                handle_tag(&st, nm, nn, s + as, ae - as, closing, self_closing);
            }
        }
    }
    if (!st.oom) {
        if (st.table) table_finish(&st);
        if (st.pre && st.pre_buf.n) {
            if (!ux_doc_add_text(doc, UX_CODE, 0, st.pre_buf.p, st.pre_buf.n)) st.oom = 1;
        }
        if (st.acc.n || st.in_li) emit_acc(&st);
    } else {
        table_free(st.table);
    }
    /* <title> is collected but, as in docling, not emitted into the body. */
    ux_buf_free(&st.acc);
    ux_buf_free(&st.pre_buf);
    ux_buf_free(&st.title);
    ux_buf_free(&src);
    if (st.oom) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "html: out of memory");
    return 0;
}
