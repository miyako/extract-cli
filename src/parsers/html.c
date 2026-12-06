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
    int       saw_title; /* <title> elements opened */
    size_t    title_end; /* where the first one ends in title */
    ux_buf    title;
    int       oom;
    int       max_depth;
    /* inline formatting of the text in acc */
    unsigned  fcnt[7];   /* open tags per UX_F_* bit */
    struct { size_t off, len; } links[H_MAX_LIST];
    int       n_links;   /* open <a> elements, may exceed H_MAX_LIST */
    ux_buf    hrefs;
    struct h_mark { size_t pos; unsigned fmt; size_t hoff, hlen; } *marks;
    size_t    n_marks, cap_marks;
    /* figures: the first picture takes the figcaption */
    int       fig_depth;
    ux_block *fig_pic;
    int       fig_captioned;
    int       in_figcap;
    ux_rich   fig_cap;   /* a figcaption seen before its picture */
    ux_block *later[H_MAX_LIST]; /* pictures inside a paragraph: after it */
    int       n_later;
    /* docling's furniture layer: what precedes the first heading, footers */
    int       furn;      /* infer it (a whole page, not an e-mail body) */
    int       footer;    /* open <footer> elements */
    ux_block *footer_from;  /* the last block before the outermost footer */
    int       body_seen; /* a heading outside lists and cells was opened */
    ux_block *body_from; /* the last block before it */
    ux_block *start;     /* the last block before this document */
} h_state;

/* blocks after `from` (NULL: the doc's first) up to and including `to` */
static void set_furniture(ux_doc *d, ux_block *from, const ux_block *to)
{
    ux_block *b = from ? from->next : d->head;
    for (; b; b = b->next) {
        b->furniture = 1;
        if (b == to) break;
    }
}

static unsigned cur_fmt(const h_state *st)
{
    unsigned f = 0, k;
    for (k = 0; k < 7; k++)
        if (st->fcnt[k]) f |= 1u << k;
    return f;
}

/* note the formatting in force from the current end of acc on */
static void mark(h_state *st)
{
    struct h_mark *m;
    unsigned f = cur_fmt(st);
    size_t hoff = 0, hlen = 0;
    if (st->n_links) {
        int top = (st->n_links > H_MAX_LIST ? H_MAX_LIST : st->n_links) - 1;
        hoff = st->links[top].off;
        hlen = st->links[top].len;
    }
    if (st->n_marks) {
        m = &st->marks[st->n_marks - 1];
        if (m->fmt == f && m->hlen == hlen && m->hoff == hoff) return;
        if (m->pos == st->acc.n) {
            m->fmt = f;
            m->hoff = hoff;
            m->hlen = hlen;
            return;
        }
    } else if (!f && !hlen) {
        return;
    }
    if (st->n_marks == st->cap_marks) {
        size_t nc = st->cap_marks ? st->cap_marks * 2 : 16;
        struct h_mark *nm = (struct h_mark *)realloc(st->marks, nc * sizeof *nm);
        if (!nm) { st->oom = 1; return; }
        st->marks = nm;
        st->cap_marks = nc;
    }
    m = &st->marks[st->n_marks++];
    m->pos = st->acc.n;
    m->fmt = f;
    m->hoff = hoff;
    m->hlen = hlen;
}

/* ---------- block emission ---------- */

/* the text of acc as formatted runs */
static void acc_rich(const h_state *st, ux_rich *r)
{
    size_t m, pos = 0;
    for (m = 0; m <= st->n_marks; m++) {
        size_t end = m < st->n_marks ? st->marks[m].pos : st->acc.n;
        const struct h_mark *pm = m ? &st->marks[m - 1] : NULL;
        if (end > pos)
            ux_rich_put(r, st->acc.p + pos, end - pos, pm ? pm->fmt : 0,
                        pm && pm->hlen ? st->hrefs.p + pm->hoff : NULL, pm ? pm->hlen : 0);
        pos = end;
    }
}

static void acc_clear(h_state *st)
{
    ux_buf_reset(&st->acc);
    st->n_marks = 0;
    mark(st);
}

static int blank(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!ux_is_space((unsigned char)s[i])) return 0;
    return 1;
}

static void push_later(h_state *st)
{
    int k;
    for (k = 0; k < st->n_later; k++) ux_doc_push(st->doc, st->later[k]);
    st->n_later = 0;
}

static void emit_acc(h_state *st)
{
    ux_buf c;
    ux_block *b;
    int kind = st->acc_kind;
    ux_buf_init(&c);
    ux_collapse_ws(&c, st->acc.p ? st->acc.p : "", st->acc.n);
    if (c.n == 0 && (kind != UX_LIST_ITEM || !st->in_li)) {
        ux_buf_free(&c);
        ux_buf_reset(&st->acc);
        st->n_marks = 0;
        mark(st);
        push_later(st);
        return;
    }
    if (st->quote && kind == UX_PARAGRAPH) kind = UX_QUOTE;
    if (c.n == 0 || !st->n_marks) {
        b = ux_doc_add_text(st->doc, (ux_kind)kind, st->acc_level, c.p ? c.p : "", c.n);
    } else { /* formatted runs */
        ux_rich r;
        ux_rich_init(&r);
        acc_rich(st, &r);
        b = ux_doc_add_rich(st->doc, (ux_kind)kind, st->acc_level, &r,
                            UX_RICH_COLLAPSE | (kind == UX_HEADING ? UX_RICH_UNIFORM : 0));
        ux_rich_free(&r);
    }
    ux_buf_free(&c);
    ux_buf_reset(&st->acc);
    st->n_marks = 0;
    mark(st); /* formatting still open carries into the next block */
    if (!b) { st->oom = 1; return; }
    push_later(st);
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
        if (st->saw_title && st->title_end == (size_t)-1) st->title_end = st->title.n; /* soup.title: the first */
        if (st->in_title) st->saw_title++;
        return;
    }
    if (!strcmp(tag, "head")) return;

    if (tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6' && tag[2] == '\0') {
        if (st->table && st->table->in_cell) return;
        if (!closing) {
            begin_block(st, UX_HEADING, tag[1] - '0');
            if (!st->body_seen && !st->n_lists && !st->table) {
                st->body_seen = 1; /* from here on the body layer */
                st->body_from = st->doc->tail;
            }
        }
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
    {
        static const struct { const char *tag; int bit; } fmts[] = {
            {"b", 0}, {"strong", 0}, {"i", 1}, {"em", 1}, {"var", 1}, {"u", 2}, {"ins", 2}, {"s", 3},
            {"del", 3}, {"strike", 3}, {"sub", 4}, {"sup", 5}, {"code", 6}, {"kbd", 6}, {"samp", 6}, {NULL, 0}};
        int k;
        for (k = 0; fmts[k].tag; k++)
            if (!strcmp(tag, fmts[k].tag)) {
                if (self_closing) return;
                if (!closing) st->fcnt[fmts[k].bit]++;
                else if (st->fcnt[fmts[k].bit]) st->fcnt[fmts[k].bit]--;
                mark(st);
                return;
            }
    }
    if (!strcmp(tag, "a")) {
        if (self_closing) return;
        if (!closing) {
            const char *v;
            size_t vn;
            if (st->n_links < H_MAX_LIST) {
                int i2 = st->n_links;
                if (get_attr(attrs, an, "href", &v, &vn) && vn) {
                    size_t k = 0;
                    st->links[i2].off = st->hrefs.n;
                    while (k < vn) {
                        if (v[k] == '&') {
                            size_t e = ux_entity_decode(v + k, vn - k, &st->hrefs);
                            if (e) { k += e; continue; }
                        }
                        ux_buf_putc(&st->hrefs, v[k++]);
                    }
                    st->links[i2].len = st->hrefs.n - st->links[i2].off;
                } else if (i2) { /* no target: the enclosing link goes on */
                    st->links[i2] = st->links[i2 - 1];
                } else {
                    st->links[i2].off = st->links[i2].len = 0;
                }
            }
            st->n_links++;
        } else if (st->n_links) {
            st->n_links--;
        }
        mark(st);
        return;
    }
    if (!strcmp(tag, "img")) {
        const char *v;
        size_t vn;
        ux_block *b;
        /* inside cells, list items and captions the text flow is kept */
        if (closing || (st->table && st->table->in_cell) || st->in_li || st->in_figcap) return;
        b = ux_doc_new_block(st->doc, UX_PICTURE);
        if (!b) { st->oom = 1; return; }
        /* in the middle of a paragraph the picture follows it, as in docling */
        if (!blank(st->acc.p ? st->acc.p : "", st->acc.n) && st->n_later < H_MAX_LIST) st->later[st->n_later++] = b;
        else ux_doc_push(st->doc, b);
        if (get_attr(attrs, an, "alt", &v, &vn) && !blank(v, vn)) { /* alt text, linked as the image is */
            ux_rich r;
            ux_buf alt;
            size_t k = 0;
            ux_rich_init(&r);
            ux_buf_init(&alt);
            while (k < vn) {
                if (v[k] == '&') {
                    size_t e = ux_entity_decode(v + k, vn - k, &alt);
                    if (e) { k += e; continue; }
                }
                ux_buf_putc(&alt, v[k++]);
            }
            if (st->n_links) {
                int top = (st->n_links > H_MAX_LIST ? H_MAX_LIST : st->n_links) - 1;
                ux_rich_put(&r, alt.p, alt.n, 0, st->hrefs.p + st->links[top].off, st->links[top].len);
            } else {
                ux_rich_put(&r, alt.p, alt.n, 0, NULL, 0);
            }
            if (ux_block_set_rich(st->doc, b, &r, UX_RICH_COLLAPSE | UX_RICH_UNIFORM)) st->oom = 1;
            ux_rich_free(&r);
            ux_buf_free(&alt);
        }
        if (st->fig_depth && !st->fig_pic) {
            st->fig_pic = b;
            if (st->fig_cap.n) {
                if (ux_block_set_rich(st->doc, b, &st->fig_cap, UX_RICH_COLLAPSE | UX_RICH_UNIFORM)) st->oom = 1;
                st->fig_captioned = 1;
                ux_rich_reset(&st->fig_cap);
            }
        }
        return;
    }
    if (!strcmp(tag, "figure") && !(st->table && st->table->in_cell) && !st->in_li) {
        if (self_closing) return;
        end_block(st);
        if (!closing) {
            if (st->fig_depth++ == 0) {
                st->fig_pic = NULL;
                st->fig_captioned = 0;
                ux_rich_reset(&st->fig_cap);
            }
        } else if (st->fig_depth && --st->fig_depth == 0) {
            if (st->fig_cap.n) { /* a caption without a picture stays a paragraph */
                if (!ux_doc_add_rich(st->doc, UX_PARAGRAPH, 0, &st->fig_cap, UX_RICH_COLLAPSE)) st->oom = 1;
                ux_rich_reset(&st->fig_cap);
            }
        }
        return;
    }
    if (!strcmp(tag, "figcaption") && st->fig_depth && !(st->table && st->table->in_cell) && !st->in_li) {
        if (self_closing) return;
        if (!closing) {
            begin_block(st, UX_PARAGRAPH, 0);
            st->in_figcap = 1;
        } else if (st->in_figcap) {
            st->in_figcap = 0;
            if (!blank(st->acc.p ? st->acc.p : "", st->acc.n) && !st->fig_captioned) {
                ux_rich r;
                ux_rich_init(&r);
                acc_rich(st, &r);
                if (st->fig_pic) {
                    if (ux_block_set_rich(st->doc, st->fig_pic, &r, UX_RICH_COLLAPSE | UX_RICH_UNIFORM))
                        st->oom = 1;
                } else {
                    ux_rich_reset(&st->fig_cap);
                    ux_rich_append(&st->fig_cap, &r);
                    if (st->fig_cap.oom) st->oom = 1;
                }
                st->fig_captioned = 1;
                ux_rich_free(&r);
                acc_clear(st);
            } else {
                end_block(st);
            }
        }
        return;
    }
    if (!strcmp(tag, "footer") && st->furn && !(st->table && st->table->in_cell) && !st->in_li) {
        end_block(st);
        if (!closing) {
            if (st->footer++ == 0) st->footer_from = st->doc->tail;
        } else if (st->footer && --st->footer == 0 && st->doc->tail != st->footer_from) {
            set_furniture(st->doc, st->footer_from, st->doc->tail);
        }
        return;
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
    st.furn = !o->html_fragment;
    st.start = doc->tail;
    st.title_end = (size_t)-1;
    ux_buf_init(&st.acc);
    ux_buf_init(&st.pre_buf);
    ux_buf_init(&st.title);
    ux_buf_init(&st.hrefs);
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
        push_later(&st);
        if (st.footer && doc->tail != st.footer_from) set_furniture(doc, st.footer_from, doc->tail);
        if (st.furn && st.body_seen && st.body_from != st.start)
            set_furniture(doc, st.start, st.body_from);
        if (st.furn) { /* docling: the <title>, first, in the furniture layer */
            const char *t = st.title.p ? st.title.p : "";
            size_t tn = st.title.n < st.title_end ? st.title.n : st.title_end;
            while (tn && isspace((unsigned char)*t)) { t++; tn--; }
            while (tn && isspace((unsigned char)t[tn - 1])) tn--;
            if (st.saw_title) {
                ux_block *b = ux_doc_add_text(doc, UX_HEADING, 1, t, tn);
                if (!b) st.oom = 1;
                else { /* move it to the front of this document */
                    ux_block *prev = st.start, *p;
                    b->furniture = 1;
                    if (prev ? prev->next != b : doc->head != b) {
                        for (p = prev ? prev : doc->head; p->next != b; p = p->next)
                            ;
                        p->next = NULL;
                        doc->tail = p;
                        if (prev) { b->next = prev->next; prev->next = b; }
                        else { b->next = doc->head; doc->head = b; }
                    }
                }
            }
        }
    } else {
        table_free(st.table);
    }
    /* <title> is collected but, as in docling, not emitted into the body. */
    ux_buf_free(&st.acc);
    ux_buf_free(&st.pre_buf);
    ux_buf_free(&st.title);
    ux_buf_free(&st.hrefs);
    ux_rich_free(&st.fig_cap);
    free(st.marks);
    ux_buf_free(&src);
    if (st.oom) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "html: out of memory");
    return 0;
}
