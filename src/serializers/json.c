/* json.c - DoclingDocument JSON (schema 1.12.0 field names) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "extract/jsonw.h"
#include "extract/serializer.h"
#include "tree.h"

#define DL_SCHEMA_VERSION "1.12.0"

static void write_ref_list(ux_jw *w, const ux_tree *t, const size_t *ids, size_t n)
{
    size_t i;
    char ref[48];
    ux_jw_arr(w);
    for (i = 0; i < n; i++) {
        ux_tree_ref(t, ids[i], ref, sizeof ref);
        ux_jw_ref(w, ref);
    }
    ux_jw_arr_end(w);
}

static void write_common(ux_jw *w, const ux_tree *t, size_t id)
{
    const ux_node *nd = &t->nodes[id];
    char ref[48];
    ux_tree_ref(t, id, ref, sizeof ref);
    ux_jw_key(w, "self_ref");
    ux_jw_cstr(w, ref);
    ux_jw_key(w, "parent");
    if (nd->parent < 0) ux_jw_ref(w, "#/body");
    else {
        ux_tree_ref(t, (size_t)nd->parent, ref, sizeof ref);
        ux_jw_ref(w, ref);
    }
    ux_jw_key(w, "children");
    write_ref_list(w, t, nd->children, nd->n_children);
    ux_jw_key(w, "content_layer");
    {
        static const char *const layers[] = {"body", "furniture", "notes", "invisible"};
        ux_jw_cstr(w, layers[nd->layer >= 0 && nd->layer <= UX_LAYER_INVISIBLE ? nd->layer : 0]);
    }
}

/* docling's charspan counts characters (code points) */
static size_t ux_utf8_count(const char *s, size_t n)
{
    size_t k, c = 0;
    for (k = 0; k < n; k++)
        if (((unsigned char)s[k] & 0xC0) != 0x80) c++;
    return c;
}

static void write_num(ux_jw *w, double v)
{
    char tmp[40];
    double r = (double)(long long)(v * 100.0 + (v < 0 ? -0.5 : 0.5)) / 100.0; /* 2 decimals, as docling */
    snprintf(tmp, sizeof tmp, "%.2f", r);
    {
        /* trim trailing zeros but keep one decimal: 72.0, 766.58 */
        size_t n = strlen(tmp);
        while (n > 2 && tmp[n - 1] == '0' && tmp[n - 2] != '.') tmp[--n] = 0;
    }
    ux_jw_raw(w, tmp);
}

static void write_prov(ux_jw *w, const ux_block *b, size_t textlen)
{
    ux_jw_key(w, "prov");
    ux_jw_arr(w);
    if (b->prov.page && b->prov.has_bbox) {
        ux_jw_obj(w);
        ux_jw_key(w, "page_no");
        ux_jw_uint(w, b->prov.page);
        ux_jw_key(w, "bbox");
        ux_jw_obj(w);
        ux_jw_key(w, "l"); write_num(w, b->prov.l);
        ux_jw_key(w, "t"); write_num(w, b->prov.t);
        ux_jw_key(w, "r"); write_num(w, b->prov.r);
        ux_jw_key(w, "b"); write_num(w, b->prov.b);
        ux_jw_key(w, "coord_origin");
        ux_jw_cstr(w, b->prov.topleft ? "TOPLEFT" : "BOTTOMLEFT");
        ux_jw_obj_end(w);
        ux_jw_key(w, "charspan");
        ux_jw_arr(w);
        ux_jw_uint(w, 0);
        /* sheets: only a chart caption has a charspan */
        ux_jw_uint(w, b->prov.topleft == 1 && b->kind != UX_PICTURE ? 0 : textlen);
        ux_jw_arr_end(w);
        ux_jw_obj_end(w);
    }
    ux_jw_arr_end(w);
}

/* docling's comments of an item: the comment texts about it */
static void write_comment_refs(ux_jw *w, const ux_tree *t, size_t id)
{
    const ux_node *nd = &t->nodes[id];
    if (!nd->n_comments) return;
    ux_jw_key(w, "comments");
    write_ref_list(w, t, nd->comments, nd->n_comments);
}

static void write_formatting(ux_jw *w, unsigned fmt, ux_str href)
{
    if (fmt & ~(unsigned)UX_F_CODE) {
        ux_jw_key(w, "formatting");
        ux_jw_obj(w);
        ux_jw_key(w, "bold"); ux_jw_bool(w, (fmt & UX_F_BOLD) != 0);
        ux_jw_key(w, "italic"); ux_jw_bool(w, (fmt & UX_F_ITALIC) != 0);
        ux_jw_key(w, "underline"); ux_jw_bool(w, (fmt & UX_F_UNDERLINE) != 0);
        ux_jw_key(w, "strikethrough"); ux_jw_bool(w, (fmt & UX_F_STRIKE) != 0);
        ux_jw_key(w, "script");
        ux_jw_cstr(w, (fmt & UX_F_SUB) ? "sub" : (fmt & UX_F_SUP) ? "super" : "baseline");
        ux_jw_obj_end(w);
    }
    if (href.n) {
        ux_jw_key(w, "hyperlink");
        ux_jw_str(w, href.p, href.n);
    }
}

static void write_code_fields(ux_jw *w, const ux_str *lang)
{
    const char *l = lang ? ux_code_language(lang->p, lang->n) : NULL;
    ux_jw_key(w, "captions");
    ux_jw_arr(w);
    ux_jw_arr_end(w);
    ux_jw_key(w, "references");
    ux_jw_arr(w);
    ux_jw_arr_end(w);
    ux_jw_key(w, "footnotes");
    ux_jw_arr(w);
    ux_jw_arr_end(w);
    ux_jw_key(w, "code_language");
    ux_jw_cstr(w, l ? l : "unknown");
}

static void write_text(ux_jw *w, const ux_tree *t, size_t id)
{
    const ux_node *nd = &t->nodes[id];
    const ux_block *b = nd->b;
    ux_str text = ux_node_text(nd);
    ux_jw_obj(w);
    write_common(w, t, id);
    ux_jw_key(w, "label");
    ux_jw_cstr(w, ux_tree_label(nd));
    if (nd->span) { /* runs have no provenance of their own */
        ux_jw_key(w, "prov");
        ux_jw_arr(w);
        ux_jw_arr_end(w);
    } else {
        write_prov(w, b, ux_utf8_count(text.p, text.n));
    }
    write_comment_refs(w, t, id);
    ux_jw_key(w, "orig");
    if (!nd->span && !nd->has_content_group && b->orig.p) ux_jw_str(w, b->orig.p, b->orig.n);
    else ux_jw_str(w, text.p, text.n);
    ux_jw_key(w, "text");
    ux_jw_str(w, text.p, text.n);
    write_formatting(w, ux_node_fmt(nd), ux_node_href(nd));
    if (nd->span) {
        if (nd->span->fmt & UX_F_CODE) write_code_fields(w, NULL);
    } else if (b->kind == UX_HEADING && b->level > 1) {
        ux_jw_key(w, "level");
        ux_jw_int(w, b->level - 1);
    } else if (b->kind == UX_LIST_ITEM) {
        char marker[24];
        if (b->ordered) snprintf(marker, sizeof marker, "%zu.", nd->ordinal);
        else snprintf(marker, sizeof marker, "-");
        ux_jw_key(w, "enumerated");
        ux_jw_bool(w, b->ordered);
        ux_jw_key(w, "marker");
        if (b->marker.p) ux_jw_str(w, b->marker.p, b->marker.n);
        else ux_jw_cstr(w, marker);
    } else if (b->kind == UX_CODE) {
        write_code_fields(w, &b->lang);
    } else if (b->kind == UX_PARAGRAPH && b->level == 7 && b->ordered) {
        ux_jw_key(w, "kind");
        ux_jw_cstr(w, "fillable");
    }
    ux_jw_obj_end(w);
}

/* docling's field_regions and field_items (written only when there are any) */
static int write_fields(ux_jw *w, const ux_tree *t, int field, size_t count)
{
    size_t j, i, *ord;
    if (!count) return 0;
    ord = (size_t *)malloc(count * sizeof *ord);
    if (!ord) return -1;
    for (i = 0; i < t->n; i++)
        if (t->nodes[i].kind == N_GROUP && t->nodes[i].field == field && t->nodes[i].idx < count) ord[t->nodes[i].idx] = i;
    ux_jw_key(w, field == 1 ? "field_regions" : "field_items");
    ux_jw_arr(w);
    for (j = 0; j < count; j++) {
        i = ord[j];
        ux_jw_obj(w);
        write_common(w, t, i);
        ux_jw_key(w, "label");
        ux_jw_cstr(w, field == 1 ? "field_region" : "field_item");
        write_prov(w, t->nodes[i].section, 0);
        ux_jw_obj_end(w);
    }
    ux_jw_arr_end(w);
    free(ord);
    return 0;
}

/* A slot of the table. A merged rich cell is one cell spanning its slots:
 * table_cells lists it once (in_grid 0 skips the other slots), the grid
 * repeats it. */
static void write_cell(ux_jw *w, const ux_tree *t, size_t id, size_t r, size_t c, int in_grid)
{
    const ux_block *b = t->nodes[id].b;
    const ux_str *s;
    long g = ux_tree_cell_group(t, id, r, c);
    size_t r0, c0, rs, cs;
    int empty_slot;
    if (!ux_table_cell(t, id, r, c, &r0, &c0, &rs, &cs) && !in_grid) return;
    r = r0;
    c = c0;
    s = &b->cells[r * b->cols + c];
    /* docling-core's grid fills a slot without a cell with an empty one */
    empty_slot = (b->sparse && g < 0 && !s->n) || (b->absent && b->absent[r * b->cols + c]);
    if (empty_slot && !in_grid) return;
    ux_jw_obj(w);
    ux_jw_key(w, "row_span"); ux_jw_uint(w, rs);
    ux_jw_key(w, "col_span"); ux_jw_uint(w, cs);
    ux_jw_key(w, "start_row_offset_idx"); ux_jw_uint(w, r);
    ux_jw_key(w, "end_row_offset_idx"); ux_jw_uint(w, r + rs);
    ux_jw_key(w, "start_col_offset_idx"); ux_jw_uint(w, c);
    ux_jw_key(w, "end_col_offset_idx"); ux_jw_uint(w, c + cs);
    ux_jw_key(w, "text"); ux_jw_str(w, s->p, s->n);
    if (b->cell_flags) {
        unsigned f = empty_slot ? 0 : b->cell_flags[r * b->cols + c];
        ux_jw_key(w, "column_header"); ux_jw_bool(w, (f & UX_CELL_COL_HEADER) != 0);
        ux_jw_key(w, "row_header"); ux_jw_bool(w, (f & UX_CELL_ROW_HEADER) != 0);
        ux_jw_key(w, "row_section"); ux_jw_bool(w, (f & UX_CELL_ROW_SECTION) != 0);
    } else {
        ux_jw_key(w, "column_header"); ux_jw_bool(w, !empty_slot && r < b->header_rows);
        ux_jw_key(w, "row_header"); ux_jw_bool(w, !empty_slot && r >= b->header_rows && c < b->header_cols);
        ux_jw_key(w, "row_section"); ux_jw_bool(w, 0);
    }
    if (g >= 0 && !in_grid) { /* docling's RichTableCell: the cell's items are in a group (the grid keeps a plain cell) */
        char ref[48];
        ux_jw_key(w, "fillable"); ux_jw_bool(w, 0);
        ux_tree_ref(t, (size_t)g, ref, sizeof ref);
        ux_jw_key(w, "ref");
        ux_jw_ref(w, ref);
    }
    ux_jw_obj_end(w);
}

static void write_table_data(ux_jw *w, const ux_tree *t, size_t id);

static void write_table(ux_jw *w, const ux_tree *t, size_t id)
{
    const ux_block *b = t->nodes[id].b;
    ux_jw_obj(w);
    write_common(w, t, id);
    ux_jw_key(w, "label");
    ux_jw_cstr(w, "table");
    write_prov(w, b, 0);
    write_comment_refs(w, t, id);
    ux_jw_key(w, "captions");
    ux_jw_arr(w);
    if (t->nodes[id].cap_node) {
        char ref[48];
        ux_tree_ref(t, t->nodes[id].cap_node - 1, ref, sizeof ref);
        ux_jw_ref(w, ref);
    }
    ux_jw_arr_end(w);
    ux_jw_key(w, "references");
    ux_jw_arr(w);
    ux_jw_arr_end(w);
    ux_jw_key(w, "footnotes");
    ux_jw_arr(w);
    ux_jw_arr_end(w);
    ux_jw_key(w, "data");
    write_table_data(w, t, id);
    ux_jw_obj_end(w);
}

static void write_table_data(ux_jw *w, const ux_tree *t, size_t id)
{
    const ux_block *b = t->nodes[id].b;
    size_t r, c;
    ux_jw_obj(w);
    ux_jw_key(w, "table_cells");
    ux_jw_arr(w);
    for (r = 0; r < b->rows; r++)
        for (c = 0; c < b->cols; c++) write_cell(w, t, id, r, c, 0);
    ux_jw_arr_end(w);
    ux_jw_key(w, "num_rows");
    ux_jw_uint(w, b->rows);
    ux_jw_key(w, "num_cols");
    ux_jw_uint(w, b->cols);
    ux_jw_key(w, "orientation");
    ux_jw_cstr(w, "rot_0");
    ux_jw_key(w, "grid");
    ux_jw_arr(w);
    for (r = 0; r < b->rows; r++) {
        ux_jw_arr(w);
        for (c = 0; c < b->cols; c++) write_cell(w, t, id, r, c, 1);
        ux_jw_arr_end(w);
    }
    ux_jw_arr_end(w);
    ux_jw_obj_end(w);
}

static void write_root(ux_jw *w, const char *name, const ux_tree *t, int body)
{
    ux_jw_obj(w);
    ux_jw_key(w, "self_ref");
    ux_jw_cstr(w, body ? "#/body" : "#/furniture");
    ux_jw_key(w, "children");
    if (body) write_ref_list(w, t, t->body, t->n_body);
    else {
        ux_jw_arr(w);
        ux_jw_arr_end(w);
    }
    ux_jw_key(w, "content_layer");
    ux_jw_cstr(w, body ? "body" : "furniture");
    ux_jw_key(w, "name");
    ux_jw_cstr(w, name);
    ux_jw_key(w, "label");
    ux_jw_cstr(w, "unspecified");
    ux_jw_obj_end(w);
}

static void write_picture(ux_jw *w, const ux_tree *t, size_t id)
{
    const ux_block *b = t->nodes[id].b;
    static const char *const empty[] = {"captions", "references", "footnotes", "annotations"};
    int k;
    ux_jw_obj(w);
    write_common(w, t, id);
    if (b->desc.n || b->cls || (b->rows && b->cols && b->cells)) {
        ux_jw_key(w, "meta");
        ux_jw_obj(w);
        if (b->desc.n) {
            ux_jw_key(w, "description");
            ux_jw_obj(w);
            ux_jw_key(w, "text");
            ux_jw_str(w, b->desc.p, b->desc.n);
            ux_jw_obj_end(w);
        }
        if (b->cls) {
            ux_jw_key(w, "classification");
            ux_jw_obj(w);
            ux_jw_key(w, "predictions");
            ux_jw_arr(w);
            ux_jw_obj(w);
            ux_jw_key(w, "class_name");
            ux_jw_cstr(w, b->cls);
            ux_jw_obj_end(w);
            ux_jw_arr_end(w);
            ux_jw_obj_end(w);
        }
        if (b->rows && b->cols && b->cells) {
            ux_jw_key(w, "tabular_chart");
            ux_jw_obj(w);
            ux_jw_key(w, "chart_data");
            write_table_data(w, t, id);
            ux_jw_obj_end(w);
        }
        ux_jw_obj_end(w);
    }
    ux_jw_key(w, "label");
    ux_jw_cstr(w, "picture");
    write_prov(w, b, 0);
    write_comment_refs(w, t, id);
    for (k = 0; k < 3; k++) {
        ux_jw_key(w, empty[k]);
        ux_jw_arr(w);
        if (k == 0 && ux_node_caption(t, &t->nodes[id])) { /* the caption */
            char ref[48];
            ux_tree_ref(t, (size_t)(ux_node_caption(t, &t->nodes[id]) - t->nodes), ref, sizeof ref);
            ux_jw_obj(w);
            ux_jw_key(w, "$ref");
            ux_jw_cstr(w, ref);
            ux_jw_obj_end(w);
        }
        ux_jw_arr_end(w);
    }
    ux_jw_key(w, "image");
    ux_jw_null(w);
    ux_jw_key(w, empty[3]);
    ux_jw_arr(w);
    ux_jw_arr_end(w);
    ux_jw_obj_end(w);
}

int ux_ser_json(const ux_doc *d, const ux_ser_opts *o, ux_buf *out)
{
    ux_tree t;
    ux_jw w;
    size_t i, j, *ord[4];
    if (ux_tree_build(d, &t)) { ux_tree_free(&t); return UX_E_NOMEM; }
    ux_jw_init(&w, out, o->json_indent);

    ux_jw_obj(&w);
    ux_jw_key(&w, "schema_name");
    ux_jw_cstr(&w, "DoclingDocument");
    ux_jw_key(&w, "version");
    ux_jw_cstr(&w, DL_SCHEMA_VERSION);
    ux_jw_key(&w, "name");
    ux_jw_cstr(&w, o->name ? o->name : "document");
    ux_jw_key(&w, "origin");
    ux_jw_obj(&w);
    ux_jw_key(&w, "mimetype");
    ux_jw_cstr(&w, d->mimetype ? d->mimetype : "application/octet-stream");
    ux_jw_key(&w, "binary_hash");
    ux_jw_uint(&w, o->binary_hash);
    ux_jw_key(&w, "filename");
    ux_jw_cstr(&w, o->filename ? o->filename : "");
    ux_jw_obj_end(&w);
    ux_jw_key(&w, "furniture");
    write_root(&w, "_root_", &t, 0);
    ux_jw_key(&w, "body");
    write_root(&w, "_root_", &t, 1);

    /* each array in the order of its indices (a docx rich cell's group comes after its items) */
    {
        size_t k, cnt[4] = {0, 0, 0, 0};
        for (k = 0; k < 4; k++) ord[k] = NULL;
        ord[0] = (size_t *)malloc((t.n_groups + 1) * sizeof(size_t));
        ord[1] = (size_t *)malloc((t.n_texts + 1) * sizeof(size_t));
        ord[2] = (size_t *)malloc((t.n_pictures + 1) * sizeof(size_t));
        ord[3] = (size_t *)malloc((t.n_tables + 1) * sizeof(size_t));
        if (!ord[0] || !ord[1] || !ord[2] || !ord[3]) {
            for (k = 0; k < 4; k++) free(ord[k]);
            ux_tree_free(&t);
            return UX_E_NOMEM;
        }
        for (i = 0; i < t.n; i++) {
            int kk;
            if (t.nodes[i].field) continue; /* arrays of their own */
            kk = t.nodes[i].kind == N_GROUP ? 0 : t.nodes[i].kind == N_TEXT ? 1 : t.nodes[i].kind == N_PICTURE ? 2 : 3;
            size_t lim = kk == 0 ? t.n_groups : kk == 1 ? t.n_texts : kk == 2 ? t.n_pictures : t.n_tables;
            if (t.nodes[i].idx < lim) ord[kk][t.nodes[i].idx] = i;
            cnt[kk]++;
        }
        (void)cnt;
    }
    ux_jw_key(&w, "groups");
    ux_jw_arr(&w);
    for (j = 0; j < t.n_groups; j++) {
        i = ord[0][j];
        ux_jw_obj(&w);
        write_common(&w, &t, i);
        ux_jw_key(&w, "name");
        if (t.nodes[i].section) {
            ux_jw_str(&w, t.nodes[i].section->text.p, t.nodes[i].section->text.n);
        } else if (t.nodes[i].rich_cell && t.nodes[i].parent >= 0 && t.nodes[t.nodes[i].parent].b &&
                   t.nodes[t.nodes[i].parent].b->rich_names &&
                   t.nodes[t.nodes[i].parent].b->rich_names[t.nodes[i].cell_r * t.nodes[t.nodes[i].parent].b->cols + t.nodes[i].cell_c].p) {
            const ux_block *tb = t.nodes[t.nodes[i].parent].b;
            const ux_str *nm = &tb->rich_names[t.nodes[i].cell_r * tb->cols + t.nodes[i].cell_c];
            ux_jw_str(&w, nm->p, nm->n);
        } else if (t.nodes[i].rich_cell) { /* docling: rich_cell_group_<tables so far>_<col>_<row> */
            char name[96];
            snprintf(name, sizeof name, "rich_cell_group_%zu_%zu_%zu", t.nodes[i].cell_tables,
                     t.nodes[i].cell_c, t.nodes[i].cell_r);
            ux_jw_cstr(&w, name);
        } else {
            ux_jw_cstr(&w, t.nodes[i].inline_group ? "group" : "list");
        }
        ux_jw_key(&w, "label");
        ux_jw_cstr(&w, ux_tree_label(&t.nodes[i]));
        ux_jw_obj_end(&w);
    }
    ux_jw_arr_end(&w);

    ux_jw_key(&w, "texts");
    ux_jw_arr(&w);
    for (j = 0; j < t.n_texts; j++) write_text(&w, &t, ord[1][j]);
    ux_jw_arr_end(&w);

    ux_jw_key(&w, "pictures");
    ux_jw_arr(&w);
    for (j = 0; j < t.n_pictures; j++) write_picture(&w, &t, ord[2][j]);
    ux_jw_arr_end(&w);

    ux_jw_key(&w, "tables");
    ux_jw_arr(&w);
    for (j = 0; j < t.n_tables; j++) write_table(&w, &t, ord[3][j]);
    ux_jw_arr_end(&w);

    ux_jw_key(&w, "key_value_items");
    ux_jw_arr(&w);
    ux_jw_arr_end(&w);
    ux_jw_key(&w, "form_items");
    ux_jw_arr(&w);
    ux_jw_arr_end(&w);
    if (write_fields(&w, &t, 1, t.n_fregions) || write_fields(&w, &t, 2, t.n_fitems)) out->oom = 1;
    ux_jw_key(&w, "pages");
    ux_jw_obj(&w);
    for (i = 1; i <= d->n_pages; i++) {
        char key[24];
        snprintf(key, sizeof key, "%zu", i);
        ux_jw_key(&w, key);
        ux_jw_obj(&w);
        ux_jw_key(&w, "size");
        ux_jw_obj(&w);
        ux_jw_key(&w, "width");
        if (d->page_w) write_num(&w, d->page_w[i - 1]); else ux_jw_int(&w, 0);
        ux_jw_key(&w, "height");
        if (d->page_h) write_num(&w, d->page_h[i - 1]); else ux_jw_int(&w, 0);
        ux_jw_obj_end(&w);
        ux_jw_key(&w, "page_no");
        ux_jw_uint(&w, i);
        ux_jw_obj_end(&w);
    }
    ux_jw_obj_end(&w);
    ux_jw_obj_end(&w);
    ux_buf_putc(out, '\n');
    for (j = 0; j < 4; j++) free(ord[j]);
    ux_tree_free(&t);
    if (w.overflow) return UX_E_INTERNAL;
    return out->oom ? UX_E_NOMEM : 0;
}
