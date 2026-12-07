/* md.c - Markdown and plain-text writers (docling conventions: title is "#",
 * section_header level k is k+1 "#"s, lists indented 4 spaces per level,
 * GitHub pipe tables, blocks separated by one blank line). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "extract/serializer.h"
#include "extract/utf.h"
#include "tree.h"

typedef struct {
    ux_buf *out;
    int     text_mode; /* 1 = plain text */
    int     raw;       /* md without escaping */
    int     in_cell;   /* writing the content of a rich table cell */
} w_ctx;

static void sep_block(w_ctx *c)
{
    if (c->out->n) ux_buf_puts(c->out, "\n\n");
}

/* Append text with newlines turned into spaces (single-line contexts). */
static void put_inline(ux_buf *o, const ux_str *s)
{
    size_t i;
    for (i = 0; i < s->n; i++) {
        char ch = s->p[i];
        ux_buf_putc(o, (ch == '\n' || ch == '\r' || ch == '\t') ? ' ' : ch);
    }
}

/* docling's post-processing: '_' not preceded by '\\' becomes '\\_', then
 * html.escape(quote=False) turns & < > into entities. */
static void put_escaped(const w_ctx *c, const ux_str *s, int single_line)
{
    ux_buf *o = c->out;
    size_t i;
    for (i = 0; i < s->n; i++) {
        char ch = s->p[i];
        if (single_line && ch == '\n') ch = ' '; /* headings */
        if (ch == '\n') { /* docling renders line breaks as hard breaks; "\n\n" stays */
            if (i + 1 < s->n && s->p[i + 1] == '\n') {
                ux_buf_puts(o, "\n\n");
                i++;
            } else {
                ux_buf_puts(o, "  \n");
            }
            continue;
        }
        if (c->raw) {
            ux_buf_putc(o, ch);
            continue;
        }
        switch (ch) {
        case '_':
            if (i == 0 || s->p[i - 1] != '\\') ux_buf_putc(o, '\\');
            ux_buf_putc(o, '_');
            break;
        case '&': ux_buf_puts(o, "&amp;"); break;
        case '<': ux_buf_puts(o, "&lt;"); break;
        case '>': ux_buf_puts(o, "&gt;"); break;
        default: ux_buf_putc(o, ch);
        }
    }
}

/* Python's str.isspace() for one code point */
static int py_space(uint32_t u)
{
    return (u >= 0x09 && u <= 0x0D) || (u >= 0x1C && u <= 0x20) || u == 0x85 || u == 0xA0 || u == 0x1680 ||
           (u >= 0x2000 && u <= 0x200A) || u == 0x2028 || u == 0x2029 || u == 0x202F || u == 0x205F ||
           u == 0x3000;
}

static size_t lead_space(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint32_t u;
        size_t l = ux_utf8_next((const uint8_t *)s + i, n - i, &u);
        if (!l || !py_space(u)) break;
        i += l;
    }
    return i;
}

static size_t trail_space(const char *s, size_t n)
{
    size_t e = n;
    while (e > 0) {
        size_t st = e - 1;
        uint32_t u;
        while (st > 0 && ((unsigned char)s[st] & 0xC0) == 0x80) st--;
        if (ux_utf8_next((const uint8_t *)s + st, e - st, &u) != e - st || !py_space(u)) break;
        e = st;
    }
    return n - e;
}

/* markdown_link_destination: "&" before an entity, controls, white space,
 * ( ) < > " and \ are escaped */
static void put_destination(ux_buf *o, const ux_str *h)
{
    size_t i;
    for (i = 0; i < h->n; i++) {
        unsigned char ch = (unsigned char)h->p[i];
        if (ch == '&') {
            size_t k = i + 1;
            if (k < h->n && h->p[k] == '#') k++;
            while (k < h->n && (isalnum((unsigned char)h->p[k]) || h->p[k] == '_' || (unsigned char)h->p[k] >= 0x80))
                k++;
            if (k < h->n && h->p[k] == ';' && k > i + 1 + (h->p[i + 1] == '#')) {
                ux_buf_puts(o, "&amp;");
                continue;
            }
            ux_buf_putc(o, '&');
        } else if (ch <= 0x20 || ch == 0x7F || ch == '(' || ch == ')' || ch == '<' || ch == '>' || ch == '"' ||
                   ch == '\\') {
            ux_buf_printf(o, "%%%02X", ch);
        } else {
            ux_buf_putc(o, (char)ch);
        }
    }
}

static size_t longest_ticks(const char *s, size_t n)
{
    size_t i, run = 0, best = 0;
    for (i = 0; i < n; i++) {
        if (s[i] == '`') { if (++run > best) best = run; }
        else run = 0;
    }
    return best;
}

/* one piece of text as docling's post_process renders it: line breaks,
 * escaping, then markers and link around it with edge white space hoisted
 * out. mode: 0 paragraph, 1 single line (list items, headings). */
static void put_piece(const w_ctx *c, const char *s, size_t n, unsigned fmt, const ux_str *href, int mode)
{
    ux_buf t;
    ux_str piece;
    size_t lead, trail;
    int decorate = !c->text_mode && ((fmt & (UX_F_BOLD | UX_F_ITALIC | UX_F_STRIKE)) ||
                                     (href && href->n && ux_link_safe(href)));
    ux_buf_init(&t);
    if (fmt & UX_F_CODE && !c->text_mode) { /* an inline code item: a code span, no escaping */
        size_t ticks = longest_ticks(s, n) + 1, i;
        int pad = 0;
        if (n && (s[0] == '`' || s[n - 1] == '`')) pad = 1;
        else if (n >= 2 && s[0] == ' ' && s[n - 1] == ' ') {
            for (i = 0; i < n; i++)
                if (s[i] != ' ' && s[i] != '\n' && s[i] != '\r') { pad = 1; break; }
        }
        ux_buf_repeat(&t, '`', ticks);
        if (pad) ux_buf_putc(&t, ' ');
        ux_buf_put(&t, s, n);
        if (pad) ux_buf_putc(&t, ' ');
        ux_buf_repeat(&t, '`', ticks);
    } else {
        piece.p = s;
        piece.n = n;
        if (c->text_mode) {
            if (mode == 1) put_inline(&t, &piece);
            else ux_buf_put(&t, s, n);
        } else {
            w_ctx tc = *c;
            tc.out = &t;
            put_escaped(&tc, &piece, mode == 1);
        }
    }
    if (!decorate) {
        ux_buf_put(c->out, t.p ? t.p : "", t.n);
        ux_buf_free(&t);
        return;
    }
    lead = lead_space(t.p ? t.p : "", t.n);
    if (lead == t.n) { /* white space only: no markers, no empty link */
        ux_buf_put(c->out, t.p ? t.p : "", t.n);
        ux_buf_free(&t);
        return;
    }
    trail = trail_space(t.p, t.n);
    ux_buf_put(c->out, t.p, lead);
    if (href && href->n && ux_link_safe(href)) ux_buf_putc(c->out, '[');
    if (fmt & UX_F_STRIKE) ux_buf_puts(c->out, "~~");
    if (fmt & UX_F_ITALIC) ux_buf_putc(c->out, '*');
    if (fmt & UX_F_BOLD) ux_buf_puts(c->out, "**");
    ux_buf_put(c->out, t.p + lead, t.n - lead - trail);
    if (fmt & UX_F_BOLD) ux_buf_puts(c->out, "**");
    if (fmt & UX_F_ITALIC) ux_buf_putc(c->out, '*');
    if (fmt & UX_F_STRIKE) ux_buf_puts(c->out, "~~");
    if (href && href->n && ux_link_safe(href)) {
        ux_buf_puts(c->out, "](");
        put_destination(c->out, href);
        ux_buf_putc(c->out, ')');
    }
    ux_buf_put(c->out, t.p + t.n - trail, trail);
    ux_buf_free(&t);
}

/* the text of a heading, list item or paragraph: its runs when it has an
 * inline group, else the whole text with the item's formatting */
/* one text: a checkbox gets docling's "- [x] " in front, inside its formatting */
static void put_text_of(const w_ctx *c, const ux_node *r, ux_str txt, int mode)
{
    ux_str h = ux_node_href(r);
    if (r->kind == N_TEXT && r->b->kind == UX_FORMULA) { /* inline: $...$, as it is (plain text too) */
        if (txt.n) {
            ux_buf_putc(c->out, '$');
            ux_buf_put(c->out, txt.p, txt.n);
            ux_buf_putc(c->out, '$');
        }
        return;
    }
    if (r->kind == N_TEXT && !r->span && r->b->kind == UX_PARAGRAPH && (r->b->level == 2 || r->b->level == 3)) {
        ux_buf t;
        int space = txt.n && (txt.p[0] == ' ' || txt.p[0] == '\t' || txt.p[0] == '\n' || txt.p[0] == '\r');
        ux_buf_init(&t);
        ux_buf_puts(&t, r->b->level == 3 ? "- [x]" : "- [ ]");
        if (!space) ux_buf_putc(&t, ' ');
        ux_buf_put(&t, txt.p, txt.n);
        put_piece(c, t.p, t.n, ux_node_fmt(r), &h, mode);
        ux_buf_free(&t);
        return;
    }
    if (r->kind == N_TEXT && !r->span && r->b->kind == UX_CODE) { /* inline code item: a code span */
        put_piece(c, txt.p, txt.n, ux_node_fmt(r) | UX_F_CODE, &h, mode);
        return;
    }
    put_piece(c, txt.p, txt.n, ux_node_fmt(r), &h, mode);
}

static void put_item_text(const w_ctx *c, const ux_tree *t, const ux_node *nd, int mode)
{
    if (nd->has_content_group || (nd->kind == N_GROUP && nd->inline_group)) {
        const ux_node *g = nd->kind == N_GROUP ? nd : &t->nodes[nd->children[0]];
        size_t k;
        for (k = 0; k < g->n_children; k++) {
            const ux_node *r = &t->nodes[g->children[k]];
            put_text_of(c, r, ux_node_text(r), mode);
        }
    } else {
        put_text_of(c, nd, nd->b->text, mode);
    }
}

/* append n bytes of b from offset at (the buffer may move as it grows) */
static void buf_copy_within(ux_buf *b, size_t at, size_t n)
{
    if (!n || !ux_buf_reserve(b, n)) return;
    memcpy(b->p + b->n, b->p + at, n);
    b->n += n;
    b->p[b->n] = '\0';
}

/* Render a table cell the way docling does: newlines to spaces, '|' to "&#124;". */
static void render_cell(ux_buf *o, const ux_str *s)
{
    size_t i;
    for (i = 0; i < s->n; i++) {
        char ch = s->p[i];
        if (ch == '\n') ux_buf_putc(o, ' ');
        else if (ch == '|') ux_buf_puts(o, "&#124;");
        else ux_buf_putc(o, ch);
    }
}

/* docling's _collect_subtree_text: all text of a subtree joined with spaces
 * (an inline group's runs as they are), nested tables flattened */
static void flat_text(ux_buf *o, const ux_tree *t, size_t id)
{
    const ux_node *nd = &t->nodes[id];
    const char *sep = nd->kind == N_GROUP && nd->inline_group ? "" : " ";
    int any = 0;
    size_t i;
    ux_buf part;
    ux_buf_init(&part);
#define FLAT_PART()                                         \
    do {                                                    \
        if (part.n) {                                       \
            if (any) ux_buf_puts(o, sep);                   \
            ux_buf_put(o, part.p, part.n);                  \
            any = 1;                                        \
        }                                                   \
        ux_buf_reset(&part);                                \
    } while (0)
    if (nd->layer) { ux_buf_free(&part); return; }
    if (nd->kind == N_TABLE) {
        const ux_block *b = nd->b;
        size_t r, k;
        for (r = 0; r < b->rows; r++)
            for (k = 0; k < b->cols; k++) {
                long g = ux_tree_cell_group(t, id, r, k);
                if (g >= 0) {
                    if (t->nodes[g].cell_r != r || t->nodes[g].cell_c != k) continue; /* once per merged cell */
                    flat_text(&part, t, (size_t)g);
                } else {
                    ux_buf_put(&part, b->cells[r * b->cols + k].p, b->cells[r * b->cols + k].n);
                }
                FLAT_PART();
            }
        ux_buf_free(&part);
        return;
    }
    if (nd->kind == N_TEXT) {
        ux_str s = ux_node_text(nd);
        ux_buf_put(&part, s.p, s.n);
        FLAT_PART();
    }
    for (i = 0; i < nd->n_children; i++) {
        flat_text(&part, t, nd->children[i]);
        FLAT_PART();
    }
#undef FLAT_PART
    ux_buf_free(&part);
}

static void write_node(w_ctx *c, const ux_tree *t, size_t id, int indent, int first_in_list);

/* a rich cell: its items as Markdown (nested tables flattened), then as a cell */
static void render_rich_cell(ux_buf *o, const w_ctx *c, const ux_tree *t, size_t g)
{
    w_ctx s = *c;
    ux_buf tmp;
    ux_str v;
    size_t i;
    const ux_node *nd = &t->nodes[g];
    ux_buf_init(&tmp);
    s.out = &tmp;
    s.in_cell = 1;
    if (nd->kind == N_PICTURE) write_node(&s, t, g, 0, 1); /* the cell's own picture */
    else
        for (i = 0; i < nd->n_children; i++) write_node(&s, t, nd->children[i], 0, i == 0);
    v.p = tmp.p ? tmp.p : "";
    v.n = tmp.n;
    render_cell(o, &v);
    if (tmp.oom) o->oom = 1;
    ux_buf_free(&tmp);
}

/* str.strip() on the text of o from `from` on (ASCII white space and U+00A0) */
static void strip_from(ux_buf *o, size_t from)
{
    size_t i = from, n = o->n;
    for (;;) {
        if (n > i && (o->p[n - 1] == ' ' || (o->p[n - 1] >= '\t' && o->p[n - 1] <= '\r') || o->p[n - 1] == '\x1c' ||
                      o->p[n - 1] == '\x1d' || o->p[n - 1] == '\x1e' || o->p[n - 1] == '\x1f'))
            n--;
        else if (n >= i + 2 && (unsigned char)o->p[n - 2] == 0xC2 && (unsigned char)o->p[n - 1] == 0xA0)
            n -= 2;
        else
            break;
    }
    for (;;) {
        if (i < n && (o->p[i] == ' ' || (o->p[i] >= '\t' && o->p[i] <= '\r') || (o->p[i] >= '\x1c' && o->p[i] <= '\x1f')))
            i++;
        else if (i + 2 <= n && (unsigned char)o->p[i] == 0xC2 && (unsigned char)o->p[i + 1] == 0xA0)
            i += 2;
        else
            break;
    }
    if (i > from) memmove(o->p + from, o->p + i, n - i);
    o->n = from + (n - i);
    if (o->p) o->p[o->n] = '\0';
}

static int is_digit(char c) { return c >= '0' && c <= '9'; }

/* Digits with single underscores between them (Python numeric literal rules). */
static size_t scan_digits(const char *s, size_t n, size_t i)
{
    size_t start = i;
    while (i < n) {
        if (is_digit(s[i])) { i++; continue; }
        if (s[i] == '_' && i > start && i + 1 < n && is_digit(s[i + 1])) { i++; continue; }
        break;
    }
    return i - start;
}

/* tabulate's int/float test (Python int() or float() accepts the string). */
static int is_number(const char *s, size_t n)
{
    size_t i = 0, d1, d2 = 0;
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i == n) return 0;
    if (s[i] == '+' || s[i] == '-') i++;
    if (n - i == 3 || n - i == 8) { /* inf, nan, infinity: tabulate accepts inf/nan only */
        char w[4];
        size_t k;
        if (n - i == 3) {
            for (k = 0; k < 3; k++) w[k] = (char)(s[i + k] | 0x20);
            if (!memcmp(w, "inf", 3)) return 1;
            if (!memcmp(w, "nan", 3)) return s[0] != '+';
        }
    }
    d1 = scan_digits(s, n, i);
    i += d1;
    if (i < n && s[i] == '.') {
        i++;
        d2 = scan_digits(s, n, i);
        i += d2;
    }
    if (!d1 && !d2) return 0;
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        size_t de;
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) i++;
        de = scan_digits(s, n, i);
        if (!de) return 0;
        i += de;
    }
    return i == n;
}

#define MD_MAX_COLS 1024

/* The cell at a slot as docling-core's grid has it: its first slot, text,
 * whether it is a column header (an empty slot is not). */
static void md_slot(const ux_tree *t, size_t id, size_t r, size_t c, size_t *r0, size_t *c0, int *hdr, int *text)
{
    const ux_block *b = t->nodes[id].b;
    size_t rs, cs, k;
    const ux_str *s;
    int empty;
    ux_table_cell(t, id, r, c, r0, c0, &rs, &cs);
    s = &b->cells[*r0 * b->cols + *c0];
    empty = (b->sparse && ux_tree_cell_group(t, id, *r0, *c0) < 0 && !s->n) || (b->absent && b->absent[*r0 * b->cols + *c0]);
    if (b->cell_flags) *hdr = !empty && (b->cell_flags[*r0 * b->cols + *c0] & UX_CELL_COL_HEADER);
    else *hdr = !empty && *r0 < b->header_rows;
    *text = 0;
    for (k = 0; k < s->n; k++)
        if (!strchr(" \t\n\r\f\v", s->p[k])) *text = 1;
}

/* docling-core's header row count (TableData._count_column_header_rows,
 * then 1 for a table that flags no header below row 0) */
static size_t md_header_rows(const ux_tree *t, size_t id)
{
    const ux_block *b = t->nodes[id].b;
    size_t r, c, r0, c0, first = (size_t)-1, n = 0;
    int hdr, text, below = 0, any_below = 0;
    for (r = 0; r < b->rows; r++)
        for (c = 0; c < b->cols; c++) {
            md_slot(t, id, r, c, &r0, &c0, &hdr, &text);
            if (r0 == r && c0 == c && c0 < first) {
                /* table_cells leave out empty slots */
                const ux_str *s = &b->cells[r0 * b->cols + c0];
                int empty = (b->sparse && ux_tree_cell_group(t, id, r0, c0) < 0 && !s->n) || (b->absent && b->absent[r0 * b->cols + c0]);
                if (!empty) first = c0;
            }
        }
    if (first == (size_t)-1) first = 0;
    for (r = 1; r < b->rows; r++)
        for (c = 0; c < b->cols; c++) {
            md_slot(t, id, r, c, &r0, &c0, &hdr, &text);
            if (hdr) any_below = 1;
            if (hdr && c0 == first && r0 == r) below = 1;
        }
    for (r = 0; r < b->rows; r++) {
        int flagged = 0, body = 0;
        for (c = 0; c < b->cols; c++) {
            md_slot(t, id, r, c, &r0, &c0, &hdr, &text);
            if (r0 != r) continue;
            if (hdr) flagged = 1;
            else if (text && c0 != first && (r > 0 || below)) body = 1;
        }
        if (!flagged || body) break;
        n++;
    }
    if (!n && b->rows && !any_below) n = 1;
    return n;
}

/* GitHub table as tabulate(tablefmt="github", disable_numparse=True) prints
 * it in docling: the column header rows are joined per column with " - "
 * (a text repeated from the row above once), columns whose non-empty body
 * cells are all numeric are right-aligned, minimum width is header width + 2. */
static void write_table_md(w_ctx *c, const ux_tree *t, size_t id)
{
    const ux_block *b = t->nodes[id].b;
    size_t r, k, cols = b->cols < MD_MAX_COLS ? b->cols : MD_MAX_COLS, nh;
    size_t *widths, *offs, *hoff;
    unsigned char *right;
    ux_buf cells;
    if (!b->rows || !cols) return;
    nh = md_header_rows(t, id);
    widths = (size_t *)calloc(cols, sizeof(size_t));
    right = (unsigned char *)calloc(cols, 1);
    offs = (size_t *)calloc(b->rows * cols + 1, sizeof(size_t));
    hoff = (size_t *)calloc(cols + 1, sizeof(size_t));
    if (!widths || !right || !offs || !hoff) {
        free(widths); free(right); free(offs); free(hoff);
        c->out->oom = 1;
        return;
    }
    /* render all cells once */
    ux_buf_init(&cells);
    for (r = 0; r < b->rows; r++)
        for (k = 0; k < cols; k++) {
            long g = ux_tree_cell_group(t, id, r, k);
            offs[r * cols + k] = cells.n;
            if (g < 0) render_cell(&cells, &b->cells[r * b->cols + k]);
            else if (k > 0 && ux_tree_cell_group(t, id, r, k - 1) == g) /* merged: the same text */
                buf_copy_within(&cells, offs[r * cols + k - 1], offs[r * cols + k] - offs[r * cols + k - 1]);
            else if (r > 0 && ux_tree_cell_group(t, id, r - 1, k) == g)
                buf_copy_within(&cells, offs[(r - 1) * cols + k], offs[(r - 1) * cols + k + 1] - offs[(r - 1) * cols + k]);
            else render_rich_cell(&cells, c, t, (size_t)g);
            if (r >= nh) strip_from(&cells, offs[r * cols + k]); /* tabulate strips body cells, not headers */
        }
    offs[b->rows * cols] = cells.n;
#define CELL(rr, kk) (cells.p + offs[(rr) * cols + (kk)])
#define CELLN(rr, kk) (offs[(rr) * cols + (kk) + 1] - offs[(rr) * cols + (kk)])
    /* the header: per column, the header rows' texts joined */
    for (k = 0; k < cols; k++) {
        size_t start = cells.n, last = 0, lastn = 0;
        int have = 0;
        for (r = 0; r < nh; r++) {
            size_t o = offs[r * cols + k], n = CELLN(r, k);
            if (!n || (have && n == lastn && !memcmp(cells.p + last, cells.p + o, n))) continue;
            if (have) ux_buf_puts(&cells, " - ");
            buf_copy_within(&cells, o, n);
            last = o, lastn = n, have = 1;
        }
        hoff[k] = start;
    }
    hoff[cols] = cells.n;
#define HDR(kk) (cells.p + hoff[kk])
#define HDRN(kk) (hoff[(kk) + 1] - hoff[kk])
    for (k = 0; k < cols; k++) {
        int numeric = 0, other = 0;
        widths[k] = ux_utf8_width(HDR(k), HDRN(k)) + 2;
        for (r = nh; r < b->rows; r++) {
            size_t w = ux_utf8_width(CELL(r, k), CELLN(r, k));
            if (w > widths[k]) widths[k] = w;
            if (CELLN(r, k)) {
                if (is_number(CELL(r, k), CELLN(r, k))) numeric = 1;
                else other = 1;
            }
        }
        right[k] = numeric && !other;
    }
    sep_block(c);
    for (r = nh; r <= b->rows; r++) { /* the header line, then the body rows */
        int head = r == nh;
        size_t row = head ? 0 : r - 1;
        if (!head) ux_buf_putc(c->out, '\n');
        ux_buf_putc(c->out, '|');
        for (k = 0; k < cols; k++) {
            const char *p = head ? HDR(k) : CELL(row, k);
            size_t n = head ? HDRN(k) : CELLN(row, k);
            size_t pad = widths[k] - ux_utf8_width(p, n);
            ux_buf_putc(c->out, ' ');
            if (right[k]) ux_buf_repeat(c->out, ' ', pad);
            ux_buf_put(c->out, p, n);
            if (!right[k]) ux_buf_repeat(c->out, ' ', pad);
            ux_buf_puts(c->out, " |");
        }
        if (head) {
            ux_buf_puts(c->out, "\n|");
            for (k = 0; k < cols; k++) {
                ux_buf_repeat(c->out, '-', widths[k] + 2);
                ux_buf_putc(c->out, '|');
            }
        }
    }
#undef CELL
#undef CELLN
#undef HDR
#undef HDRN
    ux_buf_free(&cells);
    free(widths);
    free(right);
    free(offs);
    free(hoff);
}

static void write_group(w_ctx *c, const ux_tree *t, size_t id, int indent)
{
    const ux_node *g = &t->nodes[id];
    size_t i;
    for (i = 0; i < g->n_children; i++) write_node(c, t, g->children[i], indent, i == 0);
}

static void write_node(w_ctx *c, const ux_tree *t, size_t id, int indent, int first_in_list)
{
    const ux_node *nd = &t->nodes[id];
    const ux_block *b = nd->b;
    size_t i;

    if (nd->layer) return; /* docling exports the body layer only */
    if (nd->caption && nd->cap_used) return; /* written with its table or picture; docling writes an unused one as text */
    if (nd->kind == N_GROUP && nd->inline_group) { /* a paragraph of runs */
        size_t mark = c->out->n, start;
        sep_block(c);
        start = c->out->n;
        put_item_text(c, t, nd, 0);
        if (c->out->n == start) c->out->n = mark; /* docling: nothing for empty text */
        return;
    }
    if (nd->kind == N_GROUP && nd->section && !ux_node_is_list(nd)) { /* a sheet, slide or section: its items */
        for (i = 0; i < nd->n_children; i++) write_node(c, t, nd->children[i], nd->section->kind == UX_GROUP ? indent : 0, 1);
        return;
    }
    if (nd->kind == N_GROUP) {
        /* a list nested in a list item is indented one more level */
        write_group(c, t, id, nd->parent >= 0 && t->nodes[nd->parent].kind == N_TEXT && t->nodes[nd->parent].b->kind == UX_LIST_ITEM ? indent + 1 : indent);
        return;
    }
    if (nd->kind == N_TABLE) {
        if (c->in_cell) { /* a table in a rich cell: its text, flattened */
            ux_buf flat;
            ux_buf_init(&flat);
            flat_text(&flat, t, id);
            if (flat.n) {
                sep_block(c);
                ux_buf_put(c->out, flat.p, flat.n);
            }
            if (flat.oom) c->out->oom = 1;
            ux_buf_free(&flat);
            return;
        }
        { /* the caption first (docling: its text alone) */
            const ux_node *cn = ux_node_caption(t, nd);
            ux_str ct = cn && !cn->layer ? ux_node_text(cn) : (ux_str){"", 0};
            if (ct.n) {
                sep_block(c);
                put_piece(c, ct.p, ct.n, 0, NULL, 0);
            }
        }
        write_table_md(c, t, id); /* docling's text export keeps pipe tables too */
        return;
    }
    if (nd->kind == N_PICTURE) { /* docling: caption, then a placeholder in Markdown */
        const ux_node *cn = ux_node_caption(t, nd);
        ux_str ct = cn && !cn->layer ? ux_node_text(cn) : (ux_str){"", 0};
        if (ct.n) {
            sep_block(c);
            put_piece(c, ct.p, ct.n, 0, NULL, 0);
        }
        if (!c->text_mode) {
            sep_block(c);
            ux_buf_puts(c->out, "<!-- image -->");
        }
        /* docling's meta, after the picture: description, classification, chart data */
        if (b->desc.n) {
            sep_block(c);
            put_piece(c, b->desc.p, b->desc.n, 0, NULL, 0);
        }
        if (b->cls) {
            char h[64];
            size_t k;
            snprintf(h, sizeof h, "%s", b->cls);
            for (k = 0; h[k]; k++) if (h[k] == '_') h[k] = ' ';
            if (h[0] >= 'a' && h[0] <= 'z') h[0] = (char)(h[0] - 32);
            sep_block(c);
            ux_buf_puts(c->out, h);
        }
        if (b->rows && b->cols && b->cells) write_table_md(c, t, id);
        return;
    }
    switch (b->kind) {
    case UX_LIST_ITEM: {
        size_t piece0 = 1;
        /* first item of a top-level list starts a block; others a line */
        if (first_in_list && indent == 0) sep_block(c);
        else if (c->out->n) ux_buf_putc(c->out, '\n');
        ux_buf_repeat(c->out, ' ', (size_t)indent * 4);
        if (b->marker.p) { /* docling-core: a valid marker alone, else "-" or the number, then the marker if it has letters or digits */
            const char *m = b->marker.p;
            size_t mn = b->marker.n, k = 0;
            int valid = mn == 1 && (m[0] == '-' || m[0] == '*' || m[0] == '+'), alnum = 0;
            if (!valid && mn >= 2 && m[mn - 1] == '.') { /* \d+\. with Unicode digits */
                uint32_t cp;
                size_t l = 1;
                for (k = 0; k + 1 < mn && (l = ux_utf8_next((const uint8_t *)m + k, mn - 1 - k, &cp)) && ux_u_isdigit(cp); k += l) {}
                valid = k + 1 == mn;
            }
            for (k = 0; k < mn && !alnum;) { /* any Unicode letter or digit, as Python's isalnum */
                uint32_t cp;
                size_t l = ux_utf8_next((const uint8_t *)m + k, mn - k, &cp);
                if (!l) break;
                alnum = ux_u_isalnum(cp);
                k += l;
            }
            if (!valid) {
                size_t at = c->out->n;
                if (!mn && nd->parent >= 0 && t->nodes[nd->parent].ordered) ux_buf_printf(c->out, "%zu. ", nd->ordinal);
                else ux_buf_puts(c->out, "- ");
                piece0 = c->out->n - at - 1;
            } else {
                for (piece0 = 0, k = 0; k < mn; k++) /* Python's len: code points */
                    if (((unsigned char)m[k] & 0xC0) != 0x80) piece0++;
            }
            if (valid || alnum) {
                ux_buf_put(c->out, m, mn);
                ux_buf_putc(c->out, ' ');
            }
        } else {
            size_t at = c->out->n;
            if (b->ordered) ux_buf_printf(c->out, "%zu. ", nd->ordinal);
            else ux_buf_puts(c->out, "- ");
            piece0 = c->out->n - at - 1;
        }
        put_item_text(c, t, nd, 0); /* line breaks as in paragraphs */
        {
            int cont = 0;
            for (i = nd->has_content_group ? 1 : 0; i < nd->n_children; i++) {
                const ux_node *k = &t->nodes[nd->children[i]];
                if (!(k->kind == N_GROUP && ux_node_is_list(k))) cont = 1;
            }
            if (!cont) { /* only sub-lists: one line per item */
                for (i = nd->has_content_group ? 1 : 0; i < nd->n_children; i++) write_node(c, t, nd->children[i], indent, 0);
                return;
            }
        }
        { /* docling-core's list continuations: the children as top-level blocks,
           * indented to the content column, after a blank line (one newline when
           * the marker has no text), and a blank line before the next item */
            ux_buf tmp;
            w_ctx tc = *c;
            size_t lead = (size_t)indent * 4 + piece0 + 1, p0;
            int line_start = 1;
            ux_buf_init(&tmp);
            tc.out = &tmp;
            for (i = nd->has_content_group ? 1 : 0; i < nd->n_children; i++) {
                const ux_node *k = &t->nodes[nd->children[i]];
                if (k->kind == N_GROUP && ux_node_is_list(k)) {
                    write_group(&tc, t, nd->children[i], 0); /* its first item separates */
                } else {
                    write_node(&tc, t, nd->children[i], 0, 1);
                }
            }
            ux_buf_puts(c->out, !nd->has_content_group && !b->text.n ? "\n" : "\n\n");
            for (p0 = 0; p0 < tmp.n; p0++) {
                if (line_start) {
                    size_t e = p0;
                    while (e < tmp.n && tmp.p[e] != '\n' && (tmp.p[e] == ' ' || tmp.p[e] == '\t')) e++;
                    if (e < tmp.n && tmp.p[e] != '\n') ux_buf_repeat(c->out, ' ', lead);
                }
                ux_buf_putc(c->out, tmp.p[p0]);
                line_start = tmp.p[p0] == '\n';
            }
            /* docling's list drops the "\n" of its last item */
            if (nd->parent < 0 || t->nodes[nd->parent].n_children == 0 ||
                t->nodes[nd->parent].children[t->nodes[nd->parent].n_children - 1] != id)
                ux_buf_putc(c->out, '\n');
            if (tmp.oom) c->out->oom = 1;
            ux_buf_free(&tmp);
        }
        return;
    }
    case UX_HEADING:
        sep_block(c);
        if (!c->text_mode && !c->in_cell) { /* docling: a heading in a cell is plain text */
            ux_buf_repeat(c->out, '#', (size_t)(b->level < 1 ? 1 : b->level > 6 ? 6 : b->level));
            ux_buf_putc(c->out, ' ');
        }
        put_item_text(c, t, nd, 1);
        break;
    case UX_FORMULA: /* docling: $$...$$ (plain text too), nothing when empty */
        if (!b->text.n) break;
        sep_block(c);
        ux_buf_puts(c->out, "$$");
        ux_buf_put(c->out, b->text.p, b->text.n);
        ux_buf_puts(c->out, "$$");
        break;
    case UX_CODE:
        if (c->text_mode && !b->text.n) break; /* docling: an empty code item adds nothing */
        sep_block(c);
        if (!c->text_mode) {
            const char *lang = ux_code_language(b->lang.p, b->lang.n);
            ux_buf_puts(c->out, "```");
            for (; lang && *lang; lang++) ux_buf_putc(c->out, (char)tolower((unsigned char)*lang));
            ux_buf_putc(c->out, '\n');
        }
        ux_buf_put(c->out, b->text.p, b->text.n);
        if (!c->text_mode) ux_buf_puts(c->out, "\n```");
        break;
    default: { /* paragraphs and quotes (docling has no quote label) */
        size_t mark = c->out->n, start;
        sep_block(c);
        start = c->out->n;
        put_item_text(c, t, nd, 0);
        if (c->out->n == start) c->out->n = mark; /* docling: nothing for empty text */
        break;
    }
    }
    /* doc->tree: what is under a heading or text */
    for (i = nd->has_content_group ? 1 : 0; i < nd->n_children; i++) write_node(c, t, nd->children[i], indent, 1);
}

static int write_doc(const ux_doc *d, ux_buf *out, int text_mode, int raw)
{
    ux_tree t;
    w_ctx c;
    size_t i;
    if (ux_tree_build(d, &t)) { ux_tree_free(&t); return UX_E_NOMEM; }
    c.out = out;
    c.text_mode = text_mode;
    c.raw = raw;
    c.in_cell = 0;
    for (i = 0; i < t.n_body; i++) write_node(&c, &t, t.body[i], 0, 1);
    if (out->n) ux_buf_putc(out, '\n');
    ux_tree_free(&t);
    return out->oom ? UX_E_NOMEM : 0;
}

int ux_ser_md(const ux_doc *d, const ux_ser_opts *o, ux_buf *out)
{
    return write_doc(d, out, 0, o ? o->md_raw : 0);
}

int ux_ser_text(const ux_doc *d, const ux_ser_opts *o, ux_buf *out)
{
    (void)o;
    return write_doc(d, out, 1, 0);
}
