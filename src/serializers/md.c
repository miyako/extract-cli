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
        if (single_line && (ch == '\n' || ch == '\r' || ch == '\t')) ch = ' ';
        if (ch == '\n') { /* docling renders line breaks as Markdown hard breaks */
            ux_buf_puts(o, "  \n");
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

/* GitHub table as tabulate(tablefmt="github", disable_numparse=True) prints
 * it in docling: first row is the header, columns whose non-empty body cells
 * are all numeric are right-aligned, minimum width is header width + 2. */
static void write_table_md(w_ctx *c, const ux_block *b)
{
    size_t r, k, cols = b->cols < MD_MAX_COLS ? b->cols : MD_MAX_COLS;
    size_t *widths, *offs;
    unsigned char *right;
    ux_buf cells;
    if (!b->rows || !cols) return;
    widths = (size_t *)calloc(cols, sizeof(size_t));
    right = (unsigned char *)calloc(cols, 1);
    offs = (size_t *)calloc(b->rows * cols + 1, sizeof(size_t));
    if (!widths || !right || !offs) {
        free(widths); free(right); free(offs);
        c->out->oom = 1;
        return;
    }
    /* render all cells once */
    ux_buf_init(&cells);
    for (r = 0; r < b->rows; r++)
        for (k = 0; k < cols; k++) {
            offs[r * cols + k] = cells.n;
            render_cell(&cells, &b->cells[r * b->cols + k]);
        }
    offs[b->rows * cols] = cells.n;
#define CELL(rr, kk) (cells.p + offs[(rr) * cols + (kk)])
#define CELLN(rr, kk) (offs[(rr) * cols + (kk) + 1] - offs[(rr) * cols + (kk)])
    for (k = 0; k < cols; k++) {
        int numeric = 0, other = 0;
        widths[k] = ux_utf8_width(CELL(0, k), CELLN(0, k)) + 2;
        for (r = 0; r < b->rows; r++) {
            size_t w = ux_utf8_width(CELL(r, k), CELLN(r, k));
            if (w > widths[k]) widths[k] = w;
            if (r > 0 && CELLN(r, k)) {
                if (is_number(CELL(r, k), CELLN(r, k))) numeric = 1;
                else other = 1;
            }
        }
        right[k] = numeric && !other;
    }
    sep_block(c);
    for (r = 0; r < b->rows; r++) {
        if (r) ux_buf_putc(c->out, '\n');
        ux_buf_putc(c->out, '|');
        for (k = 0; k < cols; k++) {
            size_t pad = widths[k] - ux_utf8_width(CELL(r, k), CELLN(r, k));
            ux_buf_putc(c->out, ' ');
            if (right[k]) ux_buf_repeat(c->out, ' ', pad);
            ux_buf_put(c->out, CELL(r, k), CELLN(r, k));
            if (!right[k]) ux_buf_repeat(c->out, ' ', pad);
            ux_buf_puts(c->out, " |");
        }
        if (r == 0) {
            ux_buf_puts(c->out, "\n|");
            for (k = 0; k < cols; k++) {
                ux_buf_repeat(c->out, '-', widths[k] + 2);
                ux_buf_putc(c->out, '|');
            }
        }
    }
#undef CELL
#undef CELLN
    ux_buf_free(&cells);
    free(widths);
    free(right);
    free(offs);
}

static void write_node(w_ctx *c, const ux_tree *t, size_t id, int indent, int first_in_list);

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

    if (nd->kind == N_GROUP) {
        write_group(c, t, id, nd->parent < 0 ? 0 : indent + 1);
        return;
    }
    if (nd->kind == N_TABLE) {
        write_table_md(c, b); /* docling's text export keeps pipe tables too */
        return;
    }
    if (nd->kind == N_PICTURE) { /* docling: a placeholder in Markdown, nothing in text */
        if (!c->text_mode) {
            sep_block(c);
            ux_buf_puts(c->out, "<!-- image -->");
        }
        return;
    }
    switch (b->kind) {
    case UX_LIST_ITEM:
        /* first item of a top-level list starts a block; others a line */
        if (first_in_list && indent == 0) sep_block(c);
        else if (c->out->n) ux_buf_putc(c->out, '\n');
        ux_buf_repeat(c->out, ' ', (size_t)indent * 4);
        if (b->ordered) ux_buf_printf(c->out, "%zu. ", nd->ordinal);
        else ux_buf_puts(c->out, "- ");
        if (c->text_mode) put_inline(c->out, &b->text);
        else put_escaped(c, &b->text, 1);
        for (i = 0; i < nd->n_children; i++) write_node(c, t, nd->children[i], indent, 0);
        return;
    case UX_HEADING:
        sep_block(c);
        if (!c->text_mode) {
            ux_buf_repeat(c->out, '#', (size_t)(b->level < 1 ? 1 : b->level > 6 ? 6 : b->level));
            ux_buf_putc(c->out, ' ');
        }
        if (c->text_mode) put_inline(c->out, &b->text);
        else put_escaped(c, &b->text, 1);
        return;
    case UX_CODE:
        sep_block(c);
        if (!c->text_mode) {
            const char *lang = ux_code_language(b->lang.p, b->lang.n);
            ux_buf_puts(c->out, "```");
            for (; lang && *lang; lang++) ux_buf_putc(c->out, (char)tolower((unsigned char)*lang));
            ux_buf_putc(c->out, '\n');
        }
        ux_buf_put(c->out, b->text.p, b->text.n);
        if (!c->text_mode) ux_buf_puts(c->out, "\n```");
        return;
    default: /* paragraphs and quotes (docling has no quote label) */
        sep_block(c);
        if (c->text_mode) ux_buf_put(c->out, b->text.p, b->text.n);
        else put_escaped(c, &b->text, 0);
        return;
    }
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
