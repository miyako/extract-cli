/* html.c - semantic HTML5 writer; everything escaped, no external resources */
#include <ctype.h>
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

/* escaped text with line breaks as <br>, as docling writes text (not code) */
static void esc_br(ux_buf *o, const char *s, size_t n)
{
    size_t i, a = 0;
    for (i = 0; i < n; i++)
        if (s[i] == '\n') {
            esc(o, s + a, i - a);
            ux_buf_puts(o, "<br>");
            a = i + 1;
        }
    esc(o, s + a, n - a);
}

/* code: an inline code item, kept as it is (no <br>, edge spaces inside <code>) */
static void put_run(ux_buf *o, ux_str txt, unsigned fmt, ux_str href, int code)
{
    void (*put)(ux_buf *, const char *, size_t) = code ? esc : esc_br;
    static const struct { unsigned f; const char *tag; } tags[] = {
        {UX_F_BOLD, "strong"}, {UX_F_ITALIC, "em"}, {UX_F_UNDERLINE, "u"}, {UX_F_STRIKE, "del"},
        {UX_F_SUB, "sub"}, {UX_F_SUP, "sup"}, {UX_F_CODE, "code"}};
    int link = href.n && ux_link_safe(&href), k;
    size_t lead = 0, trail = 0;
    if (!fmt && !link) {
        put(o, txt.p, txt.n);
        return;
    }
    /* edge white space stays outside the tags */
    while (!code && lead < txt.n && (txt.p[lead] == ' ' || txt.p[lead] == '\n' || txt.p[lead] == '\t')) lead++;
    while (!code && trail < txt.n - lead && (txt.p[txt.n - 1 - trail] == ' ' || txt.p[txt.n - 1 - trail] == '\n' ||
                                    txt.p[txt.n - 1 - trail] == '\t'))
        trail++;
    put(o, txt.p, lead);
    txt.p += lead;
    txt.n -= lead + trail;
    if (link) {
        ux_buf_puts(o, "<a href=\"");
        esc(o, href.p, href.n);
        ux_buf_puts(o, "\">");
    }
    for (k = 6; k >= 0; k--)
        if (fmt & tags[k].f) ux_buf_printf(o, "<%s>", tags[k].tag);
    put(o, txt.p, txt.n);
    for (k = 0; k < 7; k++)
        if (fmt & tags[k].f) ux_buf_printf(o, "</%s>", tags[k].tag);
    if (link) ux_buf_puts(o, "</a>");
    put(o, txt.p + txt.n, trail);
}

/* the text of an item: its runs when it has an inline group */
static void put_text(ux_buf *o, const ux_tree *t, const ux_node *nd)
{
    if (nd->has_content_group || (nd->kind == N_GROUP && nd->inline_group)) {
        const ux_node *g = nd->kind == N_GROUP ? nd : &t->nodes[nd->children[0]];
        size_t k;
        for (k = 0; k < g->n_children; k++) {
            const ux_node *r = &t->nodes[g->children[k]];
            if (r->kind == N_TEXT && r->b->kind == UX_FORMULA) { /* docling without MathML */
                ux_str f = ux_node_text(r);
                ux_buf_puts(o, f.n ? "<code>" : "<span class=\"formula-not-decoded\">");
                if (f.n) esc(o, f.p, f.n);
                else ux_buf_puts(o, "Formula not decoded");
                ux_buf_puts(o, f.n ? "</code>" : "</span>");
                continue;
            }
            /* a code item among runs: <code>, as docling writes inline code */
            {
                int code = r->kind == N_TEXT && !r->span && r->b->kind == UX_CODE;
                put_run(o, ux_node_text(r), ux_node_fmt(r) | (code ? UX_F_CODE : 0), ux_node_href(r), code);
            }
        }
    } else {
        put_run(o, nd->b->text, ux_node_fmt(nd), ux_node_href(nd), 0);
    }
}

static void write_children(ux_buf *o, const ux_tree *t, const ux_node *nd)
{
    size_t i;
    for (i = nd->has_content_group ? 1 : 0; i < nd->n_children; i++) write_node(o, t, nd->children[i]);
}

static void write_node(ux_buf *o, const ux_tree *t, size_t id)
{
    const ux_node *nd = &t->nodes[id];
    const ux_block *b = nd->b;
    size_t r, c;
    if (nd->layer) return; /* the body layer only, as in Markdown */
    if (nd->caption) return;   /* inside its table */
    if (nd->kind == N_GROUP && nd->inline_group) {
        ux_buf_puts(o, "<p>");
        put_text(o, t, nd);
        ux_buf_puts(o, "</p>\n");
        return;
    }
    if (nd->kind == N_GROUP && (nd->rich_cell || (nd->section && !ux_node_is_list(nd)))) {
        if (nd->field) /* docling-core's HTML has no form fields */
            ux_buf_puts(o, nd->field == 1 ? "<!-- Unhandled item type: FieldRegionItem -->\n"
                                          : "<!-- Unhandled item type: FieldItem -->\n");
        write_children(o, t, nd);
        return;
    }
    if (nd->kind == N_GROUP) { /* docling: nothing for a list with nothing in it */
        size_t at = o->n, in;
        ux_buf_puts(o, nd->ordered ? "<ol>\n" : "<ul>\n");
        in = o->n;
        write_children(o, t, nd);
        if (o->n == in) { o->n = at; if (o->p) o->p[at] = '\0'; }
        else ux_buf_puts(o, nd->ordered ? "</ol>\n" : "</ul>\n");
        return;
    }
    if (nd->kind == N_TABLE) {
        ux_buf_puts(o, "<table>\n");
        if (nd->cap_node) {
            const ux_node *cn = &t->nodes[nd->cap_node - 1];
            ux_buf_puts(o, "<caption>");
            put_run(o, ux_node_text(cn), ux_node_fmt(cn), ux_node_href(cn), 0);
            ux_buf_puts(o, "</caption>\n");
        }
        for (r = 0; r < b->rows; r++) {
            if (r == 0 && b->header_rows) ux_buf_puts(o, "<thead>\n");
            if (r == b->header_rows) ux_buf_puts(o, "<tbody>\n");
            ux_buf_puts(o, "<tr>");
            for (c = 0; c < b->cols; c++) {
                const ux_str *s = &b->cells[r * b->cols + c];
                long g = ux_tree_cell_group(t, id, r, c);
                size_t r0, c0, rs, cs;
                const char *cell;
                if (!ux_table_cell(t, id, r, c, &r0, &c0, &rs, &cs)) continue; /* covered by a merged cell */
                /* docling: <th> for column headers, row headers and row sections */
                if (b->cell_flags) cell = b->cell_flags[r * b->cols + c] ? "th" : "td";
                else cell = r < b->header_rows || c < b->header_cols ? "th" : "td";
                ux_buf_printf(o, "<%s", cell);
                if (rs > 1) ux_buf_printf(o, " rowspan=\"%zu\"", rs);
                if (cs > 1) ux_buf_printf(o, " colspan=\"%zu\"", cs);
                ux_buf_putc(o, '>');
                if (g >= 0) write_node(o, t, (size_t)g); /* a rich cell: its items */
                else esc_br(o, s->p, s->n);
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
        const ux_node *cn = ux_node_caption(t, nd);
        size_t fig = o->n;
        ux_buf_puts(o, "<figure>");
        if (cn && ux_node_text(cn).n) {
            ux_buf_puts(o, "<figcaption>");
            put_run(o, ux_node_text(cn), cn->b == b ? ux_node_fmt(nd) : ux_node_fmt(cn), cn->b == b ? ux_node_href(nd) : ux_node_href(cn), 0);
            ux_buf_puts(o, "</figcaption>");
        }
        if (b->desc.n || b->cls || (b->rows && b->cols && b->cells)) { /* docling's meta */
            ux_buf_puts(o, "<details class=\"docling-meta\"><summary>Meta</summary>");
            if (b->desc.n) {
                ux_buf_puts(o, "<div class=\"docling-meta-field\" data-meta-name=\"description\"><span class=\"docling-meta-field-label\">description:</span> <span class=\"docling-meta-field-value\">");
                esc(o, b->desc.p, b->desc.n);
                ux_buf_puts(o, "</span></div>");
            }
            if (b->cls) {
                size_t k, n = strlen(b->cls);
                ux_buf_puts(o, "<div class=\"docling-meta-field\" data-meta-name=\"classification\"><span class=\"docling-meta-field-label\">classification:</span> <span class=\"docling-meta-field-value\">");
                for (k = 0; k < n; k++) {
                    char ch = b->cls[k] == '_' ? ' ' : b->cls[k];
                    if (!k && ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
                    ux_buf_putc(o, ch);
                }
                ux_buf_puts(o, "</span></div>");
            }
            if (b->rows && b->cols && b->cells) {
                ux_buf_puts(o, "<div class=\"docling-meta-field\" data-meta-name=\"tabular_chart\"><span class=\"docling-meta-field-label\">tabular_chart:</span> <span class=\"docling-meta-field-value\"><table>");
                for (r = 0; r < b->rows; r++) {
                    ux_buf_puts(o, "<tr>");
                    for (c = 0; c < b->cols; c++) {
                        const ux_str *s = &b->cells[r * b->cols + c];
                        const char *tag = r < b->header_rows || c < b->header_cols ? "th" : "td";
                        ux_buf_printf(o, "<%s>", tag);
                        esc(o, s->p, s->n);
                        ux_buf_printf(o, "</%s>", tag);
                    }
                    ux_buf_puts(o, "</tr>");
                }
                ux_buf_puts(o, "</table></span></div>");
            }
            ux_buf_puts(o, "</details>");
        }
        if (o->n == fig + 8) { o->n = fig; if (o->p) o->p[fig] = '\0'; } /* docling: nothing for a picture without caption or meta */
        else ux_buf_puts(o, "</figure>\n");
        return;
    }
    switch (b->kind) {
    case UX_HEADING: {
        int lv = b->level < 1 ? 1 : b->level > 6 ? 6 : b->level;
        ux_buf_printf(o, "<h%d>", lv);
        put_text(o, t, nd);
        ux_buf_printf(o, "</h%d>\n", lv);
        break;
    }
    case UX_LIST_ITEM:
        if (b->marker.n) { /* docling: the original marker as the list style */
            size_t k;
            ux_buf_puts(o, "<li style=\"list-style-type: '");
            for (k = 0; k < b->marker.n; k++) {
                char ch = b->marker.p[k];
                if (ch == '\\' || ch == '\'') { ux_buf_putc(o, '\\'); ux_buf_putc(o, ch); }
                else if (ch == '\n') ux_buf_puts(o, "\\A ");
                else if (ch != '\r') esc(o, &ch, 1);
            }
            ux_buf_puts(o, " ';\">");
        } else {
            ux_buf_puts(o, "<li>");
        }
        put_text(o, t, nd);
        if (nd->n_children > (size_t)nd->has_content_group) {
            ux_buf_putc(o, '\n');
            write_children(o, t, nd);
        }
        ux_buf_puts(o, "</li>\n");
        return;
    case UX_CODE:
    { /* docling: class="language-x" for a known language */
        const char *lang = ux_code_language(b->lang.p, b->lang.n);
        ux_buf_puts(o, "<pre><code");
        if (lang && *lang) {
            ux_buf_puts(o, " class=\"language-");
            for (; *lang; lang++) {
                char ch = (char)tolower((unsigned char)*lang);
                esc(o, &ch, 1);
            }
            ux_buf_putc(o, '"');
        }
        ux_buf_putc(o, '>');
    }
        esc(o, b->text.p, b->text.n);
        ux_buf_puts(o, "</code></pre>\n");
        break;
    case UX_FORMULA: /* docling without MathML */
        if (b->text.n) {
            ux_buf_puts(o, "<pre>");
            esc(o, b->text.p, b->text.n);
            ux_buf_puts(o, "</pre>\n");
        } else {
            ux_buf_puts(o, "<div class=\"formula-not-decoded\">Formula not decoded</div>\n");
        }
        break;
    case UX_QUOTE:
        ux_buf_puts(o, "<blockquote>");
        put_text(o, t, nd);
        ux_buf_puts(o, "</blockquote>\n");
        break;
    default:
        ux_buf_puts(o, "<p>");
        put_text(o, t, nd);
        ux_buf_puts(o, "</p>\n");
        break;
    }
    write_children(o, t, nd); /* doc->tree: what is under a heading or text */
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
