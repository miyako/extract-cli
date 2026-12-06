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
    ux_block *rich;   /* its blocks, when docling makes it a rich cell */
} h_cell;

typedef struct {
    h_cell *cells;
    size_t  n, cap;
} h_row;

#define H_MAX_NEST 8 /* tables in cells in tables...: deeper ones are flattened */

/* the block state outside a cell, while the cell's own blocks are made */
typedef struct {
    int       acc_kind, acc_level, in_li, n_lists, quote, fig_depth, in_figcap, fig_captioned, n_links;
    ux_block *fig_pic;
    unsigned  fcnt[7];
} h_outer;

typedef struct h_table {
    h_row  *rows;
    size_t  n, cap;
    int     in_cell;
    int     thead;      /* inside <thead> */
    size_t  nested;     /* depth of tables nested too deep: flattened into the cell */
    size_t  stray;      /* <table> tags inside the table but outside a cell */
    int     depth;      /* 0 for an outermost table */
    struct h_table *parent; /* the table whose cell holds this one */
    /* the current cell: what docling's _is_rich_table_cell looks at */
    ux_block *mark;     /* the last block before the cell's own */
    h_outer   outer;
    int       n_str;    /* non-blank text nodes */
    int       fmt_str;  /* ... with formatting or a link */
    int       n_blk;    /* p/div/li children of the cell */
    int       blk_depth;/* open p/div/li inside the cell */
    int       rich;     /* br, img, input, a nested table */
    int       in_cap;   /* inside its <caption> */
    ux_rich   caption;  /* its <caption> */
} h_table;

typedef struct {
    ux_doc   *doc;
    ux_buf    acc;       /* inline text of the current block */
    int       acc_kind;  /* UX_PARAGRAPH, UX_HEADING, UX_LIST_ITEM, UX_QUOTE */
    int       acc_level;
    int       acc_p;     /* acc is the content of a <p> */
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
        b->layer = UX_LAYER_FURNITURE;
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

/* docling's <br>: between formatted runs a run boundary (a space); in a
 * list item consecutive ones are one line break; in a paragraph two or
 * more start a new paragraph */
static void line_breaks(h_state *st, ux_block *b)
{
    char *t = (char *)b->text.p;
    size_t i, o, n = b->text.n;
    if (!memchr(t, '\n', n)) return;
    if (b->n_spans >= 2) {
        for (i = 0; i < n; i++)
            if (t[i] == '\n') t[i] = ' ';
        return;
    }
    if (b->kind == UX_LIST_ITEM) {
        for (i = o = 0; i < n; i++)
            if (t[i] != '\n' || !o || t[o - 1] != '\n') t[o++] = t[i];
        t[o] = '\0';
        b->text.n = o;
        if (b->n_spans) b->spans[0].len = o;
        return;
    }
    {   /* paragraphs: split at blank lines */
        size_t start = 0, end;
        for (i = 0; i + 1 < n; i++)
            if (t[i] == '\n' && t[i + 1] == '\n') break;
        if (i + 1 >= n) return;
        b->text.n = i;
        if (b->n_spans) b->spans[0].len = i;
        start = i;
        while (start < n) {
            ux_block *nb;
            while (start < n && t[start] == '\n') start++;
            if (start >= n) break;
            for (end = start; end < n && !(t[end] == '\n' && end + 1 < n && t[end + 1] == '\n'); end++)
                ;
            nb = ux_doc_add_text(st->doc, b->kind, b->level, t + start, end - start);
            if (!nb) { st->oom = 1; return; }
            if (b->n_spans) {
                nb->spans = (ux_span *)ux_arena_alloc(&st->doc->arena, sizeof(ux_span));
                if (!nb->spans) { st->oom = 1; return; }
                nb->spans[0] = b->spans[0];
                nb->spans[0].start = 0;
                nb->spans[0].len = end - start;
                nb->n_spans = 1;
            }
            start = end;
        }
        t[b->text.n] = '\0';
    }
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
    if (c.n == 0) {
        b = ux_doc_add_text(st->doc, (ux_kind)kind, st->acc_level, "", 0);
    } else { /* <br> is a line break in acc, white space in a heading */
        ux_rich r;
        ux_rich_init(&r);
        acc_rich(st, &r);
        b = ux_doc_add_rich(st->doc, (ux_kind)kind, st->acc_level, &r,
                            UX_RICH_COLLAPSE | (kind == UX_HEADING ? UX_RICH_UNIFORM | UX_RICH_FLAT : UX_RICH_KEEP_NL));
        ux_rich_free(&r);
        if (b) line_breaks(st, b);
        /* docling: a <p> of code alone is a code item */
        if (b && kind == UX_PARAGRAPH && st->acc_p && b->n_spans == 1 && (b->spans[0].fmt & UX_F_CODE) &&
            !b->spans[0].href.n) {
            b->kind = UX_CODE;
            b->spans = NULL;
            b->n_spans = 0;
        }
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
static ux_buf *cell_sink(h_state *st)
{
    h_row *r;
    if (!st->table || !st->table->in_cell || st->in_title) return NULL;
    r = &st->table->rows[st->table->n - 1];
    return &r->cells[r->n - 1].text;
}

static void begin_block(h_state *st, int kind, int level)
{
    ux_buf *cs = cell_sink(st);
    if (cs) ux_buf_putc(cs, ' '); /* the cell text: blocks apart */
    if (st->acc.n) emit_acc(st);
    else if (st->acc_kind == UX_LIST_ITEM && st->in_li) emit_acc(st);
    st->in_li = 0;
    st->acc_kind = kind;
    st->acc_level = level;
    st->acc_p = 0;
}

static void end_block(h_state *st)
{
    ux_buf *cs = cell_sink(st);
    if (cs) ux_buf_putc(cs, ' ');
    if (st->acc.n || (st->acc_kind == UX_LIST_ITEM && st->in_li)) emit_acc(st);
    st->in_li = 0;
    st->acc_p = 0;
    /* text after a closed block inside an li continues the li? keep simple:
     * it becomes a paragraph (or a quote inside blockquote). */
    st->acc_kind = UX_PARAGRAPH;
    st->acc_level = 0;
}

static ux_buf *text_sink(h_state *st)
{
    if (st->in_title) return &st->title;
    if (st->pre) return &st->pre_buf;
    return &st->acc;
}

/* text for the block being made and, inside a cell, the cell text */
static void put_raw(h_state *st, const char *s, size_t n)
{
    ux_buf *cs = cell_sink(st);
    ux_buf_put(text_sink(st), s, n);
    if (cs) ux_buf_put(cs, s, n);
}

/* ---------- tables ---------- */

static void table_free(h_table *t)
{
    size_t r, c;
    while (t) {
        h_table *up = t->parent;
        ux_rich_free(&t->caption);
        for (r = 0; r < t->n; r++) {
            for (c = 0; c < t->rows[r].n; c++) ux_buf_free(&t->rows[r].cells[c].text);
            free(t->rows[r].cells);
        }
        free(t->rows);
        free(t);
        t = up;
    }
}

static void handle_tag(h_state *st, const char *name, size_t nn, const char *attrs, size_t an, int closing,
                       int self_closing);

/* A cell's content is made as blocks, as docling walks a cell: they are
 * kept as the cell's own when docling would make it a rich cell. */
static void cell_begin(h_state *st)
{
    h_table *t = st->table;
    h_outer *o = &t->outer;
    push_later(st);
    o->acc_kind = st->acc_kind;
    o->acc_level = st->acc_level;
    o->in_li = st->in_li;
    o->n_lists = st->n_lists;
    o->quote = st->quote;
    o->fig_depth = st->fig_depth;
    o->in_figcap = st->in_figcap;
    o->fig_captioned = st->fig_captioned;
    o->fig_pic = st->fig_pic;
    o->n_links = st->n_links;
    memcpy(o->fcnt, st->fcnt, sizeof o->fcnt);
    st->acc_kind = UX_PARAGRAPH;
    st->acc_level = 0;
    st->in_li = st->n_lists = st->quote = st->fig_depth = st->in_figcap = st->fig_captioned = 0;
    st->fig_pic = NULL;
    st->n_links = 0; /* formatting does not reach into a cell (HTML's markers) */
    memset(st->fcnt, 0, sizeof st->fcnt);
    acc_clear(st);
    t->mark = st->doc->tail;
    t->n_str = t->fmt_str = t->n_blk = t->blk_depth = t->rich = 0;
}

static void cell_end(h_state *st)
{
    h_table *t = st->table;
    h_outer *o;
    h_row *r;
    ux_block *chain;
    if (!t || !t->in_cell) return;
    o = &t->outer;
    if (st->pre) handle_tag(st, "pre", 3, "", 0, 1, 0);
    end_block(st);
    push_later(st);
    ux_rich_reset(&st->fig_cap);
    chain = ux_doc_cut(st->doc, t->mark);
    r = &t->rows[t->n - 1];
    /* docling's _is_rich_table_cell (and a rich cell needs an item) */
    if (chain && (t->rich || t->n_blk > 1 || t->n_str > 1 || (t->n_str == 1 && t->fmt_str)))
        r->cells[r->n - 1].rich = chain;
    st->acc_kind = o->acc_kind;
    st->acc_level = o->acc_level;
    st->in_li = o->in_li;
    st->n_lists = o->n_lists;
    st->quote = o->quote;
    st->fig_depth = o->fig_depth;
    st->in_figcap = o->in_figcap;
    st->fig_captioned = o->fig_captioned;
    st->fig_pic = o->fig_pic;
    st->n_links = o->n_links;
    memcpy(st->fcnt, o->fcnt, sizeof o->fcnt);
    acc_clear(st);
    t->in_cell = 0;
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

    if (!t) return;
    cell_end(st);
    st->table = t->parent;
    t->parent = NULL;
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
    {   /* a table in a cell: the outer cell is rich and gets its text */
        ux_buf *cs = cell_sink(st);
        if (cs) {
            st->table->rich = 1;
            for (r = 0; r < t->n; r++)
                for (c = 0; c < t->rows[r].n; c++) {
                    ux_buf_putc(cs, ' ');
                    ux_buf_put(cs, t->rows[r].cells[c].text.p ? t->rows[r].cells[c].text.p : "", t->rows[r].cells[c].text.n);
                }
        }
    }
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
            if (cell->rich && !ux_doc_table_rich(b, st->doc)) {
                st->oom = 1;
                break;
            }
            for (dr = 0; dr < cell->rowspan && r + dr < rows; dr++)
                for (dc = 0; dc < cell->colspan && col + dc < cols; dc++) {
                    occ[(r + dr) * cols + col + dc] = 1;
                    b->cells[(r + dr) * cols + col + dc] = s;
                    if (cell->rich) b->rich[(r + dr) * cols + col + dc] = cell->rich;
                }
            col += cell->colspan;
        }
        if (r == 0 && t->rows[0].n == 0) all_header_row0 = 0;
    }
    /* trim rows that ended up completely empty at the end */
    while (b->rows > 1) {
        int empty = 1;
        for (k = 0; k < cols; k++)
            if (b->cells[(b->rows - 1) * cols + k].n || (b->rich && b->rich[(b->rows - 1) * cols + k])) {
                empty = 0;
                break;
            }
        if (!empty) break;
        b->rows--;
    }
    b->header_rows = all_header_row0 ? 1 : 0;
    if (t->caption.n) { /* br and all: one line, formatting only when it covers it all */
        size_t k2;
        for (k2 = 0; k2 < t->caption.n; k2++)
            if (t->caption.text[k2] == '\n') t->caption.text[k2] = ' ';
        (void)ux_block_set_rich(st->doc, b, &t->caption, UX_RICH_COLLAPSE | UX_RICH_UNIFORM); /* -1: blank */
    }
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

/* docling's _clean_unicode on b from `from` on: no-break spaces become
 * spaces, dashes '-', curly quotes straight ones, invisible marks go */
static void clean_unicode(ux_buf *b, size_t from)
{
    size_t i = from, o = from;
    unsigned char *p = (unsigned char *)b->p;
    while (i < b->n) {
        unsigned c0 = p[i], c1 = i + 1 < b->n ? p[i + 1] : 0, c2 = i + 2 < b->n ? p[i + 2] : 0;
        const char *rep = NULL;
        size_t len = 0;
        if (c0 == 0xC2 && (c1 == 0xA0 || c1 == 0xAD)) {
            rep = c1 == 0xA0 ? " " : "";
            len = 2;
        } else if (c0 == 0xE2 && c1 == 0x80) {
            len = 3;
            if (c2 >= 0x8B && c2 <= 0x8D) rep = "";
            else if (c2 >= 0x90 && c2 <= 0x95) rep = "-";
            else if (c2 == 0x98 || c2 == 0x99) rep = "'";
            else if (c2 == 0x9C || c2 == 0x9D) rep = "\"";
            else if (c2 == 0xA6) rep = "...";
            else if (c2 == 0xAF) rep = " ";
        } else if (c0 == 0xE2 && c1 == 0x81 && c2 == 0xA0) {
            rep = "";
            len = 3;
        } else if (c0 == 0xEF && c1 == 0xBB && c2 == 0xBF) {
            rep = "";
            len = 3;
        }
        if (rep) {
            size_t k;
            for (k = 0; rep[k]; k++) p[o++] = (unsigned char)rep[k];
            i += len;
        } else {
            p[o++] = p[i++];
        }
    }
    b->n = o;
    if (b->p) b->p[o] = '\0';
}

static void put_text(h_state *st, const char *s, size_t n)
{
    ux_buf *sink = text_sink(st), *cs = cell_sink(st);
    size_t i = 0, n0 = sink->n;
    while (i < n) {
        if (s[i] == '&') {
            size_t k = ux_entity_decode(s + i, n - i, sink);
            if (k) { i += k; continue; }
        }
        ux_buf_putc(sink, s[i]);
        i++;
    }
    if (!st->in_title) {
        clean_unicode(sink, n0);
        if (!st->pre) /* source line breaks are white space: only <br> breaks a line */
            for (i = n0; i < sink->n; i++)
                if (sink->p[i] == '\n' || sink->p[i] == '\r') sink->p[i] = ' ';
    }
    if (cs) {
        h_table *t = st->table;
        ux_buf_put(cs, sink->p + n0, sink->n - n0);
        if (!blank(sink->p + n0, sink->n - n0)) { /* one more text node in the cell */
            t->n_str++;
            if (cur_fmt(st) || (st->n_links && st->links[(st->n_links > H_MAX_LIST ? H_MAX_LIST : st->n_links) - 1].len))
                t->fmt_str = 1;
        }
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
    if (st->table && st->table->in_cell && !st->table->nested) {
        h_table *t = st->table;
        if (!strcmp(tag, "p") || !strcmp(tag, "div") || !strcmp(tag, "li")) { /* the cell's block children */
            if (closing) {
                if (t->blk_depth) t->blk_depth--;
            } else if (!self_closing && t->blk_depth++ == 0) {
                t->n_blk++;
            }
        } else if (!closing && (!strcmp(tag, "br") || !strcmp(tag, "img") || !strcmp(tag, "input"))) {
            t->rich = 1;
        }
    }

    if (tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6' && tag[2] == '\0') {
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
        if (!closing) {
            begin_block(st, UX_PARAGRAPH, 0);
            st->acc_p = 1;
        } else if (!st->in_li) {
            end_block(st);
        }
        return;
    }
    if (!strcmp(tag, "br")) {
        ux_buf *cs = cell_sink(st);
        ux_buf_putc(text_sink(st), '\n'); /* a line break in docling, see emit_acc */
        if (cs) ux_buf_putc(cs, ' ');
        return;
    }
    if (!strcmp(tag, "hr")) {
        if (!st->table || st->table->in_cell) end_block(st);
        return;
    }
    if (!strcmp(tag, "ul") || !strcmp(tag, "ol") || !strcmp(tag, "menu")) {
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
        end_block(st);
        if (!closing) st->quote++;
        else if (st->quote) st->quote--;
        return;
    }
    if (!strcmp(tag, "table")) {
        if (self_closing) return;
        if (!closing) {
            h_table *nt;
            if (st->table && st->table->nested) { st->table->nested++; return; }
            if (st->table && !st->table->in_cell) { st->table->stray++; return; }
            if (st->table && st->table->depth + 1 >= H_MAX_NEST) { /* too deep: its text joins the cell */
                st->table->nested++;
                st->table->rich = 1;
                return;
            }
            end_block(st);
            nt = (h_table *)calloc(1, sizeof(h_table));
            if (!nt) { st->oom = 1; return; }
            nt->parent = st->table;
            nt->depth = st->table ? st->table->depth + 1 : 0;
            st->table = nt;
        } else if (st->table) {
            if (st->table->nested) { st->table->nested--; return; }
            if (st->table->stray) { st->table->stray--; return; }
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
            cell_end(st);
            if (!closing) table_row(st);
            return;
        }
        if (!strcmp(tag, "td") || !strcmp(tag, "th")) {
            cell_end(st);
            if (!closing) {
                const char *v;
                size_t vn, cs = 1, rs = 1;
                if (get_attr(attrs, an, "colspan", &v, &vn)) cs = attr_num(v, vn);
                if (get_attr(attrs, an, "rowspan", &v, &vn)) rs = attr_num(v, vn);
                table_cell(st, tag[1] == 'h', cs, rs);
                if (st->table->in_cell && !st->oom) cell_begin(st);
            }
            return;
        }
        if (!strcmp(tag, "caption")) { /* docling: a caption item, before the table */
            h_table *t = st->table;
            if (self_closing || t->in_cell) return;
            if (!closing && !t->in_cap) {
                cell_end(st);
                acc_clear(st);
                t->in_cap = 1;
            } else if (closing && t->in_cap) {
                t->in_cap = 0;
                if (!t->caption.n && !blank(st->acc.p ? st->acc.p : "", st->acc.n)) {
                    acc_rich(st, &t->caption);
                    if (t->caption.oom) st->oom = 1;
                }
                acc_clear(st);
            }
            return;
        }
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
        if (closing || st->in_li || st->in_figcap) return;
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
    if (!strcmp(tag, "figure") && !st->in_li) {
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
    if (!strcmp(tag, "figcaption") && st->fig_depth && !st->in_li) {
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
        if (st->in_li) { /* block wrapper inside li: keep li text */
            ux_buf *cs = cell_sink(st);
            ux_buf_putc(&st->acc, ' ');
            if (cs) ux_buf_putc(cs, ' ');
            return;
        }
        end_block(st);
        return;
    }
    /* td/tr outside tables or other inline tags: separate words where needed */
    if (!strcmp(tag, "td") || !strcmp(tag, "th")) put_raw(st, " ", 1);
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
            if (!st.skip) put_raw(&st, s + i + 9, e - i - 9);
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
                if (!st.skip) put_raw(&st, "<", 1);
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
        while (st.table && !st.oom) table_finish(&st);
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
                    b->layer = UX_LAYER_FURNITURE;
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
    }
    table_free(st.table); /* what is left after running out of memory */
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
