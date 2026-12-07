/* pdf.c - PDF to IR: page tree, then layout analysis without models.
 *
 *   runs (pdf_text.c) -> lines: runs grouped by vertical overlap, split at
 *   wide gaps -> furniture: page numbers and running headers/footers
 *   repeated across pages are dropped -> reading order: recursive XY-cut
 *   that prefers column gutters -> paragraphs: breaks on vertical gaps,
 *   font changes, indents and list markers, hyphenated line ends joined ->
 *   classes: headings by size/weight against the body font, list items
 *   by marker, monospaced blocks as code, images as pictures.
 *
 * Output follows docling's conventions for PDFs: every heading is a
 * section header, list bullets are stripped, page breaks are kept in the
 * IR only, and prov carries the page and a bottom-left bounding box. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "extract/utf.h"
#include "pdf_internal.h"

#define MAX_PAGES 100000

static int cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* ------------------------------------------------------------ page tree */

typedef struct {
    pdf_obj    *page, *res;
    pdf_pagebox box;
} pg;

typedef struct {
    pg    *v;
    size_t n, cap;
} pglist;

static int read_box(pdf *p, pdf_obj *a, pdf_pagebox *b)
{
    double v[4];
    int k;
    if (!a || a->t != PO_ARR || a->u.a.n < 4) return 0;
    for (k = 0; k < 4; k++)
        if (!pdf_num(pdf_res(p, a->u.a.v[k]), &v[k])) return 0;
    b->llx = v[0] < v[2] ? v[0] : v[2];
    b->urx = v[0] < v[2] ? v[2] : v[0];
    b->lly = v[1] < v[3] ? v[1] : v[3];
    b->ury = v[1] < v[3] ? v[3] : v[1];
    return b->urx - b->llx > 1 && b->ury - b->lly > 1;
}

static void walk_pages(pdf *p, pdf_obj *node, pdf_obj *res, pdf_pagebox media, int has_crop, pdf_pagebox crop,
                       int rotate, int depth, pglist *out)
{
    pdf_obj *kids, *r;
    pdf_pagebox b;
    if (!node || node->t != PO_DICT || depth > 64 || out->n >= MAX_PAGES) return;
    r = pdf_dget(p, node, "Resources");
    if (r && r->t == PO_DICT) res = r;
    if (read_box(p, pdf_dget(p, node, "MediaBox"), &b)) media = b;
    if (read_box(p, pdf_dget(p, node, "CropBox"), &b)) {
        crop = b;
        has_crop = 1;
    }
    {
        pdf_obj *ro = pdf_dget(p, node, "Rotate");
        if (ro && ro->t == PO_INT) rotate = (int)(((ro->u.i % 360) + 360) % 360);
    }
    kids = pdf_dget(p, node, "Kids");
    if (kids && kids->t == PO_ARR && !pdf_is_name(pdf_dget(p, node, "Type"), "Page")) {
        size_t i;
        for (i = 0; i < kids->u.a.n; i++) {
            pdf_obj *kid = pdf_res(p, kids->u.a.v[i]);
            if (kid == node) continue;
            walk_pages(p, kid, res, media, has_crop, crop, rotate, depth + 1, out);
        }
        return;
    }
    if (out->n == out->cap) {
        size_t nc = out->cap ? out->cap * 2 : 16;
        pg *nv = (pg *)realloc(out->v, nc * sizeof *nv);
        if (!nv) return;
        out->v = nv;
        out->cap = nc;
    }
    {
        pg *e = &out->v[out->n++];
        size_t i;
        e->page = node;
        e->res = res;
        e->box = media;
        if (has_crop) { /* the crop box, clipped to the media box */
            e->box.llx = crop.llx > media.llx ? crop.llx : media.llx;
            e->box.lly = crop.lly > media.lly ? crop.lly : media.lly;
            e->box.urx = crop.urx < media.urx ? crop.urx : media.urx;
            e->box.ury = crop.ury < media.ury ? crop.ury : media.ury;
            if (e->box.urx - e->box.llx < 1 || e->box.ury - e->box.lly < 1) e->box = media;
        }
        e->box.rotate = (rotate / 90) * 90;
        /* the same page object reached twice (a cycle through Kids) */
        for (i = 0; i + 1 < out->n; i++)
            if (out->v[i].page == node) {
                out->n--;
                break;
            }
    }
}

static void find_pages(pdf *p, pglist *out)
{
    pdf_obj *root = pdf_dget(p, p->trailer, "Root");
    pdf_pagebox media = {0, 0, 612, 792, 0};
    walk_pages(p, pdf_dget(p, root, "Pages"), NULL, media, 0, media, 0, 0, out);
    if (!out->n) { /* broken page tree: every /Type /Page object in order */
        size_t k;
        for (k = 1; k < p->nx && out->n < MAX_PAGES; k++) {
            pdf_obj *o;
            if (!p->x[k].type) continue;
            o = pdf_get(p, (uint32_t)k);
            if (o && o->t == PO_DICT && pdf_is_name(pdf_dget_raw(o, "Type"), "Page"))
                walk_pages(p, o, NULL, media, 0, media, 0, 0, out);
        }
    }
}

/* ---------------------------------------------------------------- lines */

enum { MK_NONE, MK_BULLET, MK_NUMBER, MK_KEEP };

typedef struct {
    double x0, y0, x1, y1;
    double size, base;
    int    rtl;         /* right-to-left script: pieces order right to left */
    size_t off, n;      /* text in lay.text */
    size_t nchars;
    int    bold, italic, mono; /* every run of the line */
    size_t page;
    int    furniture;
    int    marker;      /* list marker at the start */
    size_t mk_len;      /* bytes of the marker (with its space) to strip */
    int    intab;       /* taken by a table drawn without rules */
    int    infig;       /* drawn by a form XObject smaller than the page (a figure) */
    size_t field;       /* the key of form field widget field - 1 (0: none) */
} pline;

typedef struct {
    pline  *v;
    size_t  n, cap;
    ux_buf  text;
    /* per page: first line index, image boxes, size */
    size_t *page_first;
    double (*img)[4];
    size_t *img_page;
    size_t  nimg, capimg;
    double *pw, *ph;    /* page size in the layout frame */
    double *dw, *dh;    /* display page size */
    int    *turn;
    size_t  npages;
    /* size histogram (half points) weighted by characters */
    double  hist[400];
    pdf_tablelist tabs; /* tables drawn with rules */
    pdf_annots ann;     /* form field widgets and links */
} layout;

static int is_bullet_cp(uint32_t cp)
{
    switch (cp) {
    case 0x2022: case 0x00B7: case 0x25AA: case 0x25AB: case 0x25CF: case 0x25CB: case 0x25A0:
    case 0x25A1: case 0x25E6: case 0x2023: case 0x2043: case 0x2219: case 0x27A2: case 0x2713:
    case 0x2714: case 0x2756: case 0x25C6: case 0x25C7: case 0x2666: case 0x25BA: case 0x25B6:
    case 0x2192: case 0xF0B7: case 0xF0A7: case 0xF0D8: case 0xF076: case 0x2013: case '-': case '*':
    case 0x2014: case 0x25AC: case 0x2794: case 0x27A4: case 0x2B24: case 0x29BF:
        return 1;
    default:
        return 0;
    }
}

/* Classify the start of a line as a list marker. */
static void detect_marker(pline *l, const char *s)
{
    size_t n = l->n, k = 0, d = 0;
    uint32_t cp;
    size_t used = ux_utf8_next((const uint8_t *)s, n, &cp);
    l->marker = MK_NONE;
    l->mk_len = 0;
    if (!n) return;
    if (is_bullet_cp(cp) && used < n && s[used] == ' ') {
        /* "- " alone is too common in prose; it needs a following letter */
        l->marker = MK_BULLET;
        l->mk_len = used + 1;
        return;
    }
    /* "12. " or "12) " -> numbered; "(a) " "[1] " "a) " "iv. " -> kept */
    while (k < n && k < 4 && s[k] >= '0' && s[k] <= '9') k++, d++;
    if (d && k + 1 < n && (s[k] == '.' || s[k] == ')') && s[k + 1] == ' ') {
        if (k + 2 < n && !(s[k + 2] >= '0' && s[k + 2] <= '9')) { /* not "1. 5 m" */
            l->marker = MK_NUMBER;
            l->mk_len = k + 2;
        }
        return;
    }
    if ((s[0] == '(' || s[0] == '[') && n > 3) {
        char close = s[0] == '(' ? ')' : ']';
        for (k = 1; k < n && k < 6; k++)
            if (s[k] == close) break;
        if (k < n && k < 6 && k > 1 && k + 1 < n && s[k + 1] == ' ') {
            size_t q;
            int ok = 1;
            for (q = 1; q < k; q++) {
                char c = s[q];
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) ok = 0;
            }
            if (ok) l->marker = MK_KEEP;
        }
    }
}

/* ------------------------------------------------------------------ bidi */

static int cp_rtl(uint32_t c)
{
    return (c >= 0x0590 && c <= 0x08FF) || (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF) ||
           (c >= 0x10800 && c <= 0x10FFF) || (c >= 0x1E800 && c <= 0x1EFFF);
}

static int cp_ltr_strong(uint32_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= 0xC0 && c < 0x0590 && c != 0xD7 && c != 0xF7) || (c >= 0x0900 && c < 0x2000) ||
           (c >= 0x3000 && c < 0xFB1D) || c >= 0x20000;
}

static uint32_t mirror(uint32_t c)
{
    switch (c) {
    case '(': return ')';
    case ')': return '(';
    case '[': return ']';
    case ']': return '[';
    case '{': return '}';
    case '}': return '{';
    case '<': return '>';
    case '>': return '<';
    case 0xAB: return 0xBB;
    case 0xBB: return 0xAB;
    default: return c;
    }
}

/* Text drawn right to left reaches us in visual order. For a line whose
 * letters are mostly RTL: reverse the order of runs, reverse characters
 * inside RTL runs (mirroring brackets) and keep LTR runs (Latin words,
 * numbers) as they are. Returns 1 if the line was converted. */
int pdf_bidi_line(ux_buf *text, size_t off)
{
    size_t n = text->n - off, k = 0, m = 0, i, nrtl = 0, nltr = 0;
    uint32_t *cp;
    unsigned char *ltr;
    if (!n) return 0;
    cp = (uint32_t *)malloc(n * sizeof *cp);
    ltr = (unsigned char *)malloc(n);
    if (!cp || !ltr) {
        free(cp);
        free(ltr);
        return 0;
    }
    while (k < n) {
        uint32_t c;
        size_t u = ux_utf8_next((const uint8_t *)text->p + off + k, n - k, &c);
        k += u ? u : 1;
        cp[m++] = c;
        if (cp_rtl(c)) nrtl++;
        else if (cp_ltr_strong(c)) nltr++;
    }
    if (nrtl == 0 || nrtl * 2 < nltr) {
        free(cp);
        free(ltr);
        return 0;
    }
    /* LTR runs: from a strong LTR char to the last one before an RTL char;
     * neutrals between LTR chars (e.g. "3.14", "R & D") stay in the run */
    for (i = 0; i < m; i++) ltr[i] = 0;
    for (i = 0; i < m;) {
        size_t j, last;
        if (!cp_ltr_strong(cp[i])) {
            i++;
            continue;
        }
        last = i;
        for (j = i; j < m && !cp_rtl(cp[j]); j++)
            if (cp_ltr_strong(cp[j])) last = j;
        for (j = i; j <= last; j++) ltr[j] = 1;
        i = last + 1;
    }
    text->n = off;
    for (i = m; i > 0;) {
        if (ltr[i - 1]) { /* an LTR run, written forwards */
            size_t e = i, s2 = i;
            while (s2 > 0 && ltr[s2 - 1]) s2--;
            for (k = s2; k < e; k++) ux_utf8_put(text, cp[k]);
            i = s2;
        } else {
            ux_utf8_put(text, mirror(cp[i - 1]));
            i--;
        }
    }
    free(cp);
    free(ltr);
    return 1;
}

typedef struct {
    size_t *v;
    size_t  n, cap;
} idxv;

static int idx_push(idxv *a, size_t x)
{
    if (a->n == a->cap) {
        size_t nc = a->cap ? a->cap * 2 : 8;
        size_t *nv = (size_t *)realloc(a->v, nc * sizeof *nv);
        if (!nv) return -1;
        a->v = nv;
        a->cap = nc;
    }
    a->v[a->n++] = x;
    return 0;
}

static const pdf_runs *g_runs; /* qsort context (single-threaded use) */

static int cmp_run_y(const void *a, const void *b)
{
    const pdf_run *x = &g_runs->v[*(const size_t *)a], *y = &g_runs->v[*(const size_t *)b];
    double cx = (x->y0 + x->y1) / 2, cy = (y->y0 + y->y1) / 2;
    if (cx > cy) return -1;
    if (cx < cy) return 1;
    return x->x0 < y->x0 ? -1 : x->x0 > y->x0;
}

static int cmp_run_x(const void *a, const void *b)
{
    const pdf_run *x = &g_runs->v[*(const size_t *)a], *y = &g_runs->v[*(const size_t *)b];
    if (x->x0 < y->x0) return -1;
    if (x->x0 > y->x0) return 1;
    return x->seq - y->seq;
}

static int emit_line(layout *L, const pdf_runs *R, const size_t *ix, size_t n, size_t page)
{
    pline l;
    size_t i, prev = (size_t)-1;
    double wsum = 0, ssum = 0, bsum = 0;
    int bold = 1, italic = 1, mono = 1;
    size_t nfig = 0;
    memset(&l, 0, sizeof l);
    l.off = L->text.n;
    l.page = page;
    l.x0 = l.y0 = 1e30;
    l.x1 = l.y1 = -1e30;
    for (i = 0; i < n; i++) {
        const pdf_run *r = &R->v[ix[i]];
        if (prev != (size_t)-1) {
            const pdf_run *q = &R->v[prev];
            double gap = r->x0 - q->x1, sz = r->size > q->size ? r->size : q->size;
            /* the same text drawn twice slightly offset (fake bold, shadow) */
            if (r->n == q->n && !memcmp(R->text.p + r->off, R->text.p + q->off, r->n) &&
                fabs(r->x0 - q->x0) < 0.3 * sz && fabs(r->base - q->base) < 0.3 * sz)
                continue;
            if (gap > 0.11 * sz || (r->sp && gap > -0.25 * sz)) ux_buf_putc(&L->text, ' ');
        }
        ux_buf_put(&L->text, R->text.p + r->off, r->n);
        if (r->x0 < l.x0) l.x0 = r->x0;
        if (r->x1 > l.x1) l.x1 = r->x1;
        if (r->y0 < l.y0) l.y0 = r->y0;
        if (r->y1 > l.y1) l.y1 = r->y1;
        wsum += (double)r->n;
        ssum += r->size * (double)r->n;
        bsum += r->base * (double)r->n;
        bold &= r->bold;
        italic &= r->italic;
        mono &= r->mono;
        if (r->form > 0 && (size_t)r->form < R->nform) {
            const double *fb = R->form[r->form];
            if ((fb[2] - fb[0]) * (fb[3] - fb[1]) < 0.5 * L->pw[page - 1] * L->ph[page - 1]) nfig++;
        }
        prev = ix[i];
    }
    /* collapse doubled spaces, trim */
    {
        size_t k, w = l.off;
        int sp = 1;
        for (k = l.off; k < L->text.n; k++) {
            char c = L->text.p[k];
            if (c == ' ') {
                if (sp) continue;
                sp = 1;
            } else sp = 0;
            L->text.p[w++] = c;
        }
        while (w > l.off && L->text.p[w - 1] == ' ') w--;
        L->text.n = w;
    }
    l.rtl = pdf_bidi_line(&L->text, l.off);
    l.n = L->text.n - l.off;
    if (!l.n || wsum <= 0) {
        L->text.n = l.off;
        return 0;
    }
    l.size = ssum / wsum;
    l.base = bsum / wsum;
    l.bold = bold;
    l.italic = italic;
    l.mono = mono;
    l.infig = nfig * 2 > n;
    {
        size_t k;
        for (k = 0; k < l.n; k++)
            if (((unsigned char)L->text.p[l.off + k] & 0xC0) != 0x80) l.nchars++;
    }
    detect_marker(&l, L->text.p + l.off);
    if (L->n == L->cap) {
        size_t nc = L->cap ? L->cap * 2 : 256;
        pline *nv = (pline *)realloc(L->v, nc * sizeof *nv);
        if (!nv) return -1;
        L->v = nv;
        L->cap = nc;
    }
    L->v[L->n++] = l;
    {
        int bin = (int)(l.size * 2 + 0.5);
        if (bin >= 0 && bin < 400) L->hist[bin] += (double)l.nchars;
    }
    return 0;
}

/* Group horizontal runs into lines: vertical overlap, then split at gaps
 * wider than a column gutter could be. */
static int build_lines(layout *L, const pdf_runs *R, size_t page)
{
    size_t *ord, i, nl = 0, capl = 0;
    idxv *lines = NULL;
    int rc = 0;
    if (!R->n) return 0;
    ord = (size_t *)malloc(R->n * sizeof *ord);
    if (!ord) return -1;
    for (i = 0; i < R->n; i++) ord[i] = i;
    g_runs = R;
    qsort(ord, R->n, sizeof *ord, cmp_run_y);
    for (i = 0; i < R->n; i++) {
        const pdf_run *r = &R->v[ord[i]];
        size_t best = (size_t)-1, k, look;
        double best_ov = 0, rh = r->y1 - r->y0;
        if (r->dir_x < 0.95) continue; /* only left-to-right horizontal text */
        if (r->table) continue;        /* in a table's cell */
        look = nl > 6 ? nl - 6 : 0;
        for (k = nl; k > look; k--) {
            idxv *ln = &lines[k - 1];
            const pdf_run *f = &R->v[ln->v[0]];
            double lo, hi, ov, fh = f->y1 - f->y0, mh;
            /* the line's vertical extent is its first (seed) run's */
            lo = r->y0 > f->y0 ? r->y0 : f->y0;
            hi = r->y1 < f->y1 ? r->y1 : f->y1;
            ov = hi - lo;
            mh = rh < fh ? rh : fh;
            if (mh <= 0) continue;
            if (ov >= 0.5 * mh && ov > best_ov && r->size > 0.4 * f->size && r->size < 2.5 * f->size) {
                best_ov = ov;
                best = k - 1;
            }
        }
        if (best == (size_t)-1) {
            if (nl == capl) {
                size_t nc = capl ? capl * 2 : 64;
                idxv *nv = (idxv *)realloc(lines, nc * sizeof *nv);
                if (!nv) {
                    rc = -1;
                    goto out;
                }
                lines = nv;
                capl = nc;
            }
            memset(&lines[nl], 0, sizeof lines[nl]);
            best = nl++;
        }
        if (idx_push(&lines[best], ord[i])) {
            rc = -1;
            goto out;
        }
    }
    for (i = 0; i < nl && !rc; i++) {
        idxv *ln = &lines[i];
        size_t start = 0, k;
        double maxx = -1e30;
        qsort(ln->v, ln->n, sizeof *ln->v, cmp_run_x);
        for (k = 0; k < ln->n; k++) {
            const pdf_run *r = &R->v[ln->v[k]];
            if (k > start) {
                double gap = r->x0 - maxx, sz = r->size;
                const pdf_run *q = &R->v[ln->v[k - 1]];
                if (q->size > sz) sz = q->size;
                if (gap > 1.0 * sz) {
                    if (emit_line(L, R, ln->v + start, k - start, page)) rc = -1;
                    start = k;
                    maxx = -1e30;
                }
            }
            if (r->x1 > maxx) maxx = r->x1;
        }
        if (!rc && emit_line(L, R, ln->v + start, ln->n - start, page)) rc = -1;
    }
out:
    for (i = 0; i < nl; i++) free(lines[i].v);
    free(lines);
    free(ord);
    return rc;
}

/* A form XObject whose text is far smaller than the page's text is a
 * figure (often a thumbnail of other pages): its text goes, its box
 * becomes an image. */
static void figure_forms(pdf_runs *R)
{
    double *sum, *cnt, *sizes, med;
    size_t i, w, ns = 0;
    if (R->nform < 2 || !R->n) return;
    sum = (double *)calloc(R->nform, sizeof *sum);
    cnt = (double *)calloc(R->nform, sizeof *cnt);
    sizes = (double *)malloc(R->n * sizeof *sizes);
    if (!sum || !cnt || !sizes) goto out;
    for (i = 0; i < R->n; i++) {
        size_t f = (size_t)R->v[i].form;
        if (f < R->nform) {
            sum[f] += R->v[i].size * (double)R->v[i].n;
            cnt[f] += (double)R->v[i].n;
        }
        if (R->v[i].form == 0) sizes[ns++] = R->v[i].size; /* the page's own text */
    }
    if (!ns) goto out;
    qsort(sizes, ns, sizeof *sizes, cmp_dbl);
    med = sizes[ns / 2];
    for (i = 1; i < R->nform; i++) {
        if (cnt[i] < 1 || sum[i] / cnt[i] >= 0.5 * med) {
            cnt[i] = 0;
            continue;
        }
        cnt[i] = -1; /* figure */
        if (R->nimg == R->capimg) {
            size_t nc = R->capimg ? R->capimg * 2 : 16;
            double(*nv)[4] = (double(*)[4])realloc(R->img, nc * sizeof *nv);
            if (!nv) continue;
            R->img = nv;
            R->capimg = nc;
        }
        memcpy(R->img[R->nimg++], R->form[i], sizeof R->form[i]);
    }
    for (i = 0, w = 0; i < R->n; i++) {
        size_t f = (size_t)R->v[i].form;
        if (f && f < R->nform && cnt[f] < 0) continue;
        R->v[w++] = R->v[i];
    }
    R->n = w;
out:
    free(sum);
    free(cnt);
    free(sizes);
}

/* Pages whose text mostly runs up, down or right to left (rotated
 * tables, vertical CJK, landscape pages not counter-rotated) are laid out
 * in a frame turned so that direction reads left to right. Returns the
 * turn: 0 none, 1 text runs up, 2 right to left, 3 down. */
static int dominant_turn(const pdf_runs *R)
{
    double c[4] = {0, 0, 0, 0};
    size_t i;
    int k, best = 0;
    for (i = 0; i < R->n; i++) {
        const pdf_run *r = &R->v[i];
        if (r->dir_x > 0.95) c[0] += (double)r->n;
        else if (r->dir_y > 0.95) c[1] += (double)r->n;
        else if (r->dir_x < -0.95) c[2] += (double)r->n;
        else if (r->dir_y < -0.95) c[3] += (double)r->n;
    }
    for (k = 1; k < 4; k++)
        if (c[k] > c[best]) best = k;
    return best && c[best] > 2 * c[0] ? best : 0;
}

/* frame transform for a turn; w, h: display page size */
static void turn_pt(int turn, double w, double h, double x, double y, double *X, double *Y)
{
    switch (turn) {
    case 1: *X = y; *Y = w - x; break;
    case 2: *X = w - x; *Y = h - y; break;
    case 3: *X = h - y; *Y = x; break;
    default: *X = x; *Y = y; break;
    }
}

static void unturn_pt(int turn, double w, double h, double X, double Y, double *x, double *y)
{
    switch (turn) {
    case 1: *x = w - Y; *y = X; break;
    case 2: *x = w - X; *y = h - Y; break;
    case 3: *x = Y; *y = h - X; break;
    default: *x = X; *y = Y; break;
    }
}

static void turn_box(int turn, double w, double h, double *b, int inverse)
{
    double xa, ya, xb, yb;
    if (inverse) {
        unturn_pt(turn, w, h, b[0], b[1], &xa, &ya);
        unturn_pt(turn, w, h, b[2], b[3], &xb, &yb);
    } else {
        turn_pt(turn, w, h, b[0], b[1], &xa, &ya);
        turn_pt(turn, w, h, b[2], b[3], &xb, &yb);
    }
    b[0] = xa < xb ? xa : xb;
    b[2] = xa < xb ? xb : xa;
    b[1] = ya < yb ? ya : yb;
    b[3] = ya < yb ? yb : ya;
}

static void turn_runs(pdf_runs *R, int turn, double w, double h)
{
    size_t i;
    double dx = turn == 1 ? 0 : turn == 2 ? -1 : 0, dy = turn == 1 ? 1 : turn == 3 ? -1 : 0;
    if (turn == 2) dy = 0;
    for (i = 0; i < R->n; i++) {
        pdf_run *r = &R->v[i];
        double b[4] = {r->x0, r->y0, r->x1, r->y1}, bx, by, ox, oy;
        int match = (turn == 2) ? r->dir_x < -0.95 : (dy > 0 ? r->dir_y > 0.95 : r->dir_y < -0.95);
        (void)dx;
        if (!match) continue;
        turn_box(turn, w, h, b, 0);
        /* the baseline: a point on it, turned */
        ox = turn == 2 ? r->x0 : r->base;
        oy = turn == 2 ? r->base : r->y0;
        turn_pt(turn, w, h, ox, oy, &bx, &by);
        r->x0 = b[0];
        r->y0 = b[1];
        r->x1 = b[2];
        r->y1 = b[3];
        r->base = by;
        r->dir_x = 1;
        r->dir_y = 0;
    }
    for (i = 0; i < R->nimg; i++) turn_box(turn, w, h, R->img[i], 0);
}

/* ------------------------------------------------------------ furniture */

static double body_size(const layout *L)
{
    int k, best = 0;
    for (k = 1; k < 400; k++)
        if (L->hist[k] > L->hist[best]) best = k;
    return best ? best / 2.0 : 10;
}

static int is_page_number(const char *s, size_t n)
{
    size_t k = 0, digits = 0, letters = 0;
    /* "12", "- 12 -", "Page 3", "3 of 10", "3/10", "iv" */
    if (n > 24) return 0;
    if (n >= 5 && (!strncmp(s, "Page ", 5) || !strncmp(s, "page ", 5))) k = 5;
    for (; k < n; k++) {
        char c = s[k];
        if (c >= '0' && c <= '9') digits++;
        else if (c == ' ' || c == '-' || c == '/' || c == '|' || c == '.' || c == '(' || c == ')') continue;
        else if (n - k >= 2 && !strncmp(s + k, "of", 2)) k++;
        else if (strchr("ivxlcIVXLC", c)) letters++;
        else return 0;
    }
    return digits > 0 ? 1 : (letters > 0 && letters <= 6 && n <= 8);
}

typedef struct {
    char  *key;
    size_t pages, last_page;
} fkey;

static void mark_furniture(layout *L)
{
    size_t i, nk = 0, capk = 0;
    fkey *keys = NULL;
    size_t *li;
    if (!L->n) return;
    double *top, *bot, body = body_size(L);
    li = (size_t *)malloc(L->n * sizeof *li);
    top = (double *)malloc(L->npages * sizeof *top);
    bot = (double *)malloc(L->npages * sizeof *bot);
    if (!li || !top || !bot) {
        free(li);
        free(top);
        free(bot);
        return;
    }
    for (i = 0; i < L->npages; i++) top[i] = -1e30, bot[i] = 1e30;
    for (i = 0; i < L->n; i++) { /* the highest and lowest text on each page */
        const pline *l = &L->v[i];
        if (l->y1 > top[l->page - 1]) top[l->page - 1] = l->y1;
        if (l->y0 < bot[l->page - 1]) bot[l->page - 1] = l->y0;
    }
    /* candidate lines: in the top or bottom 15% of their page; page numbers
     * in the outer 9% or on the first or last line of the page */
    for (i = 0; i < L->n; i++) {
        pline *l = &L->v[i];
        double h = L->ph[l->page - 1];
        int edge = l->y0 > h * 0.85 || l->y1 < h * 0.15;
        int outer = l->y0 > h * 0.91 || l->y1 < h * 0.09 ||
                    (edge && !l->bold && l->size <= body * 1.05 &&
                     (l->y1 >= top[l->page - 1] - 0.5 * l->size || l->y0 <= bot[l->page - 1] + 0.5 * l->size));
        char *key;
        size_t k, j;
        li[i] = (size_t)-1;
        if (!edge) continue;
        if (outer && is_page_number(L->text.p + l->off, l->n)) {
            l->furniture = 1;
            continue;
        }
        if (L->npages < 3) continue;
        if (is_page_number(L->text.p + l->off, l->n)) continue; /* a bare number elsewhere: a section number */
        key = (char *)malloc(l->n + 1);
        if (!key) continue;
        for (k = 0, j = 0; k < l->n; k++) {
            char c = L->text.p[l->off + k];
            if (c >= '0' && c <= '9') {
                if (j && key[j - 1] == '#') continue;
                c = '#';
            } else if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            key[j++] = c;
        }
        key[j] = 0;
        for (k = 0; k < nk; k++)
            if (!strcmp(keys[k].key, key)) break;
        if (k == nk) {
            if (nk == capk) {
                size_t nc = capk ? capk * 2 : 32;
                fkey *nv = (fkey *)realloc(keys, nc * sizeof *nv);
                if (!nv) {
                    free(key);
                    continue;
                }
                keys = nv;
                capk = nc;
            }
            keys[nk].key = key;
            keys[nk].pages = 0;
            keys[nk].last_page = 0;
            nk++;
        } else free(key);
        if (keys[k].last_page != l->page) {
            keys[k].pages++;
            keys[k].last_page = l->page;
        }
        li[i] = k;
        if (nk > 4096) break;
    }
    for (i = 0; i < L->n; i++)
        if (li[i] != (size_t)-1 && keys[li[i]].pages >= 2 && (double)keys[li[i]].pages >= 0.3 * (double)L->npages)
            L->v[i].furniture = 1;
    for (i = 0; i < nk; i++) free(keys[i].key);
    free(keys);
    free(li);
    free(top);
    free(bot);
}

/* ------------------------------------------------------- reading order */

typedef struct {
    double x0, y0, x1, y1;
    size_t idx;  /* line index, or image index for pictures */
    int    pic;
    int    rtl;  /* the row reads right to left */
    size_t row;  /* leaf ordering key */
} item;

typedef struct {
    item  *v;
    size_t n, cap;
} itemv;

static int item_push(itemv *a, item x)
{
    if (a->n == a->cap) {
        size_t nc = a->cap ? a->cap * 2 : 64;
        item *nv = (item *)realloc(a->v, nc * sizeof *nv);
        if (!nv) return -1;
        a->v = nv;
        a->cap = nc;
    }
    a->v[a->n++] = x;
    return 0;
}

static int cmp_item_top(const void *a, const void *b)
{
    const item *x = (const item *)a, *y = (const item *)b;
    if (x->y1 > y->y1 + 0.01) return -1;
    if (x->y1 < y->y1 - 0.01) return 1;
    return x->x0 < y->x0 ? -1 : x->x0 > y->x0;
}

/* Recursive XY-cut. Leaves are appended to out as groups separated by an
 * item with idx == (size_t)-1. */
static int xycut(item *v, size_t n, double unit, int depth, itemv *out)
{
    double minx = 1e30, maxx = -1e30, width;
    size_t i;
    item sep;
    memset(&sep, 0, sizeof sep);
    sep.idx = (size_t)-1;
    if (!n) return 0;
    qsort(v, n, sizeof *v, cmp_item_top);
    if (n == 1 || depth > 40) goto leaf;
    for (i = 0; i < n; i++) {
        if (v[i].x0 < minx) minx = v[i].x0;
        if (v[i].x1 > maxx) maxx = v[i].x1;
    }
    width = maxx - minx;
    /* 1. a vertical gutter between narrow items */
    {
        double (*iv)[2] = (double(*)[2])malloc(n * sizeof *iv);
        size_t m = 0, k, nleft = 0, nright = 0;
        double best_gap = 0, gx = 0;
        if (!iv) return -1;
        for (i = 0; i < n; i++)
            if (v[i].x1 - v[i].x0 < 0.55 * width) {
                iv[m][0] = v[i].x0;
                iv[m][1] = v[i].x1;
                m++;
            }
        if (m >= 2) {
            double end;
            qsort(iv, m, sizeof *iv, cmp_dbl); /* sorts by x0 (first member) */
            end = iv[0][1];
            for (k = 1; k < m; k++) {
                if (iv[k][0] > end) {
                    double gap = iv[k][0] - end;
                    if (gap > best_gap) {
                        best_gap = gap;
                        gx = (iv[k][0] + end) / 2;
                    }
                }
                if (iv[k][1] > end) end = iv[k][1];
            }
        }
        free(iv);
        if (best_gap >= 0.8 * unit) {
            for (i = 0; i < n; i++) {
                if (v[i].x1 <= gx) nleft++;
                else if (v[i].x0 >= gx) nright++;
            }
            if (nleft && nright) {
                /* items crossing the gutter cut the region into bands */
                size_t s = 0, e, nb = 0;
                int any_span = 0;
                for (i = 0; i < n; i++)
                    if (v[i].x0 < gx && v[i].x1 > gx) any_span = 1;
                if (!any_span) {
                    item *tmp = (item *)malloc(n * sizeof *tmp);
                    size_t a = 0, b = nleft;
                    if (!tmp) return -1;
                    for (i = 0; i < n; i++) {
                        if (v[i].x1 <= gx) tmp[a++] = v[i];
                        else tmp[b++] = v[i];
                    }
                    memcpy(v, tmp, n * sizeof *tmp);
                    free(tmp);
                    if (xycut(v, nleft, unit, depth + 1, out)) return -1;
                    return xycut(v + nleft, n - nleft, unit, depth + 1, out);
                }
                /* bands: runs of spanning items, and what lies between */
                while (s < n) {
                    int span = v[s].x0 < gx && v[s].x1 > gx;
                    e = s + 1;
                    while (e < n && ((v[e].x0 < gx && v[e].x1 > gx) == span)) e++;
                    if (s == 0 && e == n) break; /* no progress */
                    if (xycut(v + s, e - s, unit, depth + 1, out)) return -1;
                    nb++;
                    s = e;
                }
                if (nb) return 0;
            }
        }
    }
    /* 2. horizontal cuts at wide vertical gaps */
    {
        size_t s = 0, nb = 0;
        double low = v[0].y0;
        for (i = 1; i <= n; i++) {
            int cut = i == n;
            if (!cut) {
                double gap = low - v[i].y1;
                if (gap > 1.2 * unit) cut = 1;
            }
            if (cut) {
                if (s == 0 && i == n) break;
                if (xycut(v + s, i - s, unit, depth + 1, out)) return -1;
                nb++;
                s = i;
            }
            if (i < n && v[i].y0 < low) low = v[i].y0;
        }
        if (nb) return 0;
    }
leaf:
    for (i = 0; i < n; i++)
        if (item_push(out, v[i])) return -1;
    return item_push(out, sep);
}

/* ------------------------------------------------------------ paragraphs */

typedef struct {
    size_t page;
    double x0, y0, x1, y1;
    size_t off, n;      /* text in para buffer */
    double size;
    size_t nchars, nlines;
    int    bold, mono, italic;
    int    marker, pic; /* pic: 1 picture, 2 table, 3 form field */
    size_t tab;         /* table index (pic 2), widget index (pic 3) */
    size_t mk;          /* bytes of list marker (with its space) just before off */
    double last_x1;
    int    ends_hyphen;
} para;

typedef struct {
    para  *v;
    size_t n, cap;
    ux_buf text;
} paras;

static int para_new(paras *P, const pline *l, const char *src, size_t page)
{
    para *p;
    size_t skip = 0;
    if (P->n == P->cap) {
        size_t nc = P->cap ? P->cap * 2 : 256;
        para *nv = (para *)realloc(P->v, nc * sizeof *nv);
        if (!nv) return -1;
        P->v = nv;
        P->cap = nc;
    }
    p = &P->v[P->n++];
    memset(p, 0, sizeof *p);
    p->page = page;
    p->x0 = l->x0;
    p->y0 = l->y0;
    p->x1 = l->x1;
    p->y1 = l->y1;
    p->size = l->size;
    p->bold = l->bold;
    p->mono = l->mono;
    p->italic = l->italic;
    p->marker = l->marker;
    p->nlines = 1;
    p->nchars = l->nchars;
    p->last_x1 = l->x1;
    if (l->marker == MK_BULLET || l->marker == MK_NUMBER) skip = l->mk_len;
    ux_buf_put(&P->text, src + l->off, l->n); /* the marker stays just before the text */
    p->mk = skip;
    p->off = P->text.n - l->n + skip;
    p->n = l->n - skip;
    return P->text.oom ? -1 : 0;
}

static void para_add(paras *P, const pline *l, const char *src)
{
    para *p = &P->v[P->n - 1];
    const char *s = src + l->off;
    if (p->mono && l->mono) ux_buf_putc(&P->text, '\n');
    else if (p->n >= 2 && P->text.p[P->text.n - 1] == '-' &&
             ((unsigned char)P->text.p[P->text.n - 2] >= 0x80 ||
              ((P->text.p[P->text.n - 2] | 0x20) >= 'a' && (P->text.p[P->text.n - 2] | 0x20) <= 'z')))
        P->text.n--; /* "high-" + "quality" -> "highquality", as docling joins lines */
    else ux_buf_putc(&P->text, ' ');
    ux_buf_put(&P->text, s, l->n);
    p->n = P->text.n - p->off;
    if (l->x0 < p->x0) p->x0 = l->x0;
    if (l->x1 > p->x1) p->x1 = l->x1;
    if (l->y0 < p->y0) p->y0 = l->y0;
    if (l->y1 > p->y1) p->y1 = l->y1;
    p->size = (p->size * (double)p->nchars + l->size * (double)l->nchars) / (double)(p->nchars + l->nchars);
    p->nchars += l->nchars;
    p->nlines++;
    p->bold &= l->bold;
    p->mono &= l->mono;
    p->italic &= l->italic;
    p->last_x1 = l->x1;
}

static int ends_sentence(const char *s, size_t n)
{
    while (n && s[n - 1] == ' ') n--;
    if (!n) return 0;
    return strchr(".!?:;", s[n - 1]) != NULL || (n >= 3 && !memcmp(s + n - 3, "\xE3\x80\x82", 3));
}

static int cmp_item_row(const void *a, const void *b)
{
    const item *x = (const item *)a, *y = (const item *)b;
    if (x->row != y->row) return x->row < y->row ? -1 : 1;
    if (x->rtl) return x->x1 > y->x1 ? -1 : x->x1 < y->x1; /* right to left */
    return x->x0 < y->x0 ? -1 : x->x0 > y->x0;
}

/* Items arrive sorted by top; pieces of one visual row (same baseline)
 * are put in x order so a bullet comes before its text. */
static void order_rows(const layout *L, item *v, size_t n)
{
    size_t i, row = 0;
    double row_base = 0, row_size = 0;
    for (i = 0; i < n; i++) {
        double base = v[i].pic ? v[i].y0 : L->v[v[i].idx].base, size = v[i].pic ? 0 : L->v[v[i].idx].size;
        double tol = 0.3 * (size > row_size ? size : row_size);
        if (i == 0 || v[i].pic || v[i - 1].pic || fabs(base - row_base) > tol) {
            row = i;
            row_base = base;
            row_size = size;
        }
        v[i].row = row;
    }
    for (i = 0; i < n; i++) /* a row is RTL if its first piece is */
        v[i].rtl = !v[v[i].row].pic && L->v[v[v[i].row].idx].rtl;
    qsort(v, n, sizeof *v, cmp_item_row);
}


/* One XY-cut leaf: lines top to bottom (side-by-side pieces in x order). */
/* A table of contents entry: the line ends in leader dots and a page
 * number (digits or roman numerals): "Notices . . . . . vii" */
static int toc_entry(const char *s, size_t n)
{
    size_t e = n, k, dots = 0;
    while (e > 0 && s[e - 1] == ' ') e--;
    k = e;
    while (k > 0 && ((s[k - 1] >= '0' && s[k - 1] <= '9') || strchr("ivxlc", s[k - 1]))) k--;
    if (k == e || e - k > 6 || (k > 0 && s[k - 1] != ' ' && s[k - 1] != '.')) return 0;
    while (k > 0 && (s[k - 1] == '.' || s[k - 1] == ' ' || (unsigned char)s[k - 1] == 0xA0)) dots += s[--k] == '.';
    return dots >= 4;
}

static int leaf_paras(layout *L, paras *P, item *v, size_t n, size_t page)
{
    size_t i;
    double left = 1e30, right = -1e30, *gaps, ld = 0;
    size_t ng = 0;
    const pline *prev = NULL;
    double item_text_x = 0, body = body_size(L);
    int hanging = 0;
    if (!n) return 0;
    order_rows(L, v, n);
    for (i = 0; i < n; i++) {
        if (v[i].pic) continue;
        if (v[i].x0 < left) left = v[i].x0;
        if (v[i].x1 > right) right = v[i].x1;
    }
    {
        /* the column's right edge: lines elsewhere on the page that start
         * at this leaf's left margin may run further than a short leaf */
        size_t first = L->page_first[page - 1], last = page < L->npages ? L->page_first[page] : L->n, k;
        for (k = first; k < last; k++) {
            const pline *q = &L->v[k];
            if (!q->furniture && fabs(q->x0 - left) < 1.5 * q->size && q->x1 > right) right = q->x1;
        }
    }
    /* typical baseline distance in this leaf */
    gaps = (double *)malloc(n * sizeof *gaps);
    if (!gaps) return -1;
    for (i = 1; i < n; i++) {
        const pline *a, *b;
        if (v[i].pic || v[i - 1].pic) continue;
        a = &L->v[v[i - 1].idx];
        b = &L->v[v[i].idx];
        /* leading relative to the font size, so titles and body compare */
        if (a->base - b->base > 0.5 * b->size && a->base - b->base < 3 * b->size && fabs(a->size - b->size) < 0.12 * b->size)
            gaps[ng++] = (a->base - b->base) / b->size;
    }
    if (ng) {
        qsort(gaps, ng, sizeof *gaps, cmp_dbl);
        ld = gaps[ng / 2];
    }
    free(gaps);
    {   /* hanging indent (bibliographies): lines at the margin are mostly
         * single lines followed by indented ones, the reverse of first-line
         * indents */
        size_t runs_left = 0, single_left = 0, run = 0, indented = 0;
        int last = 0; /* 1 margin, 2 indented */
        for (i = 0; i < n; i++) {
            const pline *l;
            int kind;
            if (v[i].pic) { last = 0; run = 0; continue; }
            l = &L->v[v[i].idx];
            if (l->rtl) { hanging = 0; break; }
            if (fabs(l->x0 - left) < 0.5 * l->size) kind = 1;
            else if (l->x0 - left < 4 * l->size) kind = 2;
            else kind = 0;
            if (kind == 2) indented++;
            if (kind != last) {
                if (last == 1) { runs_left++; if (run == 1) single_left++; }
                run = 0;
            }
            run++;
            last = kind;
        }
        if (last == 1) { runs_left++; if (run == 1) single_left++; }
        hanging = runs_left >= 3 && single_left * 5 >= runs_left * 4 && indented >= runs_left / 2;
    }
    for (i = 0; i < n; i++) {
        const pline *l;
        int brk = 0;
        if (v[i].pic) {
            para *p;
            if (P->n == P->cap) {
                size_t nc = P->cap ? P->cap * 2 : 256;
                para *nv = (para *)realloc(P->v, nc * sizeof *nv);
                if (!nv) return -1;
                P->v = nv;
                P->cap = nc;
            }
            p = &P->v[P->n++];
            memset(p, 0, sizeof *p);
            p->pic = v[i].pic;
            p->tab = v[i].idx;
            p->page = page;
            p->x0 = v[i].x0;
            p->y0 = v[i].y0;
            p->x1 = v[i].x1;
            p->y1 = v[i].y1;
            prev = NULL;
            continue;
        }
        l = &L->v[v[i].idx];
        if (!prev) brk = 1;
        else {
            double bd = prev->base - l->base, sz = l->size > prev->size ? l->size : prev->size;
            double vgap = prev->y0 - l->y1;
            const para *cur = &P->v[P->n - 1];
            if (fabs(bd) < 0.3 * sz) {
                /* a piece of the same visual line: join */
                brk = 0;
            } else if (hanging && !l->mono && l->x0 - left > 0.5 * sz && l->x0 - left < 4 * sz) {
                brk = 0; /* indented under an entry: "561. Springer" continues it */
            } else if (l->marker != MK_NONE) brk = 1;
            else if (toc_entry(L->text.p + prev->off, prev->n)) brk = 1; /* one contents entry a paragraph */
            else if (fabs(l->size - prev->size) > 0.12 * sz) brk = 1;
            else if (cur->nlines == 1 && fabs(l->size - prev->size) > 0.06 * sz &&
                     (prev->x1 - prev->x0 < 0.8 * (right - left) || cur->marker == MK_NUMBER || cur->marker == MK_KEEP))
                brk = 1; /* a short line a little larger or smaller: a heading */
            else if (l->bold != prev->bold && (cur->nlines <= 2 || l->bold)) brk = 1;
            else if (l->mono != prev->mono) brk = 1;
            else if (cur->nlines == 1 && l->italic != prev->italic && prev->x1 < right - 4 * sz)
                brk = 1; /* a short italic line before plain text: a run-in heading */
            else if (ld > 0 && bd / sz > ld * 1.3 + 0.1) brk = 1;
            else if (ld <= 0 && vgap > 0.6 * sz) brk = 1;
            else if (bd > 2.2 * sz) brk = 1;
            else if (cur->marker != MK_NONE) {
                /* list item continuation: indented to the item's text */
                if (l->x0 < item_text_x - 0.8 * sz &&
                    (ends_sentence(P->text.p + cur->off, cur->n) || prev->x1 < right - 4 * sz))
                    brk = 1; /* back at the marker column after a finished item */
            } else if (hanging && !l->mono) {
                brk = fabs(l->x0 - left) < 0.5 * sz; /* an entry starts at the margin */
            } else if (l->size >= 1.15 * body && fabs(l->size - prev->size) < 0.03 * sz && l->bold == prev->bold &&
                       bd < 1.6 * sz) {
                brk = 0; /* the next line of a large heading (centred lines are no indent) */
            } else if (!l->rtl && l->x0 - left > 0.9 * sz && fabs(prev->x0 - left) < 0.5 * sz && !l->mono) {
                brk = 1; /* first-line indent */
            } else if (l->rtl && right - l->x1 > 0.9 * sz && fabs(right - prev->x1) < 0.5 * sz) {
                brk = 1; /* first-line indent, right to left */
            } else if (!prev->rtl && prev->x1 < right - 4 * sz && ends_sentence(L->text.p + prev->off, prev->n) && !l->mono) {
                brk = 1; /* short last line */
            } else if (prev->rtl && prev->x0 > left + 4 * sz && ends_sentence(L->text.p + prev->off, prev->n)) {
                brk = 1;
            }
        }
        if (!brk && prev && fabs(prev->base - l->base) < 0.3 * l->size) {
            /* a marker drawn apart from its text: "•" then "text" */
            para *cur = &P->v[P->n - 1];
            const char *ct = P->text.p + cur->off;
            uint32_t cp = 0;
            size_t used = cur->n ? ux_utf8_next((const uint8_t *)ct, cur->n, &cp) : 0;
            int mk = MK_NONE;
            if (cur->nlines == 1 && used == cur->n && is_bullet_cp(cp)) mk = MK_BULLET;
            else if (cur->nlines == 1 && cur->n >= 2 && cur->n <= 4 && (ct[cur->n - 1] == '.' || ct[cur->n - 1] == ')')) {
                size_t q;
                mk = MK_NUMBER;
                for (q = 0; q + 1 < cur->n; q++)
                    if (ct[q] < '0' || ct[q] > '9') mk = MK_NONE;
            }
            if (mk != MK_NONE) {
                P->text.n = cur->off + cur->n; /* keep the marker before the text */
                ux_buf_putc(&P->text, ' ');
                ux_buf_put(&P->text, L->text.p + l->off, l->n);
                cur->mk = cur->n + 1;
                cur->off += cur->mk;
                cur->n = l->n;
                cur->marker = mk;
                cur->nchars = l->nchars;
                cur->bold = l->bold;
                cur->size = l->size;
                if (l->x1 > cur->x1) cur->x1 = l->x1;
                item_text_x = l->x0;
                prev = l;
                continue;
            }
        }
        if (brk) {
            if (para_new(P, l, L->text.p, page)) return -1;
            item_text_x = l->x0;
            if (l->marker != MK_NONE && l->mk_len) {
                /* where the item's text starts: estimate from the marker share */
                item_text_x = l->x0 + (l->x1 - l->x0) * (double)l->mk_len / (double)(l->n ? l->n : 1);
            }
        } else {
            para_add(P, l, L->text.p);
            if (P->text.oom) return -1;
        }
        prev = l;
    }
    return 0;
}

/* ------------------------------------------------------------- classify */


static int is_caption(const char *s, size_t n)
{
    static const char *const pre[] = {"Figure ", "Fig. ", "Table ", "Listing ", "Chart ", NULL};
    int k;
    for (k = 0; pre[k]; k++) {
        size_t m = strlen(pre[k]);
        if (n > m && !memcmp(s, pre[k], m) && s[m] >= '0' && s[m] <= '9') return 1;
    }
    return 0;
}

static int looks_heading(const para *p, const char *s, double body, int numbered)
{
    size_t k, letters = 0;
    if (p->nlines > 3 || p->nchars > 200 || p->nchars < 2) return 0;
    for (k = 0; k < p->n; k++) {
        unsigned char c = (unsigned char)s[k];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80) letters++;
    }
    if (letters < 2) return 0;
    if (is_caption(s, p->n)) return 0;
    if (p->n && s[p->n - 1] == '.' && p->nchars > 60) return 0;
    if (p->n && (s[p->n - 1] == ',' || s[p->n - 1] == ';')) return 0;
    if (p->size >= body * 1.15 && p->nlines <= 3) return 1;
    /* "(1) Title" a little larger than the text: numbered headings only */
    if (numbered && p->size >= body * 1.06 && p->nlines == 1 && p->nchars <= 100 && !ends_sentence(s, p->n)) return 1;
    if (p->bold && p->size >= body * 0.95 && p->nlines <= 2 && p->nchars <= 120 && !ends_sentence(s, p->n)) return 1;
    return 0;
}

/* "4", "4.1", "4.12." then a space and a letter: the bytes of the number */
static size_t section_number(const char *s, size_t n)
{
    size_t k = 0, parts = 0;
    for (;;) {
        size_t d = 0;
        while (k < n && s[k] >= '0' && s[k] <= '9' && d < 3) k++, d++;
        if (!d) return 0;
        parts++;
        if (k < n && s[k] == '.' && parts < 5) {
            k++;
            if (k < n && s[k] >= '0' && s[k] <= '9') continue;
        }
        break;
    }
    if (k + 1 >= n || s[k] != ' ') return 0;
    {
        unsigned char c = (unsigned char)s[k + 1];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80)) return 0;
    }
    return k;
}

/* a one-line numbered section title set apart by weight, slant or size */
static int section_heading(const para *p, const char *s, size_t n, double body)
{
    if (p->nlines != 1 || p->nchars > 100 || !section_number(s, n)) return 0;
    if (s[n - 1] == ',' || s[n - 1] == ';') return 0;
    return p->bold || p->italic || p->size >= body * 1.06;
}

/* a heading that starts a bibliography */
static int refs_heading(const char *s, size_t n)
{
    static const char *const names[] = {"references", "reference", "bibliography", "literature", "literature cited",
                                        "works cited", "literatur", "literaturverzeichnis", "r\xC3\xA9" "f\xC3\xA9" "rences",
                                        "bibliographie", "referencias", "refer\xC3\xAAncias", "\xE5\x8F\x82\xE8\x80\x83\xE6\x96\x87\xE7\x8C\xAE",
                                        "\xEC\xB0\xB8\xEA\xB3\xA0\xEB\xAC\xB8\xED\x97\x8C", NULL};
    char low[64];
    size_t k, m = 0;
    while (n && (s[n - 1] == ' ' || s[n - 1] == ':' || s[n - 1] == '.')) n--;
    {   /* skip a section number */
        size_t q = section_number(s, n);
        if (q) { s += q + 1; n -= q + 1; }
    }
    if (n >= sizeof low) return 0;
    for (k = 0; k < n; k++) {
        char c = s[k];
        low[m++] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    low[m] = 0;
    for (k = 0; names[k]; k++)
        if (!strcmp(low, names[k])) return 1;
    return 0;
}

/* ---------------------------------------------------------- form fields */

/* The printed text that names each widget: for a check box the line just
 * right of it on its row (else just left), for a text field the line just
 * left of it on its row (else just above it). A line names one widget. */
static void field_keys(layout *L)
{
    size_t k, pno;
    for (k = 0; k < L->ann.nw; k++) {
        pdf_widget *w = &L->ann.w[k];
        size_t first, last, i, best = (size_t)-1, pass;
        double wh = w->y1 - w->y0;
        pno = w->page;
        if (!pno || pno > L->npages) continue;
        first = L->page_first[pno - 1];
        last = pno < L->npages ? L->page_first[pno] : L->n;
        for (pass = 0; pass < 3 && best == (size_t)-1; pass++) {
            /* check box: right, left; text field: left, above */
            int side = w->type == PDF_FIELD_CHECK ? (pass == 0 ? 1 : pass == 1 ? -1 : 0) : (pass == 0 ? -1 : pass == 1 ? 2 : 0);
            double bestd = 1e30;
            if (!side) break;
            for (i = first; i < last; i++) {
                const pline *l = &L->v[i];
                double lh = l->y1 - l->y0, mh = fmin(lh, wh), ov, d;
                if (l->furniture || l->field) continue;
                if (side == 2) { /* above, overlapping it across */
                    d = l->y0 - w->y1;
                    if (d < -0.3 * lh || d > 1.5 * lh || l->x1 <= w->x0 || l->x0 >= w->x1) continue;
                } else {
                    ov = fmin(l->y1, w->y1) - fmax(l->y0, w->y0);
                    if (mh <= 0 || ov < 0.4 * mh) continue;
                    d = side > 0 ? l->x0 - w->x1 : w->x0 - l->x1;
                    if (d < -2 || d > 4 * fmax(lh, l->size)) continue;
                }
                if (d < bestd) {
                    bestd = d;
                    best = i;
                }
            }
        }
        if (best != (size_t)-1) {
            w->key = best;
            L->v[best].field = k + 1;
        }
    }
}

/* the link whose box covers most of a paragraph's (60% at least), or NULL */
static const pdf_link *para_link(const layout *L, const para *p)
{
    size_t k;
    double area = (p->x1 - p->x0) * (p->y1 - p->y0);
    const pdf_link *best = NULL;
    double bo = 0;
    if (area <= 0) return NULL;
    for (k = 0; k < L->ann.nl; k++) {
        const pdf_link *l = &L->ann.l[k];
        double ix, iy;
        if (l->page != p->page) continue;
        ix = fmin(l->x1, p->x1) - fmax(l->x0, p->x0);
        iy = fmin(l->y1, p->y1) - fmax(l->y0, p->y0);
        if (ix > 0 && iy > 0 && ix * iy >= 0.6 * area && ix * iy > bo) {
            bo = ix * iy;
            best = l;
        }
    }
    return best;
}

static void set_box(ux_block *b, const layout *L, size_t page, double x0, double y0, double x1, double y1)
{
    double bb[4] = {x0, y0, x1, y1};
    size_t pi = page - 1;
    if (L->turn[pi]) turn_box(L->turn[pi], L->dw[pi], L->dh[pi], bb, 1);
    b->prov.page = page;
    b->prov.has_bbox = 1;
    b->prov.l = bb[0];
    b->prov.b = bb[1];
    b->prov.r = bb[2];
    b->prov.t = bb[3];
}

/* a form field: its item in the current region (made when there is none) */
static int emit_field(ux_doc *doc, const layout *L, const para *p, ux_block **region)
{
    const pdf_widget *w = &L->ann.w[p->tab];
    ux_block *it, *v;
    if (!*region) {
        ux_block *r = ux_doc_new_block(doc, UX_GROUP);
        if (!r) return UX_E_NOMEM;
        r->level = UX_GROUP_FIELD_REGION;
        set_box(r, L, w->page, w->x0, w->y0, w->x1, w->y1);
        ux_doc_push(doc, r);
        *region = r;
    } else if ((*region)->prov.page == w->page) { /* the region covers its widgets */
        ux_block *r = *region;
        r->prov.l = fmin(r->prov.l, w->x0);
        r->prov.b = fmin(r->prov.b, w->y0);
        r->prov.r = fmax(r->prov.r, w->x1);
        r->prov.t = fmax(r->prov.t, w->y1);
    }
    it = ux_doc_new_block(doc, UX_GROUP);
    if (!it) return UX_E_NOMEM;
    it->level = UX_GROUP_FIELD_ITEM;
    it->parent = *region;
    ux_doc_push(doc, it);
    if (w->key != (size_t)-1) {
        const pline *l = &L->v[w->key];
        ux_block *kb = ux_doc_add_text(doc, UX_PARAGRAPH, 6, L->text.p + l->off, l->n);
        if (!kb) return UX_E_NOMEM;
        kb->parent = it;
        set_box(kb, L, w->page, l->x0, l->y0, l->x1, l->y1);
    }
    v = ux_doc_add_text(doc, UX_PARAGRAPH, 7, L->ann.text.p + w->off, w->len);
    if (!v) return UX_E_NOMEM;
    v->parent = it;
    v->ordered = 1; /* fillable */
    v->orig = ux_doc_str(doc, L->ann.text.p + w->ooff, w->olen);
    if (!v->orig.p) return UX_E_NOMEM;
    set_box(v, L, w->page, w->x0, w->y0, w->x1, w->y1);
    if (w->type == PDF_FIELD_CHECK) { /* the check box, under the value */
        ux_block *cb = ux_doc_add_text(doc, UX_PARAGRAPH, w->on ? 3 : 2, "", 0);
        if (!cb) return UX_E_NOMEM;
        cb->parent = v;
    }
    return 0;
}

/* ------------------------------------------------------------ the parser */

static int emit(ux_doc *doc, const layout *L, const paras *P)
{
    size_t i, page = 0;
    double body = body_size(L);
    unsigned list_id = 0;
    int last_list = 0, in_refs = 0;
    ux_block *region = NULL; /* the form fields being emitted */
    for (i = 0; i < P->n; i++) {
        const para *p = &P->v[i];
        const char *s = P->text.p + p->off;
        ux_block *b;
        while (page && p->page > page) { /* page boundaries */
            ux_block *pb = ux_doc_new_block(doc, UX_PAGEBREAK);
            if (!pb) return UX_E_NOMEM;
            ux_doc_push(doc, pb);
            page++;
        }
        page = p->page;
        if (p->pic == 3) { /* consecutive form fields share a region */
            if (emit_field(doc, L, p, &region)) return UX_E_NOMEM;
            last_list = 0;
            continue;
        }
        region = NULL;
        if (p->pic == 2) {
            const pdf_table *tb = &L->tabs.v[p->tab];
            size_t c;
            b = ux_doc_new_block(doc, UX_TABLE);
            if (!b) return UX_E_NOMEM;
            if (!ux_doc_table_alloc(b, doc, tb->rows, tb->cols)) return UX_E_NOMEM;
            for (c = 0; c < tb->rows * tb->cols; c++) {
                b->cells[c] = ux_doc_str(doc, L->tabs.text.p + tb->off[c], tb->len[c]);
                if (!b->cells[c].p) return UX_E_NOMEM;
            }
            b->header_rows = tb->header_rows;
            if (tb->n_merges) {
                b->merges = (ux_range *)ux_arena_alloc(&doc->arena, tb->n_merges * sizeof *b->merges);
                if (!b->merges) return UX_E_NOMEM;
                memcpy(b->merges, tb->merges, tb->n_merges * sizeof *b->merges);
                b->n_merges = tb->n_merges;
            }
            ux_doc_push(doc, b);
            last_list = 0;
        } else if (p->pic) {
            b = ux_doc_new_block(doc, UX_PICTURE);
            if (!b) return UX_E_NOMEM;
            ux_doc_push(doc, b);
            last_list = 0;
        } else if (p->mono && p->nlines >= 2) {
            b = ux_doc_add_text(doc, UX_CODE, 0, s, p->n);
            last_list = 0;
        } else if (((p->marker == MK_NUMBER || p->marker == MK_KEEP) && p->nlines == 1 && looks_heading(p, s, body, 1)) ||
                   section_heading(p, s - p->mk, p->n + p->mk, body)) { /* "1. Introduction": a numbered heading */
            b = ux_doc_add_text(doc, UX_HEADING, 2, s - p->mk, p->n + p->mk);
            last_list = 0;
        } else if (p->marker == MK_BULLET || p->marker == MK_NUMBER || p->marker == MK_KEEP) {
            int ordered = p->marker == MK_NUMBER;
            if (!last_list || last_list != (ordered ? 2 : 1)) list_id = ux_doc_new_list(doc);
            b = ux_doc_add_text(doc, UX_LIST_ITEM, 0, s, p->n);
            if (b) {
                b->ordered = ordered;
                b->list_id = list_id;
            }
            last_list = ordered ? 2 : 1;
        } else if (looks_heading(p, s, body, 0)) {
            b = ux_doc_add_text(doc, UX_HEADING, 2, s, p->n);
            last_list = 0;
        } else if (in_refs) { /* a bibliography entry: a list item, as docling's model has it */
            if (last_list != 1) list_id = ux_doc_new_list(doc);
            b = ux_doc_add_text(doc, UX_LIST_ITEM, 0, s, p->n);
            if (b) b->list_id = list_id;
            last_list = 1;
        } else {
            b = ux_doc_add_text(doc, UX_PARAGRAPH, 0, s, p->n);
            last_list = 0;
        }
        if (!b) return UX_E_NOMEM;
        if (b->kind == UX_HEADING) in_refs = refs_heading(b->text.p, b->text.n);
        if (!p->pic && b->text.n) { /* a link over the paragraph: its target */
            const pdf_link *lk = para_link(L, p);
            if (lk) {
                ux_buf u;
                ux_buf_init(&u);
                ux_url_normalize(&u, L->ann.text.p + lk->off, lk->len);
                b->spans = (ux_span *)ux_arena_alloc(&doc->arena, sizeof *b->spans);
                if (!b->spans || u.oom) {
                    ux_buf_free(&u);
                    return UX_E_NOMEM;
                }
                b->spans[0].start = 0;
                b->spans[0].len = b->text.n;
                b->spans[0].fmt = 0;
                b->spans[0].href = ux_doc_str(doc, u.p ? u.p : "", u.n);
                b->n_spans = b->spans[0].href.p ? 1 : 0;
                ux_buf_free(&u);
            }
        }
        b->prov.page = p->page;
        b->prov.has_bbox = 1;
        {
            double bb[4] = {p->x0, p->y0, p->x1, p->y1};
            size_t pi = p->page - 1;
            if (L->turn[pi]) turn_box(L->turn[pi], L->dw[pi], L->dh[pi], bb, 1);
            b->prov.l = bb[0];
            b->prov.b = bb[1];
            b->prov.r = bb[2];
            b->prov.t = bb[3];
        }
    }
    return 0;
}

/* ------------------------------------------------------ unruled tables */

/* Tables drawn without rules: rows of text pieces (a line split at wide
 * gaps) that keep to the same columns. A block grows downward from a row
 * of two or more pieces while each further row either fits the columns
 * found so far (no piece bridges two of them) or is a short line under
 * the first column (a wrapped label). It is a table when it has three
 * columns or more, two rows or more, and short cells, most of them data
 * (numbers, ticks, codes) rather than words. */

#define UT_MAXCOL 24

typedef struct {
    size_t a, b;      /* lines ix[a..b) left to right */
    double top, bot;
} ut_row;

static const layout *g_lay; /* qsort context (single-threaded use) */

static int cmp_line_rowkey(const void *a, const void *b)
{
    const pline *x = &g_lay->v[*(const size_t *)a], *y = &g_lay->v[*(const size_t *)b];
    double cx = (x->y0 + x->y1) / 2, cy = (y->y0 + y->y1) / 2;
    if (cx != cy) return cx > cy ? -1 : 1;
    return x->x0 < y->x0 ? -1 : x->x0 > y->x0;
}

static int cmp_line_x(const void *a, const void *b)
{
    const pline *x = &g_lay->v[*(const size_t *)a], *y = &g_lay->v[*(const size_t *)b];
    return x->x0 < y->x0 ? -1 : x->x0 > y->x0;
}

static int line_has_digit(const layout *L, const pline *l)
{
    size_t k;
    for (k = 0; k < l->n; k++)
        if (L->text.p[l->off + k] >= '0' && L->text.p[l->off + k] <= '9') return 1;
    return 0;
}

/* only a number: digits and signs, no letters */
static int line_numeric(const layout *L, const pline *l)
{
    size_t k;
    int dig = 0;
    for (k = 0; k < l->n; k++) {
        unsigned char c = (unsigned char)L->text.p[l->off + k];
        if (c >= '0' && c <= '9') dig = 1;
        else if (!strchr(" .,%+-()$/", c) && c < 0x80) return 0;
        else if (c >= 0x80 && c != 0xE2 && c != 0x88 && c != 0x92 && c != 0x82 && c != 0xAC) return 0; /* − € */
    }
    return dig;
}

/* one or two letters or signs: OCR specks, figure labels */
static int line_tiny(const layout *L, const pline *l) { return l->nchars <= 2 && !line_has_digit(L, l); }

static int ut_col_of(const double (*cols)[2], size_t ncols, const pline *l)
{
    size_t c;
    int hit = -1;
    for (c = 0; c < ncols; c++)
        if (l->x0 < cols[c][1] - 1 && l->x1 > cols[c][0] + 1) {
            if (hit >= 0) return -2; /* bridges two columns */
            hit = (int)c;
        }
    return hit;
}

static int ut_add_col(double (*cols)[2], size_t *ncols, const pline *l)
{
    size_t c, k;
    int hit = ut_col_of((const double(*)[2])cols, *ncols, l);
    if (hit == -2) return -1;
    if (hit >= 0) {
        if (l->x0 < cols[hit][0]) cols[hit][0] = l->x0;
        if (l->x1 > cols[hit][1]) cols[hit][1] = l->x1;
        return 0;
    }
    if (*ncols == UT_MAXCOL) return -1;
    for (c = 0; c < *ncols && cols[c][0] < l->x0; c++) ;
    for (k = *ncols; k > c; k--) memcpy(cols[k], cols[k - 1], sizeof cols[k]);
    cols[c][0] = l->x0;
    cols[c][1] = l->x1;
    (*ncols)++;
    return 0;
}

/* letters of any script (ASCII letters, or any non-ASCII character but
 * common signs: ticks, crosses, dashes, bullets) */
static int cell_has_letter(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) return 1;
        if (c >= 0xC0) {
            uint32_t cp = c >= 0xF0 ? 0x10000 : c >= 0xE0 ? (uint32_t)(c & 0x0F) << 12 : (uint32_t)(c & 0x1F) << 6;
            if (c >= 0xE0 && c < 0xF0 && i + 2 < n) cp |= ((uint32_t)(s[i + 1] & 0x3F) << 6) | (uint32_t)(s[i + 2] & 0x3F);
            else if (c < 0xE0 && i + 1 < n) cp |= (uint32_t)(s[i + 1] & 0x3F);
            if (!(cp >= 0x2000 && cp < 0x2BFF) && cp != 0xD7 && cp != 0xB7 && cp != 0xB1) return 1;
        }
    }
    return 0;
}

/* try a table made of rows[s..e): 1 = made, 0 = not a table, -1 = no memory */
static int ut_make(layout *L, size_t page, const size_t *ix, const ut_row *rows, size_t s, size_t e,
                   const unsigned char *cont, double (*cols)[2], size_t ncols)
{
    size_t nmain = 0, r, c, i, filled = 0, chars = 0, body = 0, data = 0, base = rows[s].a;
    size_t *rowmap = NULL, *coff = NULL, *clen = NULL, *cch = NULL, nkeep = 0, keep[UT_MAXCOL], nrk = 0, *rkeep = NULL;
    unsigned char drop[UT_MAXCOL];
    int *col = NULL, rc = 0, words2 = 0;
    ux_buf tmp;
    pdf_table t;
    ux_buf_init(&tmp);
    for (r = s; r < e; r++) nmain += !cont[r - s];
    if (nmain < 2 || ncols < 2) return 0;
    col = (int *)malloc((rows[e - 1].b - base + 1) * sizeof *col);
    rowmap = (size_t *)malloc((e - s) * sizeof *rowmap);
    coff = (size_t *)calloc(nmain * ncols, sizeof *coff);
    clen = (size_t *)calloc(nmain * ncols, sizeof *clen);
    cch = (size_t *)calloc(nmain * ncols, sizeof *cch);
    rkeep = (size_t *)malloc(nmain * sizeof *rkeep);
    if (!col || !rowmap || !coff || !clen || !cch || !rkeep) { rc = -1; goto out; }
    { /* rows: a row of cells and the wrapped lines under it (header lines above the first) */
        size_t m = (size_t)-1;
        for (r = s; r < e; r++) {
            if (!cont[r - s]) m++;
            rowmap[r - s] = m == (size_t)-1 ? 0 : m;
        }
    }
    for (r = s; r < e; r++)
        for (i = rows[r].a; i < rows[r].b; i++)
            col[i - base] = cont[r - s] == 2 ? -1 : ut_col_of((const double(*)[2])cols, ncols, &L->v[ix[i]]);
    /* cell texts, top down */
    for (r = 0; r < nmain; r++)
        for (c = 0; c < ncols; c++) {
            size_t start = tmp.n, rr;
            for (rr = s; rr < e; rr++) {
                if (rowmap[rr - s] != r) continue;
                for (i = rows[rr].a; i < rows[rr].b; i++) {
                    const pline *l = &L->v[ix[i]];
                    if (col[i - base] != (int)c) continue;
                    if (tmp.n > start) ux_buf_putc(&tmp, ' ');
                    ux_buf_put(&tmp, L->text.p + l->off, l->n);
                    cch[r * ncols + c] += l->nchars;
                }
            }
            coff[r * ncols + c] = start;
            clen[r * ncols + c] = tmp.n - start;
        }
    if (tmp.oom) { rc = -1; goto out; }
    /* columns to drop: stray specks (short, all different, few digits),
     * and at either edge a column of sentences (the body text beside) */
    for (c = 0; c < ncols; c++) {
        size_t f = 0, ch = 0, mx = 0, dig = 0, distinct = 0;
        for (r = 0; r < nmain; r++) {
            size_t q = r * ncols + c, k, z;
            if (!clen[q]) continue;
            f++;
            ch += cch[q];
            if (cch[q] > mx) mx = cch[q];
            for (z = 0; z < clen[q]; z++)
                if (tmp.p[coff[q] + z] >= '0' && tmp.p[coff[q] + z] <= '9') break;
            dig += z < clen[q];
            for (k = 0; k < r; k++) {
                size_t p2 = k * ncols + c;
                if (clen[p2] == clen[q] && !memcmp(tmp.p + coff[p2], tmp.p + coff[q], clen[q])) break;
            }
            distinct += k == r;
        }
        drop[c] = !f || (f <= 1 ? ch <= 3 : (ch <= 3 * f && mx <= 4 && distinct * 4 >= f * 3 && dig * 2 < f));
        cch[c] = f ? ch / f : 0; /* reuse: mean characters (row 0 is read already) */
    }
    for (c = 0; c < ncols && (drop[c] || cch[c] > 30); c++) drop[c] = 1;
    for (c = ncols; c > 0 && (drop[c - 1] || cch[c - 1] > 30); c--) drop[c - 1] = 1;
    for (c = 0; c < ncols; c++)
        if (!drop[c]) keep[nkeep++] = c;
    if (nkeep < 3 && (nkeep < 2 || ncols != 2)) goto out;
    if (nkeep == 2) { /* two columns: labels and short values, mostly numbers, a clear gutter between;
                       * or words under a bold header */
        size_t nb = 0, num = 0, lab = 0, ch0 = 0, ch1 = 0, paren = 0, lower = 0;
        double gap = cols[1][0] - cols[0][1], vx = 1e30;
        int hb = 1, bb = 1, flush = 1;
        if (nmain < 3 || gap < 1.5 * body_size(L)) goto out;
        for (r = s; r < e; r++) /* the header row bold, the body not */
            for (i = rows[r].a; i < rows[r].b; i++) {
                const pline *l = &L->v[ix[i]];
                if (col[i - base] < 0) continue;
                if (rowmap[r - s] == 0 && !cont[r - s]) hb &= l->bold;
                else if (rowmap[r - s] > 0) bb &= l->bold;
                if (col[i - base] == 1 && rowmap[r - s] > 0 && l->x0 < vx) vx = l->x0;
                if (col[i - base] == 0 && !cont[r - s] && rowmap[r - s] > 0) {
                    unsigned char c0 = (unsigned char)L->text.p[l->off];
                    lower += c0 >= 'a' && c0 <= 'z';
                }
            }
        for (r = s; r < e; r++) /* values flush left */
            for (i = rows[r].a; i < rows[r].b; i++)
                if (col[i - base] == 1 && rowmap[r - s] > 0 && L->v[ix[i]].x0 - vx > 1.5) flush = 0;
        for (r = 1; r < nmain; r++) {
            size_t q0 = r * ncols, q1 = r * ncols + 1, z;
            const char *v = tmp.p + coff[q1];
            if (!clen[q0] || !clen[q1]) goto out;
            nb++;
            ch0 += clen[q0];
            ch1 += clen[q1];
            for (z = 0; z < clen[q1] && !(v[z] >= '0' && v[z] <= '9'); z++) ;
            num += z < clen[q1];
            lab += cell_has_letter(tmp.p + coff[q0], clen[q0]);
            paren += v[0] == '(' && v[clen[q1] - 1] == ')'; /* equation numbers */
        }
        if (lab * 10 < nb * 8 || paren * 2 >= nb || ch0 > 25 * nb) goto out;
        if (num * 10 < nb * 8 || ch1 > 15 * nb) { /* words */
            if (nb < 3 || !hb || bb || !flush || lower || ch1 > 30 * nb) goto out;
            words2 = 1;
        }
    }
    /* rows: those left with no cell go (lines of the dropped columns) */
    for (r = 0; r < nmain; r++) {
        size_t f = 0;
        for (c = 0; c < nkeep; c++) f += clen[r * ncols + keep[c]] > 0;
        if (!f) continue;
        if (f < 2) goto out; /* every row has two cells or more */
        rkeep[nrk++] = r;
        for (c = 0; c < nkeep; c++) {
            size_t q = r * ncols + keep[c];
            if (!clen[q]) continue;
            filled++;
            /* characters: recount from the text (cch was reused) */
            {
                size_t z;
                for (z = 0; z < clen[q]; z++)
                    if (((unsigned char)tmp.p[coff[q] + z] & 0xC0) != 0x80) chars++;
            }
            if (nrk > 1 && c > 0) {
                size_t z;
                int dg = 0, nch = 0;
                for (z = 0; z < clen[q]; z++) {
                    if (tmp.p[coff[q] + z] >= '0' && tmp.p[coff[q] + z] <= '9') dg = 1;
                    if (((unsigned char)tmp.p[coff[q] + z] & 0xC0) != 0x80) nch++;
                }
                body++;
                if (dg || (nch <= 3 && !cell_has_letter(tmp.p + coff[q], clen[q]))) data++;
                else if (nch <= 4 && clen[q] <= 4) data++; /* codes: PNG, PDF, Yes */
            }
        }
    }
    if (nrk < 2) goto out;
    if (chars > (words2 ? 30 : 22) * filled) goto out; /* sentences, not cells */
    { /* equations (cells ending in an operator) and lists side by side */
        size_t ops = 0, marked = 0, nl = 0;
        for (r = 0; r < nrk; r++)
            for (c = 0; c < nkeep; c++) {
                size_t q = rkeep[r] * ncols + keep[c];
                const unsigned char *t2 = (const unsigned char *)tmp.p + coff[q];
                size_t n2 = clen[q];
                if (!n2) continue;
                if (strchr("+=-*/", t2[n2 - 1]) ||
                    (n2 >= 2 && t2[n2 - 2] == 0xC2 && t2[n2 - 1] == 0xB7) ||                       /* · */
                    (n2 >= 3 && t2[n2 - 3] == 0xE2 && t2[n2 - 2] == 0x88 && t2[n2 - 1] == 0x92) || /* − */
                    (n2 >= 2 && t2[n2 - 2] == 0xC3 && t2[n2 - 1] == 0x97))                         /* × */
                    ops++;
            }
        for (i = base; i < rows[e - 1].b; i++) {
            int k = col[i - base];
            if (k < 0 || drop[k]) continue;
            nl++;
            marked += L->v[ix[i]].marker != MK_NONE;
        }
        if (ops * 4 >= filled || marked * 2 >= nl) goto out;
    }
    /* mostly filled; a header and one row nearly full */
    if (filled * 5 < nrk * nkeep * 3 || (nrk == 2 && filled + 1 < 2 * nkeep)) goto out;
    { /* the cells of a row share a baseline (labels of a chart do not), and
       * the text is not much smaller than the body's (a figure's) */
        size_t aligned = 0, rr, nsz = 0;
        double ssum = 0;
        for (rr = s; rr < e; rr++) {
            double lo = 1e30, hi = -1e30, hh = 0;
            if (cont[rr - s]) continue;
            for (i = rows[rr].a; i < rows[rr].b; i++) {
                const pline *l = &L->v[ix[i]];
                int k = col[i - base];
                if (k < 0 || drop[k]) continue;
                ssum += l->size;
                nsz++;
                if ((size_t)k == keep[0]) continue; /* labels wrap; values keep to the line */
                if (l->y0 < lo) lo = l->y0;
                if (l->y0 > hi) hi = l->y0;
                if (l->y1 - l->y0 > hh) hh = l->y1 - l->y0;
            }
            if (hi >= lo && hi - lo <= 0.2 * hh) aligned++;
        }
        if (aligned * 10 < nrk * 7) goto out;
        if (nsz && ssum / (double)nsz < 0.7 * body_size(L)) goto out;
    }
    if (!body) goto out;
    if (data * 2 < body && !words2) { /* words: only with five rows or more, every column flush left or right */
        size_t kc, ntl = 0, lower = 0, hyph = 0;
        if (nrk < 5) goto out;
        for (i = base; i < rows[e - 1].b; i++) { /* running text: lines go on in lowercase, words break */
            const pline *l = &L->v[ix[i]];
            const char *t2 = L->text.p + l->off;
            if (col[i - base] < 0 || drop[col[i - base]]) continue;
            ntl++;
            if (t2[0] >= 'a' && t2[0] <= 'z') lower++;
            if (l->n >= 2 && t2[l->n - 1] == '-' && t2[l->n - 2] != ' ') hyph++;
        }
        if (lower * 10 >= ntl * 3 || hyph * 20 >= ntl) goto out;
        for (kc = 1; kc < nkeep; kc++) {
            double lo = 1e30, hi = -1e30;
            size_t nl = 0, al = 0, ar = 0;
            for (i = base; i < rows[e - 1].b; i++)
                if (col[i - base] == (int)keep[kc]) {
                    const pline *l = &L->v[ix[i]];
                    if (l->x0 < lo) lo = l->x0;
                    if (l->x1 > hi) hi = l->x1;
                }
            for (i = base; i < rows[e - 1].b; i++)
                if (col[i - base] == (int)keep[kc]) {
                    const pline *l = &L->v[ix[i]];
                    nl++;
                    al += l->x0 - lo <= 1.5;
                    ar += hi - l->x1 <= 1.5;
                }
            if (!nl || (al * 10 < nl * 9 && ar * 10 < nl * 9)) goto out;
        }
    }
    /* emit */
    memset(&t, 0, sizeof t);
    t.page = page;
    t.rows = nrk;
    t.cols = nkeep;
    t.x0 = t.y0 = 1e30;
    t.x1 = t.y1 = -1e30;
    t.off = (size_t *)calloc(nrk * nkeep, sizeof *t.off);
    t.len = (size_t *)calloc(nrk * nkeep, sizeof *t.len);
    if (!t.off || !t.len) {
        free(t.off);
        free(t.len);
        rc = -1;
        goto out;
    }
    {
        int head_digit = 0, body_digit = 0;
        for (r = 0; r < nrk; r++)
            for (c = 0; c < nkeep; c++) {
                size_t q = rkeep[r] * ncols + keep[c], z;
                t.off[r * nkeep + c] = L->tabs.text.n;
                t.len[r * nkeep + c] = clen[q];
                ux_buf_put(&L->tabs.text, tmp.p + coff[q], clen[q]);
                for (z = 0; z < clen[q]; z++)
                    if (tmp.p[coff[q] + z] >= '0' && tmp.p[coff[q] + z] <= '9') {
                        if (r == 0) head_digit = 1;
                        else body_digit = 1;
                    }
            }
        { /* or a bold first row over a body that is not */
            int hb = 1, bb = 1, rr;
            for (i = base; i < rows[e - 1].b; i++) {
                const pline *l = &L->v[ix[i]];
                size_t ri;
                if (col[i - base] < 0 || drop[col[i - base]]) continue;
                for (rr = (int)s; rr < (int)e && !(i >= rows[rr].a && i < rows[rr].b); rr++) ;
                ri = rowmap[(size_t)rr - s];
                if (ri == rkeep[0]) hb &= l->bold;
                else bb &= l->bold;
            }
            t.header_rows = (!head_digit && body_digit) || (hb && !bb) ? 1 : 0;
        }
        { /* a row label spans the rows under it with an empty first cell (rows of values) */
            size_t r0 = t.header_rows, nm = 0;
            ux_range *mg = (ux_range *)malloc((nrk + 1) * sizeof *mg);
            if (!mg) {
                free(t.off);
                free(t.len);
                rc = -1;
                goto out;
            }
            while (r0 < nrk) {
                size_t r1 = r0;
                if (t.len[r0 * nkeep])
                    while (r1 + 1 < nrk && !t.len[(r1 + 1) * nkeep]) r1++;
                if (r1 > r0) {
                    for (r = r0 + 1; r <= r1; r++) {
                        t.off[r * nkeep] = t.off[r0 * nkeep];
                        t.len[r * nkeep] = t.len[r0 * nkeep];
                    }
                    mg[nm].r0 = r0, mg[nm].r1 = r1, mg[nm].c0 = mg[nm].c1 = 0;
                    nm++;
                }
                r0 = r1 + 1;
            }
            if (nm) t.merges = mg, t.n_merges = nm;
            else free(mg);
        }
    }
    for (i = base; i < rows[e - 1].b; i++) { /* the lines in kept cells are the table's */
        pline *l = &L->v[ix[i]];
        size_t rr;
        if (col[i - base] < 0 || drop[col[i - base]]) continue;
        for (rr = s; rr < e && !(i >= rows[rr].a && i < rows[rr].b); rr++) ;
        for (r = 0; r < nrk && rkeep[r] != rowmap[rr - s]; r++) ;
        if (r == nrk) continue;
        if (l->x0 < t.x0) t.x0 = l->x0;
        if (l->y0 < t.y0) t.y0 = l->y0;
        if (l->x1 > t.x1) t.x1 = l->x1;
        if (l->y1 > t.y1) t.y1 = l->y1;
        l->intab = 1;
    }
    if (L->tabs.n == L->tabs.cap) {
        size_t nc = L->tabs.cap ? L->tabs.cap * 2 : 8;
        pdf_table *nv = (pdf_table *)realloc(L->tabs.v, nc * sizeof *nv);
        if (!nv) {
            free(t.off);
            free(t.len);
            free(t.merges);
            rc = -1;
            goto out;
        }
        L->tabs.v = nv;
        L->tabs.cap = nc;
    }
    L->tabs.v[L->tabs.n++] = t;
    rc = L->tabs.text.oom ? -1 : 1;
out:
    free(col);
    free(rowmap);
    free(coff);
    free(clen);
    free(cch);
    free(rkeep);
    ux_buf_free(&tmp);
    return rc;
}

static int unruled_tables(layout *L, size_t page, size_t first, size_t last, const item *pics, size_t npics)
{
    size_t *ix = NULL, n = 0, i, k, nrows = 0, s;
    ut_row *rows = NULL;
    unsigned char *cont = NULL;
    int rc = 0;
    if (L->turn[page - 1] || last <= first) return 0;
    ix = (size_t *)malloc((last - first) * sizeof *ix);
    rows = (ut_row *)malloc((last - first) * sizeof *rows);
    cont = (unsigned char *)malloc(last - first);
    if (!ix || !rows || !cont) { rc = -1; goto out; }
    for (i = first; i < last; i++) {
        const pline *l = &L->v[i];
        double cx = (l->x0 + l->x1) / 2, cy = (l->y0 + l->y1) / 2;
        if (l->furniture || l->intab || l->infig || l->field) continue;
        for (k = 0; k < npics; k++)
            if (pics[k].pic == 1 && cx > pics[k].x0 && cx < pics[k].x1 && cy > pics[k].y0 && cy < pics[k].y1) break;
        if (k < npics) continue;
        ix[n++] = i;
    }
    if (n < 6) goto out;
    g_lay = L;
    qsort(ix, n, sizeof *ix, cmp_line_rowkey);
    /* rows: lines whose middles are level */
    for (i = 0; i < n;) {
        const pline *f = &L->v[ix[i]];
        double fh = f->y1 - f->y0;
        ut_row *w = &rows[nrows++];
        w->a = i;
        w->top = f->y1;
        w->bot = f->y0;
        for (i++; i < n; i++) {
            const pline *l = &L->v[ix[i]];
            double h = l->y1 - l->y0;
            double ov = (l->y1 < f->y1 ? l->y1 : f->y1) - (l->y0 > f->y0 ? l->y0 : f->y0);
            if (ov < 0.6 * (h < fh ? h : fh)) break;
            if (l->y1 > w->top) w->top = l->y1;
            if (l->y0 < w->bot) w->bot = l->y0;
        }
        w->b = i;
        qsort(ix + w->a, w->b - w->a, sizeof *ix, cmp_line_x);
    }
    for (s = 0; s < nrows;) {
        double cols[UT_MAXCOL][2], h = rows[s].top - rows[s].bot, prevbot = rows[s].bot;
        size_t ncols = 0, e, big = 0;
        for (i = rows[s].a; i < rows[s].b; i++) big += !line_tiny(L, &L->v[ix[i]]);
        if (big < 2) { s++; continue; }
        for (i = rows[s].a; i < rows[s].b; i++)
            if (!line_tiny(L, &L->v[ix[i]]) && ut_add_col(cols, &ncols, &L->v[ix[i]])) break;
        if (i < rows[s].b) { s++; continue; }
        cont[0] = 0;
        for (e = s + 1; e < nrows; e++) {
            const ut_row *w = &rows[e];
            double gap = prevbot - w->top, save[UT_MAXCOL][2];
            size_t nb = 0, savedn = ncols, one = (size_t)-1;
            int outside = 1;
            for (i = w->a; i < w->b; i++) {
                const pline *l = &L->v[ix[i]];
                if (line_tiny(L, l)) continue;
                nb++, one = i;
                if (l->x1 > cols[0][0] - l->size && l->x0 < cols[ncols - 1][1] + l->size) outside = 0;
            }
            if (nb && outside) { /* text beside the table (the other page column) */
                cont[e - s] = 2;
                continue;
            }
            if (nb && gap <= 0.6 * h) {
                /* the wrapped text of the row above: nothing in the first
                 * column, or a line indented there; a row of numbers is a row */
                int fits = 1, numeric = 1, in0 = 0, indented = 0;
                for (i = w->a; i < w->b; i++) {
                    const pline *l = &L->v[ix[i]];
                    int kc;
                    if (line_tiny(L, l)) continue;
                    kc = ut_col_of((const double(*)[2])cols, ncols, l);
                    if (kc < 0) fits = 0;
                    else if (kc == 0) {
                        in0 = 1;
                        if (l->x0 > cols[0][0] + 0.4 * l->size) indented = 1;
                    } else if (!line_numeric(L, l)) numeric = 0;
                }
                if (fits && (!in0 || indented) && !numeric) {
                    cont[e - s] = 1;
                    prevbot = w->bot;
                    continue;
                }
            }
            if (nb >= 2) {
                if (gap > 1.2 * h) break;
                memcpy(save, cols, sizeof cols);
                for (i = w->a; i < w->b; i++) {
                    const pline *l = &L->v[ix[i]];
                    if (!line_tiny(L, l) && ut_add_col(cols, &ncols, l)) break;
                }
                if (i < w->b) { /* bridges the columns: the block ends */
                    memcpy(cols, save, sizeof cols);
                    ncols = savedn;
                    break;
                }
                cont[e - s] = 0;
            } else if (nb == 1) { /* a wrapped label under the first column */
                const pline *l = &L->v[ix[one]];
                if (gap > 0.6 * h || l->x0 >= cols[0][1] || (ncols > 1 && l->x1 >= cols[1][0])) break;
                if (l->x0 < cols[0][0] - 2 * l->size) break;
                cont[e - s] = 1;
            } else break;
            prevbot = w->bot;
        }
        /* a table ends on a row, or a wrapped line right under one */
        while (e > s + 1 && (cont[e - 1 - s] == 2 || (cont[e - 1 - s] && rows[e - 2].bot - rows[e - 1].top > 0.45 * h))) e--;
        { /* header lines stacked right above the first row, each in one column */
            size_t s0 = s;
            double top = rows[s].top;
            while (s0 > 0) {
                const ut_row *w = &rows[s0 - 1];
                size_t nb = 0;
                if (w->bot - top > 0.15 * h) break;
                for (i = w->a; i < w->b; i++) {
                    const pline *l = &L->v[ix[i]];
                    if (line_tiny(L, l)) continue;
                    if (ut_col_of((const double(*)[2])cols, ncols, l) < 0) break;
                    nb++;
                }
                if (i < w->b || !nb) break;
                s0--;
                top = w->top;
            }
            if (s0 < s) {
                memmove(cont + (s - s0), cont, e - s);
                memset(cont, 1, s - s0);
                rc = ut_make(L, page, ix, rows, s0, e, cont, cols, ncols);
            } else rc = ut_make(L, page, ix, rows, s, e, cont, cols, ncols);
        }
        if (rc < 0) goto out;
        s = rc ? e : s + 1;
        rc = 0;
    }
out:
    free(ix);
    free(rows);
    free(cont);
    return rc;
}

static int page_layout(layout *L, paras *P, size_t page)
{
    size_t first = L->page_first[page - 1], last = page < L->npages ? L->page_first[page] : L->n, i, k, gs = 0;
    itemv items = {0, 0, 0}, order = {0, 0, 0};
    double unit, *sizes;
    size_t ns = 0;
    int rc = 0;
    /* pictures: images covering a sensible share of the page, merged */
    for (k = 0; k < L->nimg; k++) {
        double *b = L->img[k], area, pa;
        item it;
        if (L->img_page[k] != page) continue;
        area = (b[2] - b[0]) * (b[3] - b[1]);
        pa = L->pw[page - 1] * L->ph[page - 1];
        if (area < pa * 0.01 || area > pa * 0.85 || b[2] - b[0] < 20 || b[3] - b[1] < 20) continue;
        memset(&it, 0, sizeof it);
        it.x0 = b[0];
        it.y0 = b[1];
        it.x1 = b[2];
        it.y1 = b[3];
        it.pic = 1;
        it.idx = k;
        for (i = 0; i < items.n; i++) { /* overlapping tiles form one picture */
            item *o = &items.v[i];
            if (o->x0 < it.x1 && it.x0 < o->x1 && o->y0 < it.y1 && it.y0 < o->y1) {
                if (it.x0 < o->x0) o->x0 = it.x0;
                if (it.y0 < o->y0) o->y0 = it.y0;
                if (it.x1 > o->x1) o->x1 = it.x1;
                if (it.y1 > o->y1) o->y1 = it.y1;
                break;
            }
        }
        if (i == items.n && item_push(&items, it)) {
            rc = -1;
            goto out;
        }
    }
    /* a picture mostly covered by text is a background (a banner behind a
     * heading, a tinted box): its text is kept and the picture dropped */
    for (k = 0; k < items.n;) {
        item *pc = &items.v[k];
        double ta = 0, pa = (pc->x1 - pc->x0) * (pc->y1 - pc->y0), lh = 0;
        for (i = first; i < last; i++) {
            const pline *l = &L->v[i];
            double cx = (l->x0 + l->x1) / 2, cy = (l->y0 + l->y1) / 2;
            if (!l->furniture && cx > pc->x0 && cx < pc->x1 && cy > pc->y0 && cy < pc->y1) {
                ta += (l->x1 - l->x0) * (l->y1 - l->y0);
                if (l->y1 - l->y0 > lh) lh = l->y1 - l->y0;
            }
        }
        /* mostly text, or a strip one or two lines high (a heading banner) */
        if (pa > 0 && (ta >= 0.2 * pa || (lh > 0 && pc->y1 - pc->y0 < 2.5 * lh))) {
            items.v[k] = items.v[--items.n];
            continue;
        }
        k++;
    }
    if (unruled_tables(L, page, first, last, items.v, items.n)) {
        rc = -1;
        goto out;
    }
    for (k = 0; k < L->ann.nw; k++) { /* form fields, with their key */
        const pdf_widget *wd = &L->ann.w[k];
        item it;
        if (wd->page != page) continue;
        memset(&it, 0, sizeof it);
        it.x0 = wd->x0;
        it.y0 = wd->y0;
        it.x1 = wd->x1;
        it.y1 = wd->y1;
        if (wd->key != (size_t)-1) {
            const pline *l = &L->v[wd->key];
            it.x0 = fmin(it.x0, l->x0);
            it.y0 = fmin(it.y0, l->y0);
            it.x1 = fmax(it.x1, l->x1);
            it.y1 = fmax(it.y1, l->y1);
        }
        it.pic = 3;
        it.idx = k;
        if (item_push(&items, it)) {
            rc = -1;
            goto out;
        }
    }
    for (k = 0; k < L->tabs.n; k++) { /* tables, placed as pictures are */
        const pdf_table *tb = &L->tabs.v[k];
        item it;
        if (tb->page != page) continue;
        memset(&it, 0, sizeof it);
        it.x0 = tb->x0;
        it.y0 = tb->y0;
        it.x1 = tb->x1;
        it.y1 = tb->y1;
        it.pic = 2;
        it.idx = k;
        if (item_push(&items, it)) {
            rc = -1;
            goto out;
        }
    }
    sizes = (double *)malloc((last - first + 1) * sizeof *sizes);
    if (!sizes) {
        rc = -1;
        goto out;
    }
    for (i = first; i < last; i++) {
        pline *l = &L->v[i];
        item it;
        double cx = (l->x0 + l->x1) / 2, cy = (l->y0 + l->y1) / 2;
        int inside = 0;
        if (l->furniture || l->intab || l->field) continue;
        for (k = 0; k < items.n; k++) /* text drawn on a picture belongs to it */
            if (items.v[k].pic == 1 && cx > items.v[k].x0 && cx < items.v[k].x1 && cy > items.v[k].y0 && cy < items.v[k].y1)
                inside = 1;
        if (inside) continue;
        memset(&it, 0, sizeof it);
        it.x0 = l->x0;
        it.y0 = l->y0;
        it.x1 = l->x1;
        it.y1 = l->y1;
        it.idx = i;
        if (item_push(&items, it)) {
            free(sizes);
            rc = -1;
            goto out;
        }
        sizes[ns++] = l->size;
    }
    if (ns) {
        qsort(sizes, ns, sizeof *sizes, cmp_dbl);
        unit = sizes[ns / 2];
    } else unit = 10;
    free(sizes);
    if (xycut(items.v, items.n, unit, 0, &order)) {
        rc = -1;
        goto out;
    }
    for (i = 0; i < order.n; i++) {
        if (order.v[i].idx == (size_t)-1 && !order.v[i].pic) {
            if (leaf_paras(L, P, order.v + gs, i - gs, page)) {
                rc = -1;
                goto out;
            }
            gs = i + 1;
        }
    }
out:
    free(items.v);
    free(order.v);
    return rc;
}

int ux_parse_pdf(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    pdf p;
    pglist pages = {0, 0, 0};
    layout L;
    paras P;
    size_t i;
    int rc;
    memset(&L, 0, sizeof L);
    memset(&P, 0, sizeof P);
    ux_buf_init(&L.text);
    ux_buf_init(&P.text);
    rc = pdf_open(&p, data, len, o, err);
    if (rc) {
        pdf_close(&p);
        return rc;
    }
    find_pages(&p, &pages);
    if (!pages.n) {
        pdf_close(&p);
        free(pages.v);
        return ux_fail(err, UX_E_FMT, 0, "pdf: no pages");
    }
    L.npages = pages.n;
    L.page_first = (size_t *)calloc(pages.n, sizeof *L.page_first);
    L.pw = (double *)calloc(pages.n, sizeof *L.pw);
    L.ph = (double *)calloc(pages.n, sizeof *L.ph);
    L.dw = (double *)calloc(pages.n, sizeof *L.dw);
    L.dh = (double *)calloc(pages.n, sizeof *L.dh);
    L.turn = (int *)calloc(pages.n, sizeof *L.turn);
    if (!L.page_first || !L.pw || !L.ph || !L.dw || !L.dh || !L.turn) {
        rc = ux_fail(err, UX_E_NOMEM, 0, "pdf: out of memory");
        goto done;
    }
    for (i = 0; i < pages.n; i++) {
        pdf_runs R;
        pdf_pagebox *bx = &pages.v[i].box;
        double w = bx->urx - bx->llx, h = bx->ury - bx->lly;
        size_t k;
        memset(&R, 0, sizeof R);
        ux_buf_init(&R.text);
        if (bx->rotate == 90 || bx->rotate == 270) {
            double t = w;
            w = h;
            h = t;
        }
        L.dw[i] = L.pw[i] = w;
        L.dh[i] = L.ph[i] = h;
        L.page_first[i] = L.n;
        if (pdf_page_runs(&p, pages.v[i].page, pages.v[i].res, bx, &R, doc, i + 1))
            ux_doc_warn(doc, UX_E_NOMEM, i + 1, "pdf: page %zu: out of memory", i + 1);
        figure_forms(&R);
        L.turn[i] = dominant_turn(&R);
        if (L.turn[i]) {
            turn_runs(&R, L.turn[i], w, h);
            if (L.turn[i] != 2) {
                L.pw[i] = h;
                L.ph[i] = w;
            }
        }
        if (!L.turn[i] && pdf_find_tables(&R, i + 1, &L.tabs))
            ux_doc_warn(doc, UX_E_NOMEM, i + 1, "pdf: page %zu: out of memory", i + 1);
        if (build_lines(&L, &R, i + 1)) ux_doc_warn(doc, UX_E_NOMEM, i + 1, "pdf: page %zu: out of memory", i + 1);
        if (!L.turn[i] && pdf_page_annots(&p, pages.v[i].page, bx, i + 1, &L.ann))
            ux_doc_warn(doc, UX_E_NOMEM, i + 1, "pdf: page %zu: out of memory", i + 1);
        for (k = 0; k < R.nimg; k++) {
            if (L.nimg == L.capimg) {
                size_t nc = L.capimg ? L.capimg * 2 : 32;
                double(*ni)[4] = (double(*)[4])realloc(L.img, nc * sizeof *ni);
                size_t *np = (size_t *)realloc(L.img_page, nc * sizeof *np);
                if (ni) L.img = ni;
                if (np) L.img_page = np;
                if (!ni || !np) break;
                L.capimg = nc;
            }
            memcpy(L.img[L.nimg], R.img[k], sizeof R.img[k]);
            L.img_page[L.nimg] = i + 1;
            L.nimg++;
        }
        if (getenv("EXTRACT_PDF_DEBUG") && !strcmp(getenv("EXTRACT_PDF_DEBUG"), "rules"))
            for (k = 0; k < R.nrule; k++)
                fprintf(stderr, "p%zu %7.2f %7.2f %7.2f %7.2f RULE\n", i + 1, R.rule[k][0], R.rule[k][1], R.rule[k][2],
                        R.rule[k][3]);
        free(R.v);
        free(R.img);
        free(R.form);
        free(R.rule);
        ux_buf_free(&R.text);
    }
    mark_furniture(&L);
    field_keys(&L);
    {   /* EXTRACT_PDF_DEBUG=lines prints every line (development aid) */
        const char *e = getenv("EXTRACT_PDF_DEBUG");
        if (e && !strcmp(e, "lines"))
            for (i = 0; i < L.n; i++) {
                const pline *l = &L.v[i];
                fprintf(stderr, "p%zu %7.2f %7.2f %7.2f %7.2f s%5.2f b%d i%d m%d f%d mk%d [%.*s]\n", l->page, l->x0, l->y0,
                        l->x1, l->y1, l->size, l->bold, l->italic, l->mono, l->furniture, l->marker, (int)l->n,
                        L.text.p + l->off);
            }
        if (e && !strcmp(e, "lines"))
            for (i = 0; i < L.nimg; i++)
                fprintf(stderr, "p%zu %7.2f %7.2f %7.2f %7.2f IMAGE\n", L.img_page[i], L.img[i][0], L.img[i][1], L.img[i][2],
                        L.img[i][3]);
    }
    for (i = 1; i <= pages.n; i++)
        if (page_layout(&L, &P, i)) {
            rc = ux_fail(err, UX_E_NOMEM, 0, "pdf: out of memory");
            goto done;
        }
    doc->n_pages = pages.n;
    doc->page_w = (double *)ux_arena_alloc(&doc->arena, pages.n * sizeof(double));
    doc->page_h = (double *)ux_arena_alloc(&doc->arena, pages.n * sizeof(double));
    if (doc->page_w && doc->page_h) {
        memcpy(doc->page_w, L.dw, pages.n * sizeof(double));
        memcpy(doc->page_h, L.dh, pages.n * sizeof(double));
    } else {
        doc->page_w = doc->page_h = NULL;
    }
    rc = emit(doc, &L, &P);
    if (rc) rc = ux_fail(err, (ux_code)rc, 0, "pdf: out of memory");
    else if (!L.n && !L.nimg)
        ux_doc_warn(doc, UX_E_FMT, 0, "pdf: no text layer (scanned pages need OCR, which this build does not do)");
done:
    free(L.v);
    free(L.page_first);
    free(L.pw);
    free(L.ph);
    free(L.dw);
    free(L.dh);
    free(L.turn);
    free(L.img);
    free(L.img_page);
    pdf_tables_free(&L.tabs);
    pdf_annots_free(&L.ann);
    ux_buf_free(&L.text);
    free(P.v);
    ux_buf_free(&P.text);
    free(pages.v);
    pdf_close(&p);
    return rc;
}
