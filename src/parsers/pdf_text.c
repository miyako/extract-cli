/* pdf_text.c - content-stream interpreter: graphics and text state, text
 * showing operators, form XObjects; produces positioned text runs, the
 * boxes of images and the straight horizontal and vertical lines painted
 * (stroked segments and thin filled rectangles: table rules). Curves,
 * colours other than white, and shading are ignored. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "pdf_internal.h"

#define GS_MAX      64
#define OPERANDS    32
#define FORM_DEPTH  12

/* EXTRACT_PDF_DEBUG=runs prints every run (development aid) */
#include <stdio.h>

typedef struct {
    double a, b, c, d, e, f;
} mat;

static mat mul(mat m, mat n) /* m then n */
{
    mat r;
    r.a = m.a * n.a + m.b * n.c;
    r.b = m.a * n.b + m.b * n.d;
    r.c = m.c * n.a + m.d * n.c;
    r.d = m.c * n.b + m.d * n.d;
    r.e = m.e * n.a + m.f * n.c + n.e;
    r.f = m.e * n.b + m.f * n.d + n.f;
    return r;
}

static const mat IDENT = {1, 0, 0, 1, 0, 0};

typedef struct {
    mat       ctm;
    pdf_font *font;
    double    size, tc, tw, th, tl, rise;
    int       mode;
    double    lw;                   /* line width (user space) */
    int       fill_white, stroke_white, fill_chroma;
} gstate;

#define PATH_MAX_PTS 4096

typedef struct {
    double x, y;
    int    move;                    /* starts a subpath */
} ppt;

typedef struct {
    pdf         *p;
    pdf_runs    *out;
    ux_doc      *doc;
    size_t       pageno;
    pdf_pagebox  box;
    double       pw, ph;      /* display page size */
    gstate       gs[GS_MAX];
    int          ngs;
    mat          tm, tlm;
    int          artifact;    /* depth inside /Artifact marked content */
    int          mc_depth;
    int          artifact_at[GS_MAX];
    int          seq;
    int          pending_space;
    pdf_obj     *forms[FORM_DEPTH];
    int          nforms;
    int          cur_form;    /* invocation id runs are tagged with */
    size_t       ops;         /* operator budget against pathological streams */
    int          warned;
    ppt          path[PATH_MAX_PTS]; /* the current path, in page space */
    int          npath, curved;
} interp;

static void add_rule(interp *in, double x0, double y0, double x1, double y1)
{
    pdf_runs *o = in->out;
    double t;
    if (x0 > x1) t = x0, x0 = x1, x1 = t;
    if (y0 > y1) t = y0, y0 = y1, y1 = t;
    if (x1 < 0 || y1 < 0 || x0 > in->pw || y0 > in->ph) return;
    if (o->nrule >= 200000) return;
    if (o->nrule == o->caprule) {
        size_t nc = o->caprule ? o->caprule * 2 : 64;
        double(*nv)[4] = (double(*)[4])realloc(o->rule, nc * sizeof *nv);
        if (!nv) return;
        o->rule = nv;
        o->caprule = nc;
    }
    o->rule[o->nrule][0] = x0;
    o->rule[o->nrule][1] = y0;
    o->rule[o->nrule][2] = x1;
    o->rule[o->nrule][3] = y1;
    o->nrule++;
}

static void path_add(interp *in, double ux, double uy, int move)
{
    mat m = in->gs[in->ngs].ctm;
    if (in->npath >= PATH_MAX_PTS) return;
    in->path[in->npath].x = ux * m.a + uy * m.c + m.e;
    in->path[in->npath].y = ux * m.b + uy * m.d + m.f;
    in->path[in->npath].move = move;
    in->npath++;
}

/* paint the current path: straight axis-aligned strokes, and filled
 * rectangles thin enough to be rules, become rules */
static void paint(interp *in, int stroke, int fill)
{
    gstate *g = &in->gs[in->ngs];
    int i = 0;
    double sc = sqrt(fabs(g->ctm.a * g->ctm.d - g->ctm.b * g->ctm.c)), lw = g->lw * sc;
    if (in->artifact) stroke = fill = 0;
    if (g->stroke_white) stroke = 0;
    if (g->fill_white) fill = 0;
    while (i < in->npath) {
        int j = i + 1, k;
        double x0 = in->path[i].x, y0 = in->path[i].y, x1 = x0, y1 = y0;
        while (j < in->npath && !in->path[j].move) j++;
        for (k = i; k < j; k++) {
            if (in->path[k].x < x0) x0 = in->path[k].x;
            if (in->path[k].x > x1) x1 = in->path[k].x;
            if (in->path[k].y < y0) y0 = in->path[k].y;
            if (in->path[k].y > y1) y1 = in->path[k].y;
        }
        if (stroke && lw < 6) {
            for (k = i + 1; k < j; k++) {
                double ax = in->path[k - 1].x, ay = in->path[k - 1].y, bx = in->path[k].x, by = in->path[k].y;
                if (fabs(ay - by) < 0.5 && fabs(ax - bx) >= 2) add_rule(in, ax, ay, bx, ay);
                else if (fabs(ax - bx) < 0.5 && fabs(ay - by) >= 2) add_rule(in, ax, ay, ax, by);
            }
        }
        if (fill && !in->curved && j - i >= 3) { /* a thin box: a rule along its middle */
            double w = x1 - x0, h = y1 - y0;
            if (h <= 2.5 && w >= 2) add_rule(in, x0, (y0 + y1) / 2, x1, (y0 + y1) / 2);
            else if (w <= 2.5 && h >= 2) add_rule(in, (x0 + x1) / 2, y0, (x0 + x1) / 2, y1);
            else if (!g->fill_chroma && h <= 60 && w >= 20 && j - i <= 5) { /* a shaded cell or row: its edges */
                add_rule(in, x0, y0, x1, y0);
                add_rule(in, x0, y1, x1, y1);
                add_rule(in, x0, y0, x0, y1);
                add_rule(in, x1, y0, x1, y1);
            }
        }
        i = j;
    }
    in->npath = 0;
    in->curved = 0;
}

static int is_white(int n, const double *v)
{
    if (n == 1) return v[0] >= 0.99;
    if (n == 3) return v[0] >= 0.99 && v[1] >= 0.99 && v[2] >= 0.99;
    if (n == 4) return v[0] <= 0.01 && v[1] <= 0.01 && v[2] <= 0.01 && v[3] <= 0.01;
    return 0;
}

/* a colour that is not a shade of grey */
static int is_chroma(int n, const double *v)
{
    if (n == 3) return fabs(v[0] - v[1]) > 0.06 || fabs(v[1] - v[2]) > 0.06;
    if (n == 4) return fabs(v[0] - v[1]) > 0.06 || fabs(v[1] - v[2]) > 0.06;
    return 0;
}

static int add_run(interp *in, pdf_run *r)
{
    pdf_runs *o = in->out;
    if (o->n == o->cap) {
        size_t nc = o->cap ? o->cap * 2 : 1024;
        pdf_run *nv = (pdf_run *)realloc(o->v, nc * sizeof *nv);
        if (!nv) return -1;
        o->v = nv;
        o->cap = nc;
    }
    o->v[o->n++] = *r;
    return 0;
}

static void add_image(interp *in, mat m)
{
    pdf_runs *o = in->out;
    double xs[4], ys[4], x0, y0, x1, y1;
    int k;
    xs[0] = m.e, ys[0] = m.f;
    xs[1] = m.a + m.e, ys[1] = m.b + m.f;
    xs[2] = m.c + m.e, ys[2] = m.d + m.f;
    xs[3] = m.a + m.c + m.e, ys[3] = m.b + m.d + m.f;
    x0 = x1 = xs[0];
    y0 = y1 = ys[0];
    for (k = 1; k < 4; k++) {
        if (xs[k] < x0) x0 = xs[k];
        if (xs[k] > x1) x1 = xs[k];
        if (ys[k] < y0) y0 = ys[k];
        if (ys[k] > y1) y1 = ys[k];
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > in->pw) x1 = in->pw;
    if (y1 > in->ph) y1 = in->ph;
    if (x1 - x0 < 1 || y1 - y0 < 1) return;
    if (o->nimg == o->capimg) {
        size_t nc = o->capimg ? o->capimg * 2 : 16;
        double(*nv)[4] = (double(*)[4])realloc(o->img, nc * sizeof *nv);
        if (!nv) return;
        o->img = nv;
        o->capimg = nc;
    }
    o->img[o->nimg][0] = x0;
    o->img[o->nimg][1] = y0;
    o->img[o->nimg][2] = x1;
    o->img[o->nimg][3] = y1;
    o->nimg++;
}

/* Show one string with the current text state. */
static void show(interp *in, const pdf_obj *s)
{
    gstate *g = &in->gs[in->ngs];
    const uint8_t *b = s->u.s.p;
    size_t n = s->u.s.n, k = 0;
    pdf_font *f = g->font;
    if (!f) {
        f = pdf_font_load(in->p, NULL);
        g->font = f;
        if (!f) return;
    }
    while (k < n) {
        uint32_t code;
        size_t used = pdf_font_code(f, b + k, n - k, &code), before;
        double w0 = pdf_font_width(f, code), adv;
        mat trm, sm;
        pdf_run r;
        int is_space = (used == 1 && code == 32);
        k += used;
        sm.a = g->size * g->th;
        sm.b = 0;
        sm.c = 0;
        sm.d = g->size;
        sm.e = 0;
        sm.f = g->rise;
        trm = mul(mul(sm, in->tm), g->ctm);
        before = in->out->text.n;
        pdf_font_text(f, code, &in->out->text);
        /* Type 3 glyph widths are in glyph space already scaled by fm */
        if (f->vertical) adv = -(g->size * 1.0 + g->tc + (is_space ? g->tw : 0));
        else adv = (w0 * g->size + g->tc + (is_space ? g->tw : 0)) * g->th;
        if (in->out->text.n > before && !in->artifact) {
            double asc = f->ascent * (f->type3 ? f->fm[3] : 0.001), desc = f->descent * (f->type3 ? f->fm[3] : 0.001);
            double gw = f->vertical ? 1.0 : w0, xs[4], ys[4], ux, uy, len;
            int c, only_space = 1;
            size_t q;
            if (asc <= 0 || asc > 2) asc = 0.75;
            if (desc >= 0 || desc < -1) desc = -0.25;
            for (q = before; q < in->out->text.n; q++)
                if (in->out->text.p[q] != ' ') only_space = 0;
            if (only_space) {
                in->out->text.n = before;
                in->pending_space = 1;
            } else {
                /* corners in glyph space: (0,desc) (gw,desc) (0,asc) (gw,asc) */
                double gx[4] = {0, gw, 0, gw}, gy[4] = {desc, desc, asc, asc};
                for (c = 0; c < 4; c++) {
                    double x = gx[c], y = gy[c];
                    xs[c] = x * trm.a + y * trm.c + trm.e;
                    ys[c] = x * trm.b + y * trm.d + trm.f;
                }
                memset(&r, 0, sizeof r);
                r.x0 = r.x1 = xs[0];
                r.y0 = r.y1 = ys[0];
                for (c = 1; c < 4; c++) {
                    if (xs[c] < r.x0) r.x0 = xs[c];
                    if (xs[c] > r.x1) r.x1 = xs[c];
                    if (ys[c] < r.y0) r.y0 = ys[c];
                    if (ys[c] > r.y1) r.y1 = ys[c];
                }
                ux = trm.a;
                uy = trm.b;
                len = sqrt(ux * ux + uy * uy);
                if (len > 0) {
                    ux /= len;
                    uy /= len;
                } else {
                    ux = 1;
                    uy = 0;
                }
                if (f->vertical) { /* writing goes down the page */
                    ux = 0;
                    uy = -1;
                }
                r.dir_x = ux;
                r.dir_y = uy;
                r.size = sqrt(trm.c * trm.c + trm.d * trm.d);
                if (r.size <= 0) r.size = len;
                r.base = (ux > 0.9 || ux < -0.9) ? trm.f : trm.e;
                r.off = before;
                r.n = in->out->text.n - before;
                r.bold = f->bold || g->mode == 2; /* fill+stroke: fake bold */
                r.italic = f->italic;
                r.mono = f->mono;
                r.sp = in->pending_space;
                r.form = in->cur_form;
                r.seq = in->seq++;
                in->pending_space = 0;
                {
                    double cx = (r.x0 + r.x1) / 2, cy = (r.y0 + r.y1) / 2;
                    int inside = cx >= -1 && cy >= -1 && cx <= in->pw + 1 && cy <= in->ph + 1;
                    if (!inside || r.size < 0.5) {
                        in->out->text.n = before;
                        in->out->dropped++;
                    } else {
                        /* merge with the previous run when it simply continues */
                        pdf_run *pr = in->out->n ? &in->out->v[in->out->n - 1] : NULL;
                        if (pr && !r.sp && pr->off + pr->n == r.off && pr->dir_x == r.dir_x && pr->dir_y == r.dir_y &&
                            fabs(pr->size - r.size) < 0.01 * r.size && pr->bold == r.bold && pr->italic == r.italic && pr->form == r.form &&
                            fabs(pr->base - r.base) < 0.05 * r.size && ux > 0.99 &&
                            fabs(r.x0 - pr->x1) < 0.12 * r.size) {
                            pr->n += r.n;
                            if (r.x1 > pr->x1) pr->x1 = r.x1;
                            if (r.y0 < pr->y0) pr->y0 = r.y0;
                            if (r.y1 > pr->y1) pr->y1 = r.y1;
                        } else if (add_run(in, &r)) {
                            in->out->text.n = before;
                        }
                    }
                }
            }
        } else if (in->artifact) {
            in->out->text.n = before;
        } else if (is_space) {
            in->pending_space = 1;
        }
        /* advance the text matrix */
        if (f->vertical) {
            mat t = {1, 0, 0, 1, 0, 0};
            t.f = adv;
            in->tm = mul(t, in->tm);
        } else {
            mat t = {1, 0, 0, 1, 0, 0};
            t.e = adv;
            in->tm = mul(t, in->tm);
        }
    }
}

static void tj_array(interp *in, const pdf_obj *a)
{
    gstate *g = &in->gs[in->ngs];
    size_t i;
    for (i = 0; i < a->u.a.n; i++) {
        const pdf_obj *e = a->u.a.v[i];
        double v;
        if (e->t == PO_STR) show(in, e);
        else if (pdf_num(e, &v)) {
            mat t = {1, 0, 0, 1, 0, 0};
            double adv = -v / 1000.0 * g->size;
            if (g->font && g->font->vertical) t.f = adv;
            else t.e = adv * g->th;
            in->tm = mul(t, in->tm);
        }
    }
}

static pdf_obj *resource(pdf *p, pdf_obj *res, const char *cat, const pdf_obj *name)
{
    pdf_obj *d;
    if (!name || name->t != PO_NAME) return NULL;
    d = pdf_dget(p, res, cat);
    return pdf_dget(p, d, (const char *)name->u.s.p);
}

static int run_stream(interp *in, const uint8_t *s, size_t n, pdf_obj *res);

static void do_xobject(interp *in, pdf_obj *res, const pdf_obj *name)
{
    pdf_obj *x = resource(in->p, res, "XObject", name), *st;
    gstate *g = &in->gs[in->ngs];
    int k;
    if (!x || x->t != PO_STREAM) return;
    st = pdf_dget(in->p, x, "Subtype");
    if (pdf_is_name(st, "Image")) {
        if (!in->artifact) add_image(in, g->ctm);
        return;
    }
    if (!pdf_is_name(st, "Form")) return;
    if (in->nforms >= FORM_DEPTH) return;
    for (k = 0; k < in->nforms; k++)
        if (in->forms[k] == x) return; /* recursion */
    {
        pdf_obj *m = pdf_dget(in->p, x, "Matrix"), *fres = pdf_dget(in->p, x, "Resources");
        ux_buf b;
        mat fm = IDENT, save_tm = in->tm, save_tlm = in->tlm;
        if (m && m->t == PO_ARR && m->u.a.n == 6) {
            fm.a = pdf_num_or(in->p, m->u.a.v[0], 1);
            fm.b = pdf_num_or(in->p, m->u.a.v[1], 0);
            fm.c = pdf_num_or(in->p, m->u.a.v[2], 0);
            fm.d = pdf_num_or(in->p, m->u.a.v[3], 1);
            fm.e = pdf_num_or(in->p, m->u.a.v[4], 0);
            fm.f = pdf_num_or(in->p, m->u.a.v[5], 0);
        }
        if (in->ngs + 1 >= GS_MAX) return;
        {
            /* a form drawn much smaller than its own size is a thumbnail of
             * another page or a figure: a picture, not text to read */
            mat c = mul(fm, g->ctm), base = in->gs[0].ctm;
            double sc = sqrt(fabs(c.a * c.d - c.b * c.c)), sb = sqrt(fabs(base.a * base.d - base.b * base.c));
            pdf_obj *bb = pdf_dget(in->p, x, "BBox");
            if (sb > 0 && sc / sb < 0.45 && bb && bb->t == PO_ARR && bb->u.a.n == 4) {
                double bx0 = pdf_num_or(in->p, bb->u.a.v[0], 0), by0 = pdf_num_or(in->p, bb->u.a.v[1], 0);
                double bx1 = pdf_num_or(in->p, bb->u.a.v[2], 0), by1 = pdf_num_or(in->p, bb->u.a.v[3], 0);
                mat box = {bx1 - bx0, 0, 0, by1 - by0, bx0, by0};
                if (!in->artifact) add_image(in, mul(box, c));
                return;
            }
        }
        in->gs[in->ngs + 1] = in->gs[in->ngs];
        in->ngs++;
        in->gs[in->ngs].ctm = mul(fm, in->gs[in->ngs].ctm);
        in->forms[in->nforms++] = x;
        {
            /* remember where the form lands so its text can be judged later */
            pdf_runs *o = in->out;
            pdf_obj *bb = pdf_dget(in->p, x, "BBox");
            int save_form = in->cur_form;
            if (o->nform == o->capform) {
                size_t nc = o->capform ? o->capform * 2 : 8;
                double(*nv)[4] = (double(*)[4])realloc(o->form, nc * sizeof *nv);
                if (nv) {
                    o->form = nv;
                    o->capform = nc;
                }
            }
            if (o->nform < o->capform && bb && bb->t == PO_ARR && bb->u.a.n == 4 && o->nform < 1000000) {
                mat c = in->gs[in->ngs].ctm;
                double bx0 = pdf_num_or(in->p, bb->u.a.v[0], 0), by0 = pdf_num_or(in->p, bb->u.a.v[1], 0);
                double bx1 = pdf_num_or(in->p, bb->u.a.v[2], 0), by1 = pdf_num_or(in->p, bb->u.a.v[3], 0);
                double xs[4], ys[4];
                int q;
                xs[0] = bx0 * c.a + by0 * c.c + c.e, ys[0] = bx0 * c.b + by0 * c.d + c.f;
                xs[1] = bx1 * c.a + by0 * c.c + c.e, ys[1] = bx1 * c.b + by0 * c.d + c.f;
                xs[2] = bx0 * c.a + by1 * c.c + c.e, ys[2] = bx0 * c.b + by1 * c.d + c.f;
                xs[3] = bx1 * c.a + by1 * c.c + c.e, ys[3] = bx1 * c.b + by1 * c.d + c.f;
                if (o->nform == 0) { /* id 0 is the page itself */
                    o->form[0][0] = o->form[0][1] = o->form[0][2] = o->form[0][3] = 0;
                    o->nform = 1;
                    if (o->nform == o->capform) goto no_box;
                }
                o->form[o->nform][0] = o->form[o->nform][2] = xs[0];
                o->form[o->nform][1] = o->form[o->nform][3] = ys[0];
                for (q = 1; q < 4; q++) {
                    if (xs[q] < o->form[o->nform][0]) o->form[o->nform][0] = xs[q];
                    if (xs[q] > o->form[o->nform][2]) o->form[o->nform][2] = xs[q];
                    if (ys[q] < o->form[o->nform][1]) o->form[o->nform][1] = ys[q];
                    if (ys[q] > o->form[o->nform][3]) o->form[o->nform][3] = ys[q];
                }
                /* nested forms keep the outermost one's id */
                if (!in->cur_form) in->cur_form = (int)o->nform;
                o->nform++;
            }
        no_box:
            ux_buf_init(&b);
            pdf_stream(in->p, x, &b);
            if (b.n) {
                int base = in->ngs;
                run_stream(in, (const uint8_t *)b.p, b.n, fres ? fres : res);
                in->ngs = base;
            }
            ux_buf_free(&b);
            in->cur_form = save_form;
        }
        in->nforms--;
        in->ngs--;
        in->tm = save_tm;
        in->tlm = save_tlm;
    }
}

static int is_kw(const pdf_tok *t, const char *k)
{
    size_t n = strlen(k);
    return t->kwn == n && !memcmp(t->kw, k, n);
}

static int run_stream(interp *in, const uint8_t *s, size_t n, pdf_obj *res)
{
    pdf_lex l;
    pdf_tok t;
    pdf_obj *ops[OPERANDS];
    int nops = 0;
    int base_gs = in->ngs;
    ux_arena a;
    size_t since_reset = 0;
    ux_arena_init(&a, (size_t)256 << 20);
    l.s = s;
    l.n = n;
    l.pos = 0;
    for (;;) {
        int kind = pdf_lex_next(&l, &a, 32, 0, &t);
        gstate *g = &in->gs[in->ngs];
        double v[6];
        if (kind == PT_EOF) break;
        if (kind == PT_OBJ) {
            if (nops < OPERANDS) ops[nops++] = t.obj;
            else {
                memmove(ops, ops + 1, (OPERANDS - 1) * sizeof ops[0]);
                ops[OPERANDS - 1] = t.obj;
            }
            continue;
        }
        if (++in->ops > ((size_t)50 << 20)) {
            if (!in->warned) ux_doc_warn(in->doc, UX_E_CAP, in->pageno, "pdf: page %zu: operator limit reached", in->pageno);
            in->warned = 1;
            break;
        }
#define NUMS(cnt) (nops >= (cnt) && pdf_num(ops[nops - (cnt)], &v[0]) && ((cnt) < 2 || pdf_num(ops[nops - (cnt) + 1], &v[1])) && \
                   ((cnt) < 3 || pdf_num(ops[nops - (cnt) + 2], &v[2])) && ((cnt) < 4 || pdf_num(ops[nops - (cnt) + 3], &v[3])) && \
                   ((cnt) < 5 || pdf_num(ops[nops - (cnt) + 4], &v[4])) && ((cnt) < 6 || pdf_num(ops[nops - (cnt) + 5], &v[5])))
        if (t.kwn == 1) {
            switch (t.kw[0]) {
            case 'q':
                if (in->ngs + 1 < GS_MAX) {
                    in->gs[in->ngs + 1] = *g;
                    in->ngs++;
                }
                break;
            case 'Q':
                if (in->ngs > base_gs) in->ngs--;
                break;
            case 'm':
                if (NUMS(2)) path_add(in, v[0], v[1], 1);
                break;
            case 'l':
                if (NUMS(2)) path_add(in, v[0], v[1], in->npath == 0);
                break;
            case 'c': case 'v': case 'y':
                in->curved = 1;
                if (t.kw[0] == 'c' && NUMS(6)) path_add(in, v[4], v[5], in->npath == 0);
                else if (NUMS(4)) path_add(in, v[2], v[3], in->npath == 0);
                break;
            case 'h':
                if (in->npath) { /* close: back to the subpath's start */
                    int k = in->npath - 1;
                    while (k > 0 && !in->path[k].move) k--;
                    if (in->npath < PATH_MAX_PTS) {
                        in->path[in->npath] = in->path[k];
                        in->path[in->npath].move = 0;
                        in->npath++;
                    }
                }
                break;
            case 'S':
                paint(in, 1, 0);
                break;
            case 's':
                if (in->npath) {
                    int k = in->npath - 1;
                    while (k > 0 && !in->path[k].move) k--;
                    if (in->npath < PATH_MAX_PTS) {
                        in->path[in->npath] = in->path[k];
                        in->path[in->npath].move = 0;
                        in->npath++;
                    }
                }
                paint(in, 1, 0);
                break;
            case 'f': case 'F':
                paint(in, 0, 1);
                break;
            case 'B':
                paint(in, 1, 1);
                break;
            case 'b':
                paint(in, 1, 1);
                break;
            case 'n':
                in->npath = 0;
                in->curved = 0;
                break;
            case 'w':
                if (NUMS(1)) g->lw = v[0];
                break;
            case 'g':
                if (NUMS(1)) g->fill_white = is_white(1, v), g->fill_chroma = 0;
                break;
            case 'G':
                if (NUMS(1)) g->stroke_white = is_white(1, v);
                break;
            case 'k':
                if (NUMS(4)) g->fill_white = is_white(4, v), g->fill_chroma = is_chroma(4, v);
                break;
            case 'K':
                if (NUMS(4)) g->stroke_white = is_white(4, v);
                break;
            case '\'':
                in->tlm = mul((mat){1, 0, 0, 1, 0, -g->tl}, in->tlm);
                in->tm = in->tlm;
                in->pending_space = 0;
                if (nops >= 1 && ops[nops - 1]->t == PO_STR) show(in, ops[nops - 1]);
                break;
            case '"':
                if (nops >= 3 && ops[nops - 1]->t == PO_STR) {
                    g->tw = pdf_num_or(in->p, ops[nops - 3], g->tw);
                    g->tc = pdf_num_or(in->p, ops[nops - 2], g->tc);
                    in->tlm = mul((mat){1, 0, 0, 1, 0, -g->tl}, in->tlm);
                    in->tm = in->tlm;
                    show(in, ops[nops - 1]);
                }
                break;
            default:
                break;
            }
        } else if (t.kwn == 2) {
            if (is_kw(&t, "re") && NUMS(4)) {
                path_add(in, v[0], v[1], 1);
                path_add(in, v[0] + v[2], v[1], 0);
                path_add(in, v[0] + v[2], v[1] + v[3], 0);
                path_add(in, v[0], v[1] + v[3], 0);
                path_add(in, v[0], v[1], 0);
            } else if (is_kw(&t, "f*")) paint(in, 0, 1);
            else if (is_kw(&t, "B*") || is_kw(&t, "b*")) paint(in, 1, 1);
            else if (is_kw(&t, "rg") && NUMS(3)) g->fill_white = is_white(3, v), g->fill_chroma = is_chroma(3, v);
            else if (is_kw(&t, "RG") && NUMS(3)) g->stroke_white = is_white(3, v);
            else if (is_kw(&t, "sc") || is_kw(&t, "SC")) {
                int cnt = 0, w = 0;
                while (cnt < nops && cnt < 4 && pdf_num(ops[nops - 1 - cnt], &v[0])) cnt++;
                if (cnt == 1 || cnt == 3 || cnt == 4) {
                    double cv[4];
                    int q;
                    for (q = 0; q < cnt; q++) pdf_num(ops[nops - cnt + q], &cv[q]);
                    w = is_white(cnt, cv);
                    if (t.kw[0] == 's') g->fill_chroma = is_chroma(cnt, cv);
                }
                if (t.kw[0] == 's') g->fill_white = w;
                else g->stroke_white = w;
            } else if ((is_kw(&t, "cs") || is_kw(&t, "CS")) && nops >= 1) {
                if (t.kw[0] == 'c') g->fill_white = 0, g->fill_chroma = 0;
                else g->stroke_white = 0;
            } else if (is_kw(&t, "cm") && NUMS(6)) {
                mat m = {v[0], v[1], v[2], v[3], v[4], v[5]};
                g->ctm = mul(m, g->ctm);
            } else if (is_kw(&t, "BT")) {
                in->tm = in->tlm = IDENT;
            } else if (is_kw(&t, "Tf") && nops >= 2) {
                pdf_obj *fd = resource(in->p, res, "Font", ops[nops - 2]);
                g->font = pdf_font_load(in->p, fd);
                g->size = pdf_num_or(in->p, ops[nops - 1], 0);
            } else if (is_kw(&t, "Tc") && NUMS(1)) g->tc = v[0];
            else if (is_kw(&t, "Tw") && NUMS(1)) g->tw = v[0];
            else if (is_kw(&t, "Tz") && NUMS(1)) g->th = v[0] / 100.0;
            else if (is_kw(&t, "TL") && NUMS(1)) g->tl = v[0];
            else if (is_kw(&t, "Ts") && NUMS(1)) g->rise = v[0];
            else if (is_kw(&t, "Tr") && NUMS(1)) g->mode = (int)v[0];
            else if ((is_kw(&t, "Td") || is_kw(&t, "TD")) && NUMS(2)) {
                mat m = {1, 0, 0, 1, v[0], v[1]};
                if (t.kw[1] == 'D') g->tl = -v[1];
                in->tlm = mul(m, in->tlm);
                in->tm = in->tlm;
            } else if (is_kw(&t, "Tm") && NUMS(6)) {
                mat m = {v[0], v[1], v[2], v[3], v[4], v[5]};
                in->tm = in->tlm = m;
            } else if (is_kw(&t, "T*")) {
                in->tlm = mul((mat){1, 0, 0, 1, 0, -g->tl}, in->tlm);
                in->tm = in->tlm;
            } else if (is_kw(&t, "Tj") && nops >= 1 && ops[nops - 1]->t == PO_STR) {
                show(in, ops[nops - 1]);
            } else if (is_kw(&t, "TJ") && nops >= 1 && ops[nops - 1]->t == PO_ARR) {
                tj_array(in, ops[nops - 1]);
            } else if (is_kw(&t, "Do") && nops >= 1) {
                do_xobject(in, res, ops[nops - 1]);
            } else if (is_kw(&t, "BI")) {
                /* inline image: dictionary entries up to ID, then data */
                pdf_tok it;
                for (;;) {
                    int kk = pdf_lex_next(&l, &a, 8, 0, &it);
                    if (kk == PT_EOF) break;
                    if (kk == PT_KW && is_kw(&it, "ID")) {
                        pdf_lex_skip_inline_image(&l);
                        break;
                    }
                }
                if (!in->artifact) add_image(in, g->ctm);
            } else if (is_kw(&t, "gs") && nops >= 1) {
                pdf_obj *e = resource(in->p, res, "ExtGState", ops[nops - 1]);
                pdf_obj *fo = pdf_dget(in->p, e, "Font");
                if (fo && fo->t == PO_ARR && fo->u.a.n == 2) {
                    g->font = pdf_font_load(in->p, pdf_res(in->p, fo->u.a.v[0]));
                    g->size = pdf_num_or(in->p, fo->u.a.v[1], g->size);
                }
            }
        } else if (is_kw(&t, "scn") || is_kw(&t, "SCN")) {
            int fillc = t.kw[0] == 's', cnt = 0, w = 0;
            while (cnt < nops && cnt < 4 && pdf_num(ops[nops - 1 - cnt], &v[0])) cnt++;
            if (cnt == 1 || cnt == 3 || cnt == 4) {
                double cv[4];
                int q;
                for (q = 0; q < cnt; q++) pdf_num(ops[nops - cnt + q], &cv[q]);
                w = is_white(cnt, cv);
                if (fillc) g->fill_chroma = is_chroma(cnt, cv);
            }
            if (fillc) g->fill_white = w;
            else g->stroke_white = w;
        } else if (is_kw(&t, "BDC") || is_kw(&t, "BMC")) {
            /* pagination artifacts (running headers, footers, page numbers)
             * are not content; other artifact types are kept */
            int isd = t.kw[1] == 'D', art;
            pdf_obj *tag = nops >= (isd ? 2 : 1) ? ops[nops - (isd ? 2 : 1)] : NULL;
            pdf_obj *props = isd && nops >= 1 ? ops[nops - 1] : NULL;
            art = pdf_is_name(tag, "Artifact");
            if (art && props && props->t == PO_DICT) {
                pdf_obj *ty = pdf_dget_raw(props, "Type");
                if (ty && !pdf_is_name(ty, "Pagination")) art = 0;
            }
            if (in->mc_depth < GS_MAX) in->artifact_at[in->mc_depth] = art;
            if (art) in->artifact++;
            in->mc_depth++;
        } else if (is_kw(&t, "EMC")) {
            if (in->mc_depth > 0) {
                in->mc_depth--;
                if (in->mc_depth < GS_MAX && in->artifact_at[in->mc_depth] && in->artifact > 0) in->artifact--;
            }
        }
#undef NUMS
        nops = 0;
        /* operands are dead once their operator ran: recycle the arena */
        if (++since_reset >= 4096) {
            ux_arena_free(&a);
            ux_arena_init(&a, (size_t)256 << 20);
            since_reset = 0;
        }
    }
    ux_arena_free(&a);
    in->ngs = base_gs;
    return 0;
}

static void debug_runs(const pdf_runs *o, size_t pageno)
{
    size_t i;
    const char *e = getenv("EXTRACT_PDF_DEBUG");
    if (!e || strcmp(e, "runs")) return;
    for (i = 0; i < o->n; i++) {
        const pdf_run *r = &o->v[i];
        fprintf(stderr, "p%zu %7.2f %7.2f %7.2f %7.2f s%5.2f sp%d b%d [%.*s]\n", pageno, r->x0, r->y0, r->x1, r->y1,
                r->size, r->sp, r->bold, (int)r->n, o->text.p + r->off);
    }
}

int pdf_page_runs(pdf *p, pdf_obj *page, pdf_obj *resources, const pdf_pagebox *box, pdf_runs *out, ux_doc *doc,
                  size_t pageno)
{
    interp *in = (interp *)calloc(1, sizeof *in);
    pdf_obj *contents;
    ux_buf b;
    double w = box->urx - box->llx, h = box->ury - box->lly;
    mat rot = IDENT, shift = {1, 0, 0, 1, 0, 0};
    if (!in) return UX_E_NOMEM;
    in->p = p;
    in->out = out;
    in->doc = doc;
    in->pageno = pageno;
    in->box = *box;
    shift.e = -box->llx;
    shift.f = -box->lly;
    switch (box->rotate) {
    case 90: rot = (mat){0, -1, 1, 0, 0, w}; in->pw = h; in->ph = w; break;
    case 180: rot = (mat){-1, 0, 0, -1, w, h}; in->pw = w; in->ph = h; break;
    case 270: rot = (mat){0, 1, -1, 0, h, 0}; in->pw = h; in->ph = w; break;
    default: in->pw = w; in->ph = h; break;
    }
    in->gs[0].ctm = mul(shift, rot);
    in->gs[0].th = 1;
    in->gs[0].size = 0;
    in->gs[0].lw = 1;
    in->tm = in->tlm = IDENT;
    contents = pdf_dget(p, page, "Contents");
    ux_buf_init(&b);
    if (contents && contents->t == PO_STREAM) {
        pdf_stream(p, contents, &b);
    } else if (contents && contents->t == PO_ARR) {
        size_t i;
        for (i = 0; i < contents->u.a.n; i++) {
            pdf_obj *c = pdf_res(p, contents->u.a.v[i]);
            if (c && c->t == PO_STREAM) {
                pdf_stream(p, c, &b);
                ux_buf_putc(&b, '\n'); /* streams split between tokens */
            }
        }
    }
    if (b.n) run_stream(in, (const uint8_t *)b.p, b.n, resources);
    ux_buf_free(&b);
    debug_runs(out, pageno);
    free(in);
    return out->text.oom ? UX_E_NOMEM : 0;
}
