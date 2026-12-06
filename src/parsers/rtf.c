/* rtf.c - Rich Text Format
 *
 * A tokenizer over groups, control words and text; a stack of group
 * states (destination, font codepage, \uc count, hidden text, paragraph
 * properties). The tables read from the header are the fonts (charset or
 * \cpg of each font), the stylesheet (heading styles by name or outline
 * level, code styles) and the list tables (bullet or numbered levels).
 *
 * Output follows docling, which converts RTF to docx with LibreOffice and
 * reads that: the Title style is the title, "heading n" styles and
 * outline levels are section headers, \ls paragraphs (and the older \pn
 * numbering) are list items, \trowd/\cell/\row tables are laid out on
 * their cell edges with merged cells repeated, field results are kept
 * and field codes dropped, pictures become picture items. Headers,
 * footers, footnotes, annotations and hidden text are left out.
 *
 * An HTML body encapsulated in RTF (\fromhtml, MS-OXRTFEX) can be
 * recovered as HTML for the e-mail parsers.
 */
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "mail.h"
#include "extract/codepage.h"
#include "extract/serializer.h"
#include "extract/utf.h"

#define RTF_MAX_GROUPS 256
#define RTF_MAX_FONTS  4096
#define RTF_MAX_STYLES 4096
#define RTF_MAX_LISTS  1024
#define RTF_MAX_CELLS  64   /* cell definitions per row */
#define RTF_MAX_ROW_CELLS 1024

enum {
    D_BODY,       /* document text */
    D_SKIP,       /* ignored destination */
    D_FONTTBL,
    D_STYLESHEET,
    D_LISTTABLE,
    D_LISTOVR,
    D_PN,         /* old paragraph numbering */
    D_UPR,        /* \upr: the ANSI alternative of a \ud group */
    D_HTMLTAG,    /* \*\htmltag in an HTML-encapsulating document */
    D_FLDINST     /* field instructions: a HYPERLINK target */
};

typedef struct {
    int style, outline, ls, ilvl, intbl, pn; /* pn: 0 none, 1 bullet, 2 numbered */
} rtf_pp;

typedef struct {
    int    dest;
    int    font, cp, uc, hidden, htmlrtf;
    unsigned fmt;          /* UX_F_* character formatting */
    size_t hoff, hlen;     /* hyperlink of the text, in rtf_ctx.hrefs */
    size_t fhoff, fhlen;   /* target read from the field instructions */
    int    owner; /* stack index whose paragraph properties apply */
    rtf_pp pp;
} rtf_state;

typedef struct {
    int  num, cp;
} rtf_font;

typedef struct {
    int  num, base, outline, kind; /* kind: 0 paragraph, 1 other */
    char name[48];
} rtf_style;

typedef struct {
    int     id;
    uint8_t nfc[9];
} rtf_list;

typedef struct {
    int l, r;
    uint8_t hm, vm; /* 1 first of a merge, 2 merged into the previous */
} rtf_celldef;

typedef struct {
    ux_doc *doc;
    const ux_parse_opts *opts;
    const char *s;
    size_t n, i;
    rtf_state st[RTF_MAX_GROUPS];
    int depth, overflow;
    int ansi_cp, deff, uc_pending_skip;
    uint32_t high_surrogate;
    /* tables from the header */
    rtf_font *fonts;   size_t n_fonts;
    rtf_style *styles; size_t n_styles;
    rtf_list *lists;   size_t n_lists;
    int *ovr_ls, *ovr_id; size_t n_ovr;
    /* entry being read in a header table */
    rtf_style cur_style;
    int cur_style_open, style_depth;
    ux_buf cur_name;
    rtf_list cur_list;
    int cur_level;
    int cur_ovr_id, cur_ovr_ls;
    /* text */
    ux_buf raw;  /* bytes waiting for codepage decoding */
    int raw_cp;
    ux_buf para; /* current paragraph, UTF-8 */
    unsigned raw_fmt;
    size_t raw_hoff, raw_hlen;
    struct rtf_mark { size_t pos, hoff, hlen; unsigned fmt; } *marks; /* formatting changes in para */
    size_t n_marks, cap_marks;
    ux_buf hrefs, fld;
    int picture;
    unsigned list_id;
    int in_list, list_ordered;
    /* table */
    int in_table;
    rtf_celldef defs[RTF_MAX_CELLS];
    int n_defs, trleft;
    uint8_t next_hm, next_vm;
    ux_buf cell;
    ux_str *cells;
    rtf_celldef *cgeom;
    size_t n_cells, cap_cells, row_start;
    size_t *row_len;
    size_t n_rows, cap_rows;
    /* HTML de-encapsulation */
    int fromhtml;
    ux_buf *html;
} rtf_ctx;

static rtf_state *cur(rtf_ctx *c) { return &c->st[c->depth]; }
static rtf_pp *pp(rtf_ctx *c) { return &c->st[cur(c)->owner].pp; }
static void end_style(rtf_ctx *c);

/* ------------------------------------------------------------ text */

/* the formatting in force from the current end of para on */
static void para_note(rtf_ctx *c, unsigned fmt, size_t hoff, size_t hlen)
{
    struct rtf_mark *m;
    if (c->html) return;
    if (c->n_marks) {
        m = &c->marks[c->n_marks - 1];
        if (m->fmt == fmt && m->hlen == hlen && m->hoff == hoff) return;
        if (m->pos == c->para.n) {
            m->fmt = fmt;
            m->hoff = hoff;
            m->hlen = hlen;
            return;
        }
    } else if (!fmt && !hlen) {
        return;
    }
    if (c->n_marks == c->cap_marks) {
        size_t nc = c->cap_marks ? c->cap_marks * 2 : 16;
        struct rtf_mark *nm = (struct rtf_mark *)realloc(c->marks, nc * sizeof *nm);
        if (!nm) return; /* formatting is lost, the text is kept */
        c->marks = nm;
        c->cap_marks = nc;
    }
    m = &c->marks[c->n_marks++];
    m->pos = c->para.n;
    m->fmt = fmt;
    m->hoff = hoff;
    m->hlen = hlen;
}

static void para_reset(rtf_ctx *c)
{
    ux_buf_reset(&c->para);
    c->n_marks = 0;
}

static void flush_raw(rtf_ctx *c)
{
    if (!c->raw.n) return;
    para_note(c, c->raw_fmt, c->raw_hoff, c->raw_hlen);
    ux_cp_decode(&c->para, (const uint8_t *)c->raw.p, c->raw.n, c->raw_cp);
    ux_buf_reset(&c->raw);
}

static int text_dest(rtf_ctx *c)
{
    rtf_state *s = cur(c);
    if (c->html) return s->dest == D_HTMLTAG || (s->dest == D_BODY && !s->htmlrtf);
    return s->dest == D_BODY && !s->hidden; /* deeper than the cap: the deepest state */
}

static void put_byte(rtf_ctx *c, uint8_t b)
{
    rtf_state *s = cur(c);
    if (s->dest == D_FONTTBL || s->dest == D_STYLESHEET) {
        if (b == ';') {
            if (s->dest == D_STYLESHEET) end_style(c);
            ux_buf_reset(&c->cur_name);
        } else {
            ux_buf_putc(&c->cur_name, (char)b);
        }
        return;
    }
    if (s->dest == D_FLDINST) {
        ux_buf_putc(&c->fld, (char)b);
        return;
    }
    if (!text_dest(c)) return;
    if (c->high_surrogate) {
        ux_utf8_put(&c->para, 0xFFFD);
        c->high_surrogate = 0;
    }
    if (c->raw.n && (c->raw_cp != s->cp || c->raw_fmt != s->fmt || c->raw_hoff != s->hoff || c->raw_hlen != s->hlen))
        flush_raw(c);
    c->raw_cp = s->cp;
    c->raw_fmt = s->fmt;
    c->raw_hoff = s->hoff;
    c->raw_hlen = s->hlen;
    ux_buf_putc(&c->raw, (char)b);
}

static void put_cp(rtf_ctx *c, uint32_t u)
{
    if (cur(c)->dest == D_FONTTBL || cur(c)->dest == D_STYLESHEET) {
        if (u < 0x80) ux_buf_putc(&c->cur_name, (char)u);
        else ux_utf8_put(&c->cur_name, u);
        return;
    }
    if (cur(c)->dest == D_FLDINST) {
        ux_utf8_put(&c->fld, u);
        return;
    }
    if (!text_dest(c)) return;
    flush_raw(c);
    para_note(c, cur(c)->fmt, cur(c)->hoff, cur(c)->hlen);
    if (u >= 0xD800 && u <= 0xDBFF) {
        if (c->high_surrogate) ux_utf8_put(&c->para, 0xFFFD);
        c->high_surrogate = u;
        return;
    }
    if (u >= 0xDC00 && u <= 0xDFFF) {
        if (c->high_surrogate) u = 0x10000 + ((c->high_surrogate - 0xD800) << 10) + (u - 0xDC00);
        else u = 0xFFFD;
        c->high_surrogate = 0;
    } else if (c->high_surrogate) {
        ux_utf8_put(&c->para, 0xFFFD);
        c->high_surrogate = 0;
    }
    if (u == 0) return;
    ux_utf8_put(&c->para, u);
}

/* ------------------------------------------------------------ header tables */

static int font_cp(const rtf_ctx *c, int num)
{
    size_t k;
    for (k = 0; k < c->n_fonts; k++)
        if (c->fonts[k].num == num) return c->fonts[k].cp;
    return c->ansi_cp;
}

static const rtf_style *find_style(const rtf_ctx *c, int num)
{
    size_t k;
    for (k = 0; k < c->n_styles; k++)
        if (c->styles[k].num == num && c->styles[k].kind == 0) return &c->styles[k];
    return NULL;
}

static void trim_name(ux_buf *b)
{
    size_t s = 0;
    while (s < b->n && ux_is_space((unsigned char)b->p[s])) s++;
    memmove(b->p, b->p + s, b->n - s);
    b->n -= s;
    while (b->n && ux_is_space((unsigned char)b->p[b->n - 1])) b->n--;
}

static void end_style(rtf_ctx *c)
{
    if (!c->cur_style_open) return;
    c->cur_style_open = 0;
    if (c->n_styles >= RTF_MAX_STYLES) return;
    trim_name(&c->cur_name);
    {
        size_t n = c->cur_name.n < sizeof c->cur_style.name - 1 ? c->cur_name.n : sizeof c->cur_style.name - 1;
        memcpy(c->cur_style.name, c->cur_name.p ? c->cur_name.p : "", n);
        c->cur_style.name[n] = '\0';
    }
    c->styles[c->n_styles++] = c->cur_style;
}

static int ci_eq_n(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return 0;
    }
    return 1;
}

static int ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        int x = *a >= 'A' && *a <= 'Z' ? *a + 32 : *a, y = *b >= 'A' && *b <= 'Z' ? *b + 32 : *b;
        if (x != y) return 0;
        a++;
        b++;
    }
    return *a == *b;
}

/* heading level of a paragraph style (1 = title, k+1 = heading k), 0 if none */
static int style_heading(const rtf_ctx *c, int num, int *code)
{
    int guard = 0;
    const rtf_style *s;
    *code = 0;
    while ((s = find_style(c, num)) != NULL && guard++ < 16) {
        const char *nm = s->name;
        if (!strncmp(nm, "heading ", 8) || !strncmp(nm, "Heading ", 8)) {
            const char *q = nm + 8;
            if (q[0] >= '1' && q[0] <= '9' && q[1] == '\0') return q[0] - '0' + 1;
        }
        if (ci_eq(nm, "Title")) return 1;
        if (s->outline >= 0 && s->outline < 9) return s->outline + 2;
        if (ci_eq(nm, "HTML Preformatted") || ci_eq(nm, "Code") || ci_eq(nm, "Source Code") ||
            ci_eq(nm, "Preformatted Text")) {
            *code = 1;
            return 0;
        }
        if (s->base < 0 || s->base == num) break;
        num = s->base;
    }
    return 0;
}

/* nfc of list override ls at level ilvl: 23 bullet, 255 none, -1 unknown */
static int list_nfc(const rtf_ctx *c, int ls, int ilvl)
{
    size_t k, j;
    for (k = 0; k < c->n_ovr; k++) {
        if (c->ovr_ls[k] != ls) continue;
        for (j = 0; j < c->n_lists; j++)
            if (c->lists[j].id == c->ovr_id[k]) return c->lists[j].nfc[ilvl < 0 ? 0 : ilvl > 8 ? 8 : ilvl];
    }
    return -1;
}

/* ------------------------------------------------------------ blocks */

static ux_block *add_trimmed(ux_doc *d, ux_kind kind, int level, const char *s, size_t n)
{
    ux_buf clean;
    ux_block *b = NULL;
    if (kind != UX_HEADING) {
        while (n && ux_is_space((unsigned char)*s)) { s++; n--; }
        while (n && ux_is_space((unsigned char)s[n - 1])) n--;
        return n ? ux_doc_add_text(d, kind, level, s, n) : NULL;
    }
    ux_buf_init(&clean);
    ux_collapse_ws(&clean, s, n);
    if (clean.n) b = ux_doc_add_text(d, kind, level, clean.p, clean.n);
    ux_buf_free(&clean);
    return b;
}

static int int_cmp(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return x < y ? -1 : x > y;
}

static size_t edge_index(const int *v, size_t n, int x)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (v[mid] < x) lo = mid + 1;
        else hi = mid;
    }
    return lo < n ? lo : n - 1;
}

/* rows laid out on the union of their cell edges; merged cells repeat */
static void flush_table(rtf_ctx *c)
{
    size_t r, cols = 0, k = 0, ne = 0, i;
    int geom = 1, *edges = NULL;
    ux_block *b;
    if (!c->in_table) return;
    c->in_table = 0;
    c->in_list = 0;
    for (r = 0; r < c->n_rows; r++)
        if (c->row_len[r] > cols) cols = c->row_len[r];
    for (i = 0; i < c->n_cells; i++)
        if (c->cgeom[i].r <= c->cgeom[i].l) geom = 0;
    if (geom && c->n_cells && (edges = (int *)malloc(2 * c->n_cells * sizeof(int))) != NULL) {
        for (i = 0; i < c->n_cells; i++) {
            edges[ne++] = c->cgeom[i].l;
            edges[ne++] = c->cgeom[i].r;
        }
        qsort(edges, ne, sizeof(int), int_cmp);
        for (i = 0, k = 0; i < ne; i++)
            if (!k || edges[i] - edges[k - 1] > 10) edges[k++] = edges[i];
        ne = k;
        k = 0;
        if (ne >= 2 && ne - 1 <= RTF_MAX_CELLS) cols = ne - 1;
        else geom = 0;
    } else {
        geom = 0;
    }
    if (c->n_rows && cols && (b = ux_doc_new_block(c->doc, UX_TABLE)) != NULL &&
        ux_doc_table_alloc(b, c->doc, c->n_rows, cols)) {
        for (r = 0; r < c->n_rows; r++) {
            size_t j;
            for (j = 0; j < c->row_len[r]; j++) {
                size_t x = k + j, c0 = j, c1 = j + 1, cc;
                ux_str s = c->cells[x];
                if (geom) {
                    c0 = edge_index(edges, ne, c->cgeom[x].l);
                    c1 = edge_index(edges, ne, c->cgeom[x].r);
                    if (c1 <= c0) c1 = c0 + 1;
                    if (c->cgeom[x].hm == 2 && j > 0) s = c->cells[x - 1];
                    if (c->cgeom[x].vm == 2 && r > 0 && c0 < cols) s = b->cells[(r - 1) * cols + c0];
                }
                for (cc = c0; cc < c1 && cc < cols; cc++) b->cells[r * cols + cc] = s;
            }
            k += c->row_len[r];
        }
        b->header_rows = 1;
        ux_doc_push(c->doc, b);
    }
    free(edges);
    c->n_cells = c->n_rows = c->row_start = 0;
}

static void end_para_text(rtf_ctx *c)
{
    flush_raw(c);
    if (c->high_surrogate) {
        ux_utf8_put(&c->para, 0xFFFD);
        c->high_surrogate = 0;
    }
}

static void cell_append_para(rtf_ctx *c)
{
    end_para_text(c);
    if (c->para.n) {
        if (c->cell.n) ux_buf_putc(&c->cell, ' ');
        ux_buf_put(&c->cell, c->para.p, c->para.n);
    }
    para_reset(c);
}

static void end_cell(rtf_ctx *c)
{
    ux_buf clean;
    if (c->overflow) return;
    cell_append_para(c);
    if (!c->in_table) { c->in_table = 1; c->in_list = 0; }
    if (c->n_cells - c->row_start >= RTF_MAX_ROW_CELLS) return; /* the rest joins the last cell */
    if (c->n_cells == c->cap_cells) {
        size_t nc = c->cap_cells ? c->cap_cells * 2 : 64;
        ux_str *ns = (ux_str *)realloc(c->cells, nc * sizeof *ns);
        rtf_celldef *ng;
        if (!ns) return;
        c->cells = ns;
        ng = (rtf_celldef *)realloc(c->cgeom, nc * sizeof *ng);
        if (!ng) return;
        c->cgeom = ng;
        c->cap_cells = nc;
    }
    ux_buf_init(&clean);
    ux_collapse_ws(&clean, c->cell.p ? c->cell.p : "", c->cell.n);
    memset(&c->cgeom[c->n_cells], 0, sizeof c->cgeom[0]);
    c->cells[c->n_cells++] = ux_doc_str(c->doc, clean.p ? clean.p : "", clean.n);
    ux_buf_free(&clean);
    ux_buf_reset(&c->cell);
}

static void end_row(rtf_ctx *c)
{
    size_t ncell, j;
    if (c->overflow) return;
    if (c->para.n || c->raw.n || c->cell.n) end_cell(c); /* text after the last \cell */
    ncell = c->n_cells - c->row_start;
    if (!ncell) return;
    if (c->n_rows == c->cap_rows) {
        size_t nc = c->cap_rows ? c->cap_rows * 2 : 32;
        size_t *nr = (size_t *)realloc(c->row_len, nc * sizeof *nr);
        if (!nr) return;
        c->row_len = nr;
        c->cap_rows = nc;
    }
    /* geometry from the row's \cellx definitions */
    for (j = 0; j < ncell; j++) {
        rtf_celldef *g = &c->cgeom[c->row_start + j];
        if ((int)j < c->n_defs) {
            *g = c->defs[j];
        } else {
            g->l = g->r = 0;
        }
    }
    c->row_len[c->n_rows++] = ncell;
    c->row_start = c->n_cells;
}

/* para as formatted runs; 0 when it has no formatting. As in docx, white
 * space does not change the formatting of a group of runs. */
static int para_rich(rtf_ctx *c, ux_rich *r)
{
    size_t m, pos = 0;
    unsigned prev = 0;
    int any = 0;
    for (m = 0; m < c->n_marks; m++)
        if (c->marks[m].fmt || c->marks[m].hlen) any = 1;
    if (!any) return 0;
    for (m = 0; m <= c->n_marks; m++) {
        size_t end = m < c->n_marks ? c->marks[m].pos : c->para.n;
        const struct rtf_mark *pm = m ? &c->marks[m - 1] : NULL;
        if (end > pos) {
            unsigned f = pm ? pm->fmt : 0;
            size_t hl = pm ? pm->hlen : 0, q;
            int blank = 1;
            for (q = pos; q < end; q++)
                if (!ux_is_space((unsigned char)c->para.p[q])) { blank = 0; break; }
            if (!hl) {
                if (blank) f = prev;
                else prev = f;
            }
            ux_rich_put(r, c->para.p + pos, end - pos, f, hl ? c->hrefs.p + pm->hoff : NULL, hl);
        }
        pos = end;
    }
    return 1;
}

static void emit_para(rtf_ctx *c)
{
    rtf_pp *p = pp(c);
    ux_doc *d = c->doc;
    int h, code;
    end_para_text(c);
    if (c->overflow) {
        para_reset(c);
        return;
    }
    if (p->intbl) {
        cell_append_para(c);
        return;
    }
    if (c->in_table) flush_table(c);
    h = style_heading(c, p->style, &code);
    if (!h && p->outline >= 0 && p->outline < 9) h = p->outline + 2;
    if (h) {
        if (add_trimmed(d, UX_HEADING, h > 10 ? 10 : h, c->para.p ? c->para.p : "", c->para.n)) c->in_list = 0;
    } else if (p->ls > 0 || p->pn) {
        int nfc = p->ls > 0 ? list_nfc(c, p->ls, p->ilvl) : (p->pn == 1 ? 23 : 0);
        int lvl = p->ilvl, ordered = nfc >= 0 && nfc != 23 && nfc != 255;
        const rtf_style *st = find_style(c, p->style);
        ux_block *b;
        if (lvl <= 0 && st) { /* "List Bullet 3" -> depth 2, as in docx */
            size_t nl = strlen(st->name);
            if (!strncmp(st->name, "List", 4) && nl > 5 && st->name[nl - 2] == ' ' && st->name[nl - 1] >= '2' &&
                st->name[nl - 1] <= '9')
                lvl = st->name[nl - 1] - '1';
        }
        {
            ux_rich r;
            ux_rich_init(&r);
            lvl = lvl < 0 ? 0 : (lvl > 8 ? 8 : lvl);
            if (para_rich(c, &r)) b = ux_doc_add_rich(d, UX_LIST_ITEM, lvl, &r, UX_RICH_TRIM | UX_RICH_FLAT);
            else b = add_trimmed(d, UX_LIST_ITEM, lvl, c->para.p ? c->para.p : "", c->para.n);
            ux_rich_free(&r);
        }
        if (b) {
            size_t i;
            char *q = (char *)b->text.p;
            /* one list until the kind of its top level changes */
            if (!c->in_list || (b->level == 0 && ordered != c->list_ordered)) c->list_id = ux_doc_new_list(d);
            if (b->level == 0 || !c->in_list) c->list_ordered = ordered;
            c->in_list = 1;
            b->list_id = c->list_id;
            b->ordered = ordered;
            for (i = 0; i < b->text.n; i++)
                if (q[i] == '\t' || q[i] == '\n') q[i] = ' ';
        }
    } else {
        ux_rich r;
        ux_block *b;
        ux_rich_init(&r);
        if (!code && para_rich(c, &r)) b = ux_doc_add_rich(d, UX_PARAGRAPH, 0, &r, UX_RICH_TRIM);
        else b = add_trimmed(d, code ? UX_CODE : UX_PARAGRAPH, 0, c->para.p ? c->para.p : "", c->para.n);
        ux_rich_free(&r);
        if (b) c->in_list = 0;
    }
    if (c->picture) {
        ux_block *b = ux_doc_new_block(d, UX_PICTURE);
        if (b) ux_doc_push(d, b);
        c->in_list = 0;
    }
    c->picture = 0;
    para_reset(c);
}

/* ------------------------------------------------------------ control words */

typedef struct {
    const char *word;
    int dest;
} dest_word;

/* destinations whose text is not document text (with or without \*) */
static const char *const skip_dests[] = {
    "colortbl", "info", "header", "headerl", "headerr", "headerf", "footer", "footerl", "footerr", "footerf",
    "footnote", "annotation", "atnid", "atnauthor", "atndate", "atnref", "atrfstart", "atrfend",
    "pntext", "listtext", "nonshppict", "bkmkstart", "bkmkend", "revtbl", "rsidtbl", "generator", "xmlnstbl",
    "themedata", "colorschememapping", "latentstyles", "datastore", "pgdsctbl", "template", "userprops",
    "docvar", "objdata", "objclass", "objname", "shpinst", "comment", "author", "operator", "title",
    "subject", "keywords", "doccomm", "company", "fchars", "lchars", "mmathPr", "falt", "panose",
    "fname", "ftnsep", "ftnsepc", "ftncn", "aftnsep", "aftnsepc", "aftncn", "txe", "xe", "tc", "rxe",
    "passwordhash", "wgrffmtfilter", "listpicture", "background", "pnseclvl", "filetbl", "stylerestrictions",
    "protusertbl", "mhtmltag", NULL};

static int is_skip_dest(const char *w)
{
    int k;
    for (k = 0; skip_dests[k]; k++)
        if (!strcmp(w, skip_dests[k])) return 1;
    return 0;
}

static void reset_pp(rtf_pp *p)
{
    memset(p, 0, sizeof *p);
    p->outline = -1;
}

static void set_dest(rtf_ctx *c, int dest)
{
    rtf_state *s = cur(c);
    s->dest = dest;
    if (c->depth > 0) s->owner = c->st[c->depth - 1].owner;
}

static void control(rtf_ctx *c, const char *w, int has_arg, long arg, int star)
{
    rtf_state *s = cur(c);
    int d = s->dest;

    /* destinations */
    if (!strcmp(w, "fonttbl")) { set_dest(c, D_FONTTBL); return; }
    if (!strcmp(w, "stylesheet")) { set_dest(c, D_STYLESHEET); return; }
    if (!strcmp(w, "listtable")) { set_dest(c, D_LISTTABLE); return; }
    if (!strcmp(w, "listoverridetable")) { set_dest(c, D_LISTOVR); return; }
    if (!strcmp(w, "pn")) { set_dest(c, D_PN); return; }
    if (!strcmp(w, "upr")) { set_dest(c, D_UPR); return; }
    if (!strcmp(w, "ud")) { if (d == D_UPR) set_dest(c, D_BODY); return; }
    if (!strcmp(w, "htmltag")) { if (c->fromhtml && d == D_BODY) set_dest(c, D_HTMLTAG); else set_dest(c, D_SKIP); return; }
    if (!strcmp(w, "pict")) {
        if (d == D_BODY && !s->hidden) c->picture = 1;
        set_dest(c, D_SKIP);
        return;
    }
    if (!strcmp(w, "fldinst")) {
        if (d == D_SKIP) return;
        set_dest(c, D_FLDINST);
        ux_buf_reset(&c->fld);
        return;
    }
    if (!strcmp(w, "field")) { s->fhoff = s->fhlen = 0; return; }
    if (!strcmp(w, "fldrslt")) { /* the result of a HYPERLINK field is its link text */
        if (s->fhlen) {
            s->hoff = s->fhoff;
            s->hlen = s->fhlen;
        }
        return;
    }
    if (is_skip_dest(w)) { set_dest(c, D_SKIP); return; }
    if (!strcmp(w, "shppict") || !strcmp(w, "fldrslt") || !strcmp(w, "field") || !strcmp(w, "result") ||
        !strcmp(w, "object") || !strcmp(w, "shp") || !strcmp(w, "shptxt") || !strcmp(w, "nesttableprops"))
        return; /* containers of document text */
    if (star) { set_dest(c, D_SKIP); return; } /* an unknown \* destination */
    if (d == D_SKIP) return;

    /* header tables */
    if (d == D_FONTTBL) {
        if (!strcmp(w, "f") && has_arg) {
            if (c->n_fonts < RTF_MAX_FONTS) {
                c->fonts[c->n_fonts].num = (int)arg;
                c->fonts[c->n_fonts].cp = c->ansi_cp;
                c->n_fonts++;
            }
        } else if (!strcmp(w, "fcharset") && has_arg && c->n_fonts) {
            int cp = arg == 0 ? 1252 : arg == 1 ? c->ansi_cp : arg == 2 ? 1252 : ux_cp_from_charset((int)arg);
            if (cp && ux_cp_supported(cp)) c->fonts[c->n_fonts - 1].cp = cp;
        } else if (!strcmp(w, "cpg") && has_arg && c->n_fonts && ux_cp_supported((int)arg)) {
            c->fonts[c->n_fonts - 1].cp = (int)arg;
        }
        return;
    }
    if (d == D_STYLESHEET) {
        if (!strcmp(w, "s") || !strcmp(w, "cs") || !strcmp(w, "ds") || !strcmp(w, "ts") || !strcmp(w, "tsrowd")) {
            if (!c->cur_style_open) {
                memset(&c->cur_style, 0, sizeof c->cur_style);
                c->cur_style.base = -1;
                c->cur_style.outline = -1;
                ux_buf_reset(&c->cur_name);
                c->cur_style_open = 1;
                c->style_depth = c->depth;
            }
            c->cur_style.num = has_arg ? (int)arg : 0;
            c->cur_style.kind = w[0] == 's' && w[1] == '\0' ? 0 : 1;
        } else if (!strcmp(w, "sbasedon") && has_arg) {
            c->cur_style.base = (int)arg;
        } else if (!strcmp(w, "outlinelevel") && has_arg) {
            c->cur_style.outline = (int)arg;
        }
        return;
    }
    if (d == D_LISTTABLE) {
        if (!strcmp(w, "list")) {
            memset(&c->cur_list, 0xFF, sizeof c->cur_list);
            c->cur_list.id = 0;
            c->cur_level = -1;
        } else if (!strcmp(w, "listlevel")) {
            c->cur_level++;
        } else if ((!strcmp(w, "levelnfc") || !strcmp(w, "levelnfcn")) && has_arg && c->cur_level >= 0 &&
                   c->cur_level < 9) {
            c->cur_list.nfc[c->cur_level] = (uint8_t)arg;
        } else if (!strcmp(w, "listid") && has_arg && c->n_lists < RTF_MAX_LISTS) {
            c->cur_list.id = (int)arg;
            c->lists[c->n_lists++] = c->cur_list;
        }
        return;
    }
    if (d == D_LISTOVR) {
        if (!strcmp(w, "listoverride")) { c->cur_ovr_id = 0; c->cur_ovr_ls = 0; }
        else if (!strcmp(w, "listid") && has_arg) c->cur_ovr_id = (int)arg;
        else if (!strcmp(w, "ls") && has_arg && c->n_ovr < RTF_MAX_LISTS) {
            c->ovr_ls[c->n_ovr] = (int)arg;
            c->ovr_id[c->n_ovr] = c->cur_ovr_id;
            c->n_ovr++;
        }
        return;
    }
    if (d == D_PN) {
        if (!strcmp(w, "pnlvlblt")) pp(c)->pn = 1;
        else if (!strcmp(w, "pnlvlbody") || !strcmp(w, "pnlvlcont")) pp(c)->pn = pp(c)->pn ? pp(c)->pn : 2;
        else if (!strcmp(w, "pnlvl") && has_arg) { pp(c)->pn = 2; pp(c)->ilvl = arg > 0 ? (int)arg - 1 : 0; }
        return;
    }

    /* document header */
    if (!strcmp(w, "ansicpg") && has_arg) {
        if (ux_cp_supported((int)arg)) c->ansi_cp = (int)arg;
        s->cp = font_cp(c, s->font);
        return;
    }
    if (!strcmp(w, "ansi")) { c->ansi_cp = 1252; return; }
    if (!strcmp(w, "mac")) { c->ansi_cp = 10000; return; }
    if (!strcmp(w, "pc")) { c->ansi_cp = 437; return; }
    if (!strcmp(w, "pca")) { c->ansi_cp = 850; return; }
    if (!strcmp(w, "deff") && has_arg) { c->deff = (int)arg; s->font = (int)arg; return; }
    if (!strcmp(w, "fromhtml")) { c->fromhtml = 1; return; }
    if (!strcmp(w, "htmlrtf")) { s->htmlrtf = !has_arg || arg != 0; return; }

    /* character properties */
    if (!strcmp(w, "f") && has_arg) { s->font = (int)arg; s->cp = font_cp(c, s->font); return; }
    if (!strcmp(w, "plain")) { s->font = c->deff; s->cp = font_cp(c, s->font); s->hidden = 0; s->fmt = 0; return; }
    {
        static const struct { const char *w; unsigned f; } toggles[] = {
            {"b", UX_F_BOLD}, {"i", UX_F_ITALIC}, {"strike", UX_F_STRIKE}, {"striked", UX_F_STRIKE},
            {"ul", UX_F_UNDERLINE}, {"uld", UX_F_UNDERLINE}, {"uldash", UX_F_UNDERLINE},
            {"uldashd", UX_F_UNDERLINE}, {"uldashdd", UX_F_UNDERLINE}, {"uldb", UX_F_UNDERLINE},
            {"ulhwave", UX_F_UNDERLINE}, {"ulldash", UX_F_UNDERLINE}, {"ulth", UX_F_UNDERLINE},
            {"ulthd", UX_F_UNDERLINE}, {"ulthdash", UX_F_UNDERLINE}, {"ulthdashd", UX_F_UNDERLINE},
            {"ulthdashdd", UX_F_UNDERLINE}, {"ulthldash", UX_F_UNDERLINE}, {"ululdbwave", UX_F_UNDERLINE},
            {"ulw", UX_F_UNDERLINE}, {"ulwave", UX_F_UNDERLINE}, {NULL, 0}};
        int k;
        for (k = 0; toggles[k].w; k++)
            if (!strcmp(w, toggles[k].w)) {
                if (has_arg && arg == 0) s->fmt &= ~toggles[k].f;
                else s->fmt |= toggles[k].f;
                return;
            }
        if (!strcmp(w, "ulnone")) { s->fmt &= ~(unsigned)UX_F_UNDERLINE; return; }
        if (!strcmp(w, "sub")) { s->fmt = (s->fmt & ~(unsigned)UX_F_SUP) | UX_F_SUB; return; }
        if (!strcmp(w, "super")) { s->fmt = (s->fmt & ~(unsigned)UX_F_SUB) | UX_F_SUP; return; }
        if (!strcmp(w, "nosupersub")) { s->fmt &= ~(unsigned)(UX_F_SUB | UX_F_SUP); return; }
    }
    if (!strcmp(w, "v")) { s->hidden = !has_arg || arg != 0; return; }
    if (!strcmp(w, "uc") && has_arg) { s->uc = arg < 0 ? 0 : arg > 16 ? 16 : (int)arg; return; }
    if (!strcmp(w, "u") && has_arg) {
        put_cp(c, (uint32_t)(arg < 0 ? arg + 65536 : arg) & 0xFFFFF);
        c->uc_pending_skip = s->uc;
        return;
    }

    /* paragraph properties */
    if (!strcmp(w, "pard")) {
        reset_pp(pp(c));
        return;
    }
    if (!strcmp(w, "s") && has_arg) { pp(c)->style = (int)arg; return; }
    if (!strcmp(w, "outlinelevel") && has_arg) { pp(c)->outline = (int)arg; return; }
    if (!strcmp(w, "ls") && has_arg) { pp(c)->ls = (int)arg; return; }
    if (!strcmp(w, "ilvl") && has_arg) { pp(c)->ilvl = (int)arg; return; }
    if (!strcmp(w, "intbl")) { pp(c)->intbl = 1; return; }
    if (!strcmp(w, "itap") && has_arg) { pp(c)->intbl = arg > 0; return; }

    /* table definitions */
    if (!strcmp(w, "trowd")) { c->n_defs = 0; c->trleft = 0; c->next_hm = c->next_vm = 0; return; }
    if (!strcmp(w, "trleft") && has_arg) { c->trleft = (int)arg; return; }
    if (!strcmp(w, "clmgf")) { c->next_hm = 1; return; }
    if (!strcmp(w, "clmrg")) { c->next_hm = 2; return; }
    if (!strcmp(w, "clvmgf")) { c->next_vm = 1; return; }
    if (!strcmp(w, "clvmrg")) { c->next_vm = 2; return; }
    if (!strcmp(w, "cellx") && has_arg) {
        if (c->n_defs < RTF_MAX_CELLS) {
            rtf_celldef *g = &c->defs[c->n_defs];
            g->l = c->n_defs ? c->defs[c->n_defs - 1].r : c->trleft;
            g->r = (int)arg;
            g->hm = c->next_hm;
            g->vm = c->next_vm;
            c->n_defs++;
        }
        c->next_hm = c->next_vm = 0;
        return;
    }

    if (d != D_BODY && d != D_HTMLTAG) return;

    /* HTML de-encapsulation: \par and \tab are text there */
    if (c->html) {
        if (!text_dest(c)) return;
        if (!strcmp(w, "par") || !strcmp(w, "line")) ux_buf_puts(&c->para, "\r\n");
        else if (!strcmp(w, "tab")) ux_buf_putc(&c->para, '\t');
        else if (!strcmp(w, "lquote")) put_cp(c, 0x2018);
        else if (!strcmp(w, "rquote")) put_cp(c, 0x2019);
        else if (!strcmp(w, "ldblquote")) put_cp(c, 0x201C);
        else if (!strcmp(w, "rdblquote")) put_cp(c, 0x201D);
        else if (!strcmp(w, "emdash")) put_cp(c, 0x2014);
        else if (!strcmp(w, "endash")) put_cp(c, 0x2013);
        else if (!strcmp(w, "bullet")) put_cp(c, 0x2022);
        return;
    }

    /* text and structure */
    if (!strcmp(w, "par") || !strcmp(w, "sect")) { emit_para(c); return; }
    if (!strcmp(w, "page")) { if (c->para.n || c->raw.n) emit_para(c); return; }
    if (!strcmp(w, "cell") || !strcmp(w, "nestcell")) {
        if (!strcmp(w, "cell") && !s->hidden) end_cell(c);
        else put_cp(c, ' ');
        return;
    }
    if (!strcmp(w, "row")) { end_row(c); return; }
    if (!strcmp(w, "nestrow")) { put_cp(c, ' '); return; }
    if (!strcmp(w, "line")) { put_cp(c, '\n'); return; }
    if (!strcmp(w, "tab")) { put_cp(c, '\t'); return; }
    if (!strcmp(w, "emdash")) { put_cp(c, 0x2014); return; }
    if (!strcmp(w, "endash")) { put_cp(c, 0x2013); return; }
    if (!strcmp(w, "emspace") || !strcmp(w, "enspace") || !strcmp(w, "qmspace")) { put_cp(c, ' '); return; }
    if (!strcmp(w, "lquote")) { put_cp(c, 0x2018); return; }
    if (!strcmp(w, "rquote")) { put_cp(c, 0x2019); return; }
    if (!strcmp(w, "ldblquote")) { put_cp(c, 0x201C); return; }
    if (!strcmp(w, "rdblquote")) { put_cp(c, 0x201D); return; }
    if (!strcmp(w, "bullet")) { put_cp(c, 0x2022); return; }
}

/* ------------------------------------------------------------ tokenizer */

static int hexval(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int is_alpha(char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); }

/* a control word at c->i (after the backslash): letters, an optional
 * signed number, an optional space delimiter */
static void read_word(rtf_ctx *c, char *w, size_t cap, int *has_arg, long *arg)
{
    const char *s = c->s;
    size_t n = c->n, k = 0;
    int neg = 0, digits = 0;
    *has_arg = 0;
    *arg = 0;
    while (c->i < n && is_alpha(s[c->i])) {
        if (k + 1 < cap) w[k++] = s[c->i];
        c->i++;
    }
    w[k] = '\0';
    if (c->i + 1 < n && s[c->i] == '-' && s[c->i + 1] >= '0' && s[c->i + 1] <= '9') {
        neg = 1;
        c->i++;
    }
    while (c->i < n && s[c->i] >= '0' && s[c->i] <= '9') {
        if (digits++ < 10) *arg = *arg * 10 + (s[c->i] - '0');
        *has_arg = 1;
        c->i++;
    }
    if (neg) *arg = -*arg;
    if (c->i < n && s[c->i] == ' ') c->i++;
}

static int skip_one(rtf_ctx *c)
{
    if (c->uc_pending_skip > 0) {
        c->uc_pending_skip--;
        return 1;
    }
    return 0;
}

static void open_group(rtf_ctx *c)
{
    c->uc_pending_skip = 0;
    if (c->overflow || c->depth + 1 >= RTF_MAX_GROUPS) {
        c->overflow++;
        return;
    }
    c->st[c->depth + 1] = c->st[c->depth];
    c->depth++;
    if (c->st[c->depth].dest == D_BODY) c->st[c->depth].owner = c->depth;
}

/* HYPERLINK "url" [\\l "anchor"]: the target goes to the field group */
static void field_target(rtf_ctx *c, rtf_state *field)
{
    const char *f = c->fld.p ? c->fld.p : "";
    size_t n = c->fld.n, i = 0, us = 0, un = 0, as = 0, an = 0;
    int have_url = 0;
    while (i < n && (f[i] == ' ' || f[i] == '\t' || f[i] == '\r' || f[i] == '\n')) i++;
    if (n - i < 9 || !ci_eq_n(f + i, "HYPERLINK", 9)) return;
    i += 9;
    while (i < n) {
        int sw = 0, anchor = 0;
        size_t a, e;
        while (i < n && (f[i] == ' ' || f[i] == '\t' || f[i] == '\r' || f[i] == '\n')) i++;
        if (i >= n) break;
        if (f[i] == '\\' && i + 1 < n && f[i + 1] != '\\') { /* a switch, perhaps with an argument */
            sw = 1;
            anchor = f[i + 1] == 'l';
            i += 2;
            if (f[i - 1] != 'l' && f[i - 1] != 'o' && f[i - 1] != 't') continue; /* \m \n \h: no argument */
            while (i < n && (f[i] == ' ' || f[i] == '\t')) i++;
        }
        if (i < n && f[i] == '"') {
            a = ++i;
            while (i < n && f[i] != '"') i++;
            e = i;
            if (i < n) i++;
        } else {
            a = i;
            while (i < n && f[i] != ' ' && f[i] != '\t' && f[i] != '\r' && f[i] != '\n') i++;
            e = i;
        }
        if (anchor) { as = a; an = e - a; }
        else if (!sw && !have_url) { us = a; un = e - a; have_url = 1; }
    }
    if (!un) return; /* a link inside the document */
    field->fhoff = c->hrefs.n;
    for (i = us; i < us + un; i++) { /* "\\" in an instruction is one backslash */
        if (f[i] == '\\' && i + 1 < us + un && f[i + 1] == '\\') i++;
        ux_buf_putc(&c->hrefs, f[i]);
    }
    if (an) {
        ux_buf_putc(&c->hrefs, '#');
        ux_buf_put(&c->hrefs, f + as, an);
    }
    field->fhlen = c->hrefs.n - field->fhoff;
}

static void close_group(rtf_ctx *c)
{
    int was;
    c->uc_pending_skip = 0;
    if (c->overflow) {
        c->overflow--;
        return;
    }
    if (c->depth == 0) return;
    was = cur(c)->dest;
    if (c->cur_style_open && c->depth <= c->style_depth) end_style(c);
    if (c->raw.n && (c->st[c->depth - 1].cp != c->raw_cp || c->st[c->depth - 1].fmt != c->raw_fmt ||
                     c->st[c->depth - 1].hlen != c->raw_hlen))
        flush_raw(c);
    if (was == D_FLDINST && c->st[c->depth - 1].dest != D_FLDINST) field_target(c, &c->st[c->depth - 1]);
    c->depth--;
    /* the current font's codepage is known once the font table is read */
    if (was == D_FONTTBL && cur(c)->dest != D_FONTTBL) cur(c)->cp = font_cp(c, cur(c)->font);
}

static void run(rtf_ctx *c)
{
    const char *s = c->s;
    size_t n = c->n;
    while (c->i < n) {
        char ch = s[c->i];
        if (ch == '{') {
            open_group(c);
            c->i++;
        } else if (ch == '}') {
            close_group(c);
            c->i++;
        } else if (ch == '\\') {
            char w[33];
            long arg;
            int has_arg;
            c->i++;
            if (c->i >= n) break;
            ch = s[c->i];
            if (is_alpha(ch)) {
                read_word(c, w, sizeof w, &has_arg, &arg);
                if (!strcmp(w, "bin")) { /* raw bytes */
                    size_t skip = has_arg && arg > 0 ? (size_t)arg : 0;
                    c->i = skip > n - c->i ? n : c->i + skip;
                    continue;
                }
                if (skip_one(c)) continue;
                if (!c->overflow) control(c, w, has_arg, arg, 0);
            } else if (ch == '*') {
                /* \* : the control word that follows starts an ignorable destination */
                c->i++;
                while (c->i < n && (s[c->i] == '\r' || s[c->i] == '\n')) c->i++;
                if (c->i + 1 < n && s[c->i] == '\\' && is_alpha(s[c->i + 1])) {
                    c->i++;
                    read_word(c, w, sizeof w, &has_arg, &arg);
                    if (!c->overflow) control(c, w, has_arg, arg, 1);
                }
            } else if (ch == '\'') {
                int hi = c->i + 1 < n ? hexval(s[c->i + 1]) : -1, lo = c->i + 2 < n ? hexval(s[c->i + 2]) : -1;
                c->i++;
                if (hi >= 0 && lo >= 0) {
                    c->i += 2;
                    if (!skip_one(c)) put_byte(c, (uint8_t)(hi * 16 + lo));
                }
            } else {
                c->i++;
                if (skip_one(c)) continue;
                switch (ch) {
                case '\\': case '{': case '}': put_byte(c, (uint8_t)ch); break;
                case '~': put_cp(c, 0xA0); break;
                case '_': put_cp(c, '-'); break;
                case '\r': case '\n': /* \<newline> is \par */
                    control(c, "par", 0, 0, 0);
                    break;
                case '\t': put_cp(c, '\t'); break;
                default: break; /* \- \| \: and others */
                }
            }
        } else if (ch == '\r' || ch == '\n') {
            c->i++;
        } else {
            c->i++;
            if (skip_one(c)) continue;
            if (ch == '\t') put_cp(c, '\t');
            else put_byte(c, (uint8_t)ch);
        }
    }
}

/* ------------------------------------------------------------ entry points */

static int ctx_init(rtf_ctx *c, ux_doc *doc, const char *s, size_t n)
{
    memset(c, 0, sizeof *c);
    c->doc = doc;
    c->s = s;
    c->n = n;
    c->ansi_cp = 1252;
    c->raw_cp = 1252;
    c->style_depth = -1;
    c->st[0].dest = D_BODY;
    c->st[0].cp = 1252;
    c->st[0].uc = 1;
    reset_pp(&c->st[0].pp);
    ux_buf_init(&c->cur_name);
    ux_buf_init(&c->raw);
    ux_buf_init(&c->para);
    ux_buf_init(&c->hrefs);
    ux_buf_init(&c->fld);
    ux_buf_init(&c->cell);
    c->fonts = (rtf_font *)malloc(RTF_MAX_FONTS * sizeof *c->fonts);
    c->styles = (rtf_style *)malloc(RTF_MAX_STYLES * sizeof *c->styles);
    c->lists = (rtf_list *)malloc(RTF_MAX_LISTS * sizeof *c->lists);
    c->ovr_ls = (int *)malloc(RTF_MAX_LISTS * sizeof(int));
    c->ovr_id = (int *)malloc(RTF_MAX_LISTS * sizeof(int));
    return c->fonts && c->styles && c->lists && c->ovr_ls && c->ovr_id;
}

static void ctx_free(rtf_ctx *c)
{
    free(c->fonts);
    free(c->styles);
    free(c->lists);
    free(c->ovr_ls);
    free(c->ovr_id);
    free(c->cells);
    free(c->cgeom);
    free(c->row_len);
    ux_buf_free(&c->cur_name);
    ux_buf_free(&c->raw);
    ux_buf_free(&c->para);
    ux_buf_free(&c->hrefs);
    ux_buf_free(&c->fld);
    free(c->marks);
    ux_buf_free(&c->cell);
}

static int is_rtf(const char *s, size_t n, size_t *start)
{
    size_t i = 0;
    if (n >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) i = 3;
    while (i < n && ux_is_space((unsigned char)s[i])) i++;
    *start = i;
    return n - i >= 5 && memcmp(s + i, "{\\rtf", 5) == 0;
}

int ux_parse_rtf(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    rtf_ctx *c;
    size_t start;
    if (!is_rtf((const char *)data, len, &start)) return ux_fail(err, UX_E_FMT, 0, "rtf: no {\\rtf header");
    c = (rtf_ctx *)malloc(sizeof *c);
    if (!c || !ctx_init(c, doc, (const char *)data, len)) {
        if (c) ctx_free(c);
        free(c);
        return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "rtf: out of memory");
    }
    (void)o;
    c->i = start;
    c->opts = o;
    run(c);
    c->overflow = 0;
    c->depth = 0;
    if (c->para.n || c->raw.n) emit_para(c);
    if (c->n_cells > c->row_start) end_row(c);
    flush_table(c);
    ctx_free(c);
    free(c);
    return 0;
}

/* the HTML of an HTML-encapsulating RTF document; 0 if it is not one */
static int rtf_html(const char *s, size_t n, ux_buf *html)
{
    rtf_ctx *c;
    size_t start, lim = n < 4096 ? n : 4096, i;
    int found = 0;
    if (!is_rtf(s, n, &start)) return 0;
    for (i = start; i + 9 <= lim && !found; i++)
        if (!memcmp(s + i, "\\fromhtml", 9)) found = 1;
    if (!found) return 0;
    c = (rtf_ctx *)malloc(sizeof *c);
    if (!c || !ctx_init(c, NULL, s, n)) {
        if (c) ctx_free(c);
        free(c);
        return 0;
    }
    c->html = html;
    c->i = start;
    run(c);
    flush_raw(c);
    ux_buf_put(html, c->para.p ? c->para.p : "", c->para.n);
    ctx_free(c);
    free(c);
    return 1;
}

size_t ux_mail_rtf_body(ux_doc *d, const char *rtf, size_t n, const ux_parse_opts *o)
{
    ux_buf html, md;
    ux_doc sub;
    ux_err err;
    ux_ser_opts so;
    size_t count = 0;
    ux_buf_init(&html);
    if (rtf_html(rtf, n, &html)) {
        count = ux_mail_html_body(d, html.p ? html.p : "", html.n, o);
        ux_buf_free(&html);
        return count;
    }
    ux_buf_free(&html);
    /* a plain RTF body: its Markdown, split into paragraphs */
    ux_doc_init(&sub, d->arena.limit);
    ux_buf_init(&md);
    memset(&err, 0, sizeof err);
    if (ux_parse_rtf((const uint8_t *)rtf, n, o, &sub, &err) == 0) {
        memset(&so, 0, sizeof so);
        so.md_raw = 1;
        if (ux_ser_md(&sub, &so, &md) == 0) count = ux_mail_text_body(d, md.p ? md.p : "", md.n);
    }
    ux_doc_free(&sub);
    ux_buf_free(&md);
    return count;
}
