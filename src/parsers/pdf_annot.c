/* pdf_annot.c - form field widgets and links of a page.
 *
 * Widgets are the annotations (Subtype Widget) of an AcroForm field; a
 * field's type, value and flags may sit on the widget or on any of its
 * Parent fields. Text and choice fields give their value (V); check boxes
 * and radio buttons their appearance state (AS, else V): selected unless
 * it is Off. Push buttons, signatures and hidden widgets are left out.
 * Link annotations with a URI action give the box and the URI. Boxes are
 * moved into the page space of the text (crop box origin, page rotation). */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "extract/utf.h"
#include "pdf_internal.h"

void pdf_text_string(const pdf_obj *s, ux_buf *out)
{
    const uint8_t *p;
    size_t n, i;
    if (!s || s->t != PO_STR) return;
    p = s->u.s.p;
    n = s->u.s.n;
    if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) { /* UTF-16BE */
        for (i = 2; i + 1 < n; i += 2) {
            uint32_t c = (uint32_t)p[i] << 8 | p[i + 1];
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < n) {
                uint32_t d = (uint32_t)p[i + 2] << 8 | p[i + 3];
                if (d >= 0xDC00 && d < 0xE000) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
                    i += 2;
                } else c = 0xFFFD;
            } else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
            ux_utf8_put(out, c);
        }
    } else if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) {
        ux_buf_put(out, (const char *)p + 3, n - 3);
    } else {
        for (i = 0; i < n; i++) {
            uint32_t c = ux_pdf_enc_pdf[p[i]];
            ux_utf8_put(out, c ? c : p[i] < 0x80 ? p[i] : 0xFFFD);
        }
    }
}

/* a field attribute, from the widget or the nearest Parent that has it */
static pdf_obj *inherit(pdf *p, pdf_obj *d, const char *key)
{
    int depth;
    for (depth = 0; d && d->t == PO_DICT && depth < 32; depth++) {
        pdf_obj *v = pdf_dget(p, d, key);
        if (v) return v;
        d = pdf_dget(p, d, "Parent");
    }
    return NULL;
}

static int rect_of(pdf *p, pdf_obj *a, double r[4])
{
    size_t k;
    a = pdf_res(p, a);
    if (!a || a->t != PO_ARR || a->u.a.n != 4) return 0;
    for (k = 0; k < 4; k++)
        if (!pdf_num(pdf_res(p, a->u.a.v[k]), &r[k]) || !isfinite(r[k])) return 0;
    if (r[0] > r[2]) { double t = r[0]; r[0] = r[2]; r[2] = t; }
    if (r[1] > r[3]) { double t = r[1]; r[1] = r[3]; r[3] = t; }
    return 1;
}

/* the page space of pdf_page_runs: crop box origin, then the rotation */
static void to_page(const pdf_pagebox *box, double x, double y, double *X, double *Y)
{
    double w = box->urx - box->llx, h = box->ury - box->lly;
    x -= box->llx;
    y -= box->lly;
    switch (box->rotate) {
    case 90: *X = y; *Y = w - x; break;
    case 180: *X = w - x; *Y = h - y; break;
    case 270: *X = h - y; *Y = x; break;
    default: *X = x; *Y = y; break;
    }
}

static void box_to_page(const pdf_pagebox *box, const double r[4], double o[4])
{
    double ax, ay, bx, by;
    to_page(box, r[0], r[1], &ax, &ay);
    to_page(box, r[2], r[3], &bx, &by);
    o[0] = fmin(ax, bx);
    o[1] = fmin(ay, by);
    o[2] = fmax(ax, bx);
    o[3] = fmax(ay, by);
}

static int add_widget(pdf *p, pdf_obj *a, const pdf_pagebox *box, size_t pageno, pdf_annots *out)
{
    pdf_obj *ft = inherit(p, a, "FT"), *v = inherit(p, a, "V");
    long long ff = pdf_int_or(p, inherit(p, a, "Ff"), 0), fl = pdf_int_or(p, pdf_dget_raw(a, "F"), 0);
    double r[4];
    pdf_widget w;
    if (!ft || fl & 2 || !rect_of(p, pdf_dget_raw(a, "Rect"), r)) return 0; /* hidden, or no box */
    memset(&w, 0, sizeof w);
    w.page = pageno;
    w.key = (size_t)-1;
    {
        double o[4];
        box_to_page(box, r, o);
        w.x0 = o[0];
        w.y0 = o[1];
        w.x1 = o[2];
        w.y1 = o[3];
    }
    if (w.x1 - w.x0 < 1 || w.y1 - w.y0 < 1) return 0;
    if (pdf_is_name(ft, "Tx") || pdf_is_name(ft, "Ch")) {
        w.type = PDF_FIELD_TEXT;
        if (v && v->t == PO_ARR && v->u.a.n) v = pdf_res(p, v->u.a.v[0]); /* a multiple choice: the first */
        w.off = out->text.n;
        pdf_text_string(v, &out->text);
        w.len = out->text.n - w.off;
        w.ooff = w.off;
        w.olen = w.len;
    } else if (pdf_is_name(ft, "Btn")) {
        pdf_obj *as = pdf_dget(p, a, "AS"), *st = as && as->t == PO_NAME ? as : v && v->t == PO_NAME ? v : NULL;
        if (ff & 65536) return 0; /* a push button */
        w.type = PDF_FIELD_CHECK;
        w.on = st && strcmp((const char *)st->u.s.p, "Off") != 0;
        w.off = w.len = 0;
        w.ooff = out->text.n;
        if (st) {
            ux_buf_putc(&out->text, '/');
            ux_buf_put(&out->text, (const char *)st->u.s.p, st->u.s.n);
        }
        w.olen = out->text.n - w.ooff;
    } else {
        return 0; /* a signature */
    }
    if (out->nw == out->capw) {
        size_t nc = out->capw ? out->capw * 2 : 16;
        pdf_widget *nv = (pdf_widget *)realloc(out->w, nc * sizeof *nv);
        if (!nv) return -1;
        out->w = nv;
        out->capw = nc;
    }
    out->w[out->nw++] = w;
    return 0;
}

static int add_link(pdf *p, pdf_obj *a, const pdf_pagebox *box, size_t pageno, pdf_annots *out)
{
    pdf_obj *act = pdf_dget(p, a, "A"), *uri;
    double r[4], o[4];
    pdf_link l;
    if (!act || act->t != PO_DICT || !pdf_is_name(pdf_dget(p, act, "S"), "URI")) return 0;
    uri = pdf_dget(p, act, "URI");
    if (!uri || uri->t != PO_STR || !uri->u.s.n || !rect_of(p, pdf_dget_raw(a, "Rect"), r)) return 0;
    box_to_page(box, r, o);
    l.page = pageno;
    l.x0 = o[0];
    l.y0 = o[1];
    l.x1 = o[2];
    l.y1 = o[3];
    l.off = out->text.n;
    pdf_text_string(uri, &out->text);
    l.len = out->text.n - l.off;
    if (out->nl == out->capl) {
        size_t nc = out->capl ? out->capl * 2 : 16;
        pdf_link *nv = (pdf_link *)realloc(out->l, nc * sizeof *nv);
        if (!nv) return -1;
        out->l = nv;
        out->capl = nc;
    }
    out->l[out->nl++] = l;
    return 0;
}

int pdf_page_annots(pdf *p, pdf_obj *page, const pdf_pagebox *box, size_t pageno, pdf_annots *out)
{
    pdf_obj *annots = pdf_dget(p, page, "Annots");
    size_t i;
    if (!annots || annots->t != PO_ARR) return 0;
    for (i = 0; i < annots->u.a.n && i < 100000; i++) {
        pdf_obj *a = pdf_res(p, annots->u.a.v[i]), *st;
        int rc = 0;
        if (!a || a->t != PO_DICT) continue;
        st = pdf_dget(p, a, "Subtype");
        if (pdf_is_name(st, "Widget")) rc = add_widget(p, a, box, pageno, out);
        else if (pdf_is_name(st, "Link")) rc = add_link(p, a, box, pageno, out);
        if (rc) return UX_E_NOMEM;
    }
    return out->text.oom ? UX_E_NOMEM : 0;
}

void pdf_annots_free(pdf_annots *a)
{
    free(a->w);
    free(a->l);
    ux_buf_free(&a->text);
    memset(a, 0, sizeof *a);
}
