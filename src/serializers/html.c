/* html.c - semantic HTML5 writer; everything escaped, no external resources */
#include <stdio.h>
#include <string.h>

#include "extract/serializer.h"
#include "tree.h"

static void esc(ux_buf *o, const char *s, size_t n)
{
    size_t i, run = 0;
    for (i = 0; i < n; i++) {
        const char *rep = NULL;
        switch (s[i]) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        default: break;
        }
        if (!rep) { run++; continue; }
        if (run) ux_buf_put(o, s + i - run, run);
        run = 0;
        ux_buf_puts(o, rep);
    }
    if (run) ux_buf_put(o, s + n - run, run);
}

static void write_node(ux_buf *o, const ux_tree *t, size_t id);

static void write_children(ux_buf *o, const ux_tree *t, const ux_node *nd)
{
    size_t i;
    for (i = 0; i < nd->n_children; i++) write_node(o, t, nd->children[i]);
}

static void write_node(ux_buf *o, const ux_tree *t, size_t id)
{
    const ux_node *nd = &t->nodes[id];
    const ux_block *b = nd->b;
    size_t r, c;
    if (nd->kind == N_GROUP) {
        ux_buf_puts(o, nd->ordered ? "<ol>\n" : "<ul>\n");
        write_children(o, t, nd);
        ux_buf_puts(o, nd->ordered ? "</ol>\n" : "</ul>\n");
        return;
    }
    if (nd->kind == N_TABLE) {
        ux_buf_puts(o, "<table>\n");
        for (r = 0; r < b->rows; r++) {
            const char *cell = r < b->header_rows ? "th" : "td";
            if (r == 0 && b->header_rows) ux_buf_puts(o, "<thead>\n");
            if (r == b->header_rows) ux_buf_puts(o, "<tbody>\n");
            ux_buf_puts(o, "<tr>");
            for (c = 0; c < b->cols; c++) {
                const ux_str *s = &b->cells[r * b->cols + c];
                ux_buf_printf(o, "<%s>", cell);
                esc(o, s->p, s->n);
                ux_buf_printf(o, "</%s>", cell);
            }
            ux_buf_puts(o, "</tr>\n");
            if (r + 1 == b->header_rows) ux_buf_puts(o, "</thead>\n");
        }
        if (b->rows > b->header_rows) ux_buf_puts(o, "</tbody>\n");
        ux_buf_puts(o, "</table>\n");
        return;
    }
    if (nd->kind == N_PICTURE) {
        ux_buf_puts(o, "<figure></figure>\n");
        return;
    }
    switch (b->kind) {
    case UX_HEADING: {
        int lv = b->level < 1 ? 1 : b->level > 6 ? 6 : b->level;
        ux_buf_printf(o, "<h%d>", lv);
        esc(o, b->text.p, b->text.n);
        ux_buf_printf(o, "</h%d>\n", lv);
        return;
    }
    case UX_LIST_ITEM:
        ux_buf_puts(o, "<li>");
        esc(o, b->text.p, b->text.n);
        if (nd->n_children) {
            ux_buf_putc(o, '\n');
            write_children(o, t, nd);
        }
        ux_buf_puts(o, "</li>\n");
        return;
    case UX_CODE:
        ux_buf_puts(o, "<pre><code>");
        esc(o, b->text.p, b->text.n);
        ux_buf_puts(o, "</code></pre>\n");
        return;
    case UX_QUOTE:
        ux_buf_puts(o, "<blockquote>");
        esc(o, b->text.p, b->text.n);
        ux_buf_puts(o, "</blockquote>\n");
        return;
    default:
        ux_buf_puts(o, "<p>");
        esc(o, b->text.p, b->text.n);
        ux_buf_puts(o, "</p>\n");
        return;
    }
}

int ux_ser_html(const ux_doc *d, const ux_ser_opts *o, ux_buf *out)
{
    ux_tree t;
    size_t i;
    const char *name = o->name ? o->name : "document";
    if (ux_tree_build(d, &t)) { ux_tree_free(&t); return UX_E_NOMEM; }
    ux_buf_puts(out, "<!DOCTYPE html>\n<html>\n<head>\n<meta charset=\"UTF-8\">\n<title>");
    esc(out, name, strlen(name));
    ux_buf_puts(out, "</title>\n<style>\n"
                     "body{font-family:system-ui,sans-serif;max-width:52rem;margin:2rem auto;padding:0 1rem;line-height:1.5}\n"
                     "table{border-collapse:collapse}th,td{border:1px solid #999;padding:.25rem .5rem;text-align:left}\n"
                     "pre{background:#f4f4f4;padding:.75rem;overflow:auto}\n"
                     "</style>\n</head>\n<body>\n<article>\n");
    for (i = 0; i < t.n_body; i++) write_node(out, &t, t.body[i]);
    ux_buf_puts(out, "</article>\n</body>\n</html>\n");
    ux_tree_free(&t);
    return out->oom ? UX_E_NOMEM : 0;
}
