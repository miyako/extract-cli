/* json.c - DoclingDocument JSON (schema 1.12.0 field names) */
#include <stdio.h>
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
    ux_jw_cstr(w, "body");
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
        ux_jw_cstr(w, "BOTTOMLEFT");
        ux_jw_obj_end(w);
        ux_jw_key(w, "charspan");
        ux_jw_arr(w);
        ux_jw_uint(w, 0);
        ux_jw_uint(w, textlen);
        ux_jw_arr_end(w);
        ux_jw_obj_end(w);
    }
    ux_jw_arr_end(w);
}

static void write_text(ux_jw *w, const ux_tree *t, size_t id)
{
    const ux_node *nd = &t->nodes[id];
    const ux_block *b = nd->b;
    ux_jw_obj(w);
    write_common(w, t, id);
    ux_jw_key(w, "label");
    ux_jw_cstr(w, ux_tree_label(nd));
    write_prov(w, b, ux_utf8_count(b->text.p, b->text.n));
    ux_jw_key(w, "orig");
    ux_jw_str(w, b->text.p, b->text.n);
    ux_jw_key(w, "text");
    ux_jw_str(w, b->text.p, b->text.n);
    if (b->kind == UX_HEADING && b->level > 1) {
        ux_jw_key(w, "level");
        ux_jw_int(w, b->level - 1);
    } else if (b->kind == UX_LIST_ITEM) {
        char marker[24];
        if (b->ordered) snprintf(marker, sizeof marker, "%zu.", nd->ordinal);
        else snprintf(marker, sizeof marker, "-");
        ux_jw_key(w, "enumerated");
        ux_jw_bool(w, b->ordered);
        ux_jw_key(w, "marker");
        ux_jw_cstr(w, marker);
    } else if (b->kind == UX_CODE) {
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
        {
            const char *lang = ux_code_language(b->lang.p, b->lang.n);
            ux_jw_cstr(w, lang ? lang : "unknown");
        }
    }
    ux_jw_obj_end(w);
}

static void write_cell(ux_jw *w, const ux_block *b, size_t r, size_t c)
{
    const ux_str *s = &b->cells[r * b->cols + c];
    ux_jw_obj(w);
    ux_jw_key(w, "row_span"); ux_jw_int(w, 1);
    ux_jw_key(w, "col_span"); ux_jw_int(w, 1);
    ux_jw_key(w, "start_row_offset_idx"); ux_jw_uint(w, r);
    ux_jw_key(w, "end_row_offset_idx"); ux_jw_uint(w, r + 1);
    ux_jw_key(w, "start_col_offset_idx"); ux_jw_uint(w, c);
    ux_jw_key(w, "end_col_offset_idx"); ux_jw_uint(w, c + 1);
    ux_jw_key(w, "text"); ux_jw_str(w, s->p, s->n);
    ux_jw_key(w, "column_header"); ux_jw_bool(w, r < b->header_rows);
    ux_jw_key(w, "row_header"); ux_jw_bool(w, 0);
    ux_jw_key(w, "row_section"); ux_jw_bool(w, 0);
    ux_jw_obj_end(w);
}

static void write_table(ux_jw *w, const ux_tree *t, size_t id)
{
    const ux_block *b = t->nodes[id].b;
    size_t r, c;
    ux_jw_obj(w);
    write_common(w, t, id);
    ux_jw_key(w, "label");
    ux_jw_cstr(w, "table");
    write_prov(w, b, 0);
    ux_jw_key(w, "captions");
    ux_jw_arr(w);
    ux_jw_arr_end(w);
    ux_jw_key(w, "references");
    ux_jw_arr(w);
    ux_jw_arr_end(w);
    ux_jw_key(w, "footnotes");
    ux_jw_arr(w);
    ux_jw_arr_end(w);
    ux_jw_key(w, "data");
    ux_jw_obj(w);
    ux_jw_key(w, "table_cells");
    ux_jw_arr(w);
    for (r = 0; r < b->rows; r++)
        for (c = 0; c < b->cols; c++) write_cell(w, b, r, c);
    ux_jw_arr_end(w);
    ux_jw_key(w, "num_rows");
    ux_jw_uint(w, b->rows);
    ux_jw_key(w, "num_cols");
    ux_jw_uint(w, b->cols);
    ux_jw_key(w, "grid");
    ux_jw_arr(w);
    for (r = 0; r < b->rows; r++) {
        ux_jw_arr(w);
        for (c = 0; c < b->cols; c++) write_cell(w, b, r, c);
        ux_jw_arr_end(w);
    }
    ux_jw_arr_end(w);
    ux_jw_obj_end(w);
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
    ux_jw_key(w, "label");
    ux_jw_cstr(w, "picture");
    write_prov(w, b, 0);
    for (k = 0; k < 3; k++) {
        ux_jw_key(w, empty[k]);
        ux_jw_arr(w);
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
    size_t i;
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

    ux_jw_key(&w, "groups");
    ux_jw_arr(&w);
    for (i = 0; i < t.n; i++) {
        if (t.nodes[i].kind != N_GROUP) continue;
        ux_jw_obj(&w);
        write_common(&w, &t, i);
        ux_jw_key(&w, "name");
        ux_jw_cstr(&w, "list");
        ux_jw_key(&w, "label");
        ux_jw_cstr(&w, ux_tree_label(&t.nodes[i]));
        ux_jw_obj_end(&w);
    }
    ux_jw_arr_end(&w);

    ux_jw_key(&w, "texts");
    ux_jw_arr(&w);
    for (i = 0; i < t.n; i++)
        if (t.nodes[i].kind == N_TEXT) write_text(&w, &t, i);
    ux_jw_arr_end(&w);

    ux_jw_key(&w, "pictures");
    ux_jw_arr(&w);
    for (i = 0; i < t.n; i++)
        if (t.nodes[i].kind == N_PICTURE) write_picture(&w, &t, i);
    ux_jw_arr_end(&w);

    ux_jw_key(&w, "tables");
    ux_jw_arr(&w);
    for (i = 0; i < t.n; i++)
        if (t.nodes[i].kind == N_TABLE) write_table(&w, &t, i);
    ux_jw_arr_end(&w);

    ux_jw_key(&w, "key_value_items");
    ux_jw_arr(&w);
    ux_jw_arr_end(&w);
    ux_jw_key(&w, "form_items");
    ux_jw_arr(&w);
    ux_jw_arr_end(&w);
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
    ux_tree_free(&t);
    if (w.overflow) return UX_E_INTERNAL;
    return out->oom ? UX_E_NOMEM : 0;
}
