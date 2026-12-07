/* pdf_grid.c - tables drawn with rules, without models.
 *
 * The rules of a page (straight horizontal and vertical lines, see
 * pdf_text.c) are merged and grouped: rules that cross, and horizontal
 * rules of the same extent one above the other (the top, header and
 * bottom rules of a "booktabs" table). A group with at least two
 * horizontal rules and text between them is a table candidate:
 *
 * - rows: the horizontal rules that span most of the table cut it into
 *   bands; a band is one row when vertical rules divide it and it holds
 *   at most three lines (a wrapped cell), and the first of several bands
 *   is one header row; otherwise every text line is a row;
 * - columns: the vertical rules, or else the gutters that no text of the
 *   body rows crosses;
 * - a cell gets the runs whose centre lies in it; neighbouring cells of a
 *   row with no vertical rule between them in a ruled table are merged.
 *
 * A candidate is kept when it looks like a table: two rows and two
 * columns at least, most rows with two or more filled cells, and short
 * cells when no vertical rule vouches for the columns. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "pdf_internal.h"

typedef struct {
    double a0, a1, c; /* extent along the rule, position across it */
} seg;

static int cmp_seg(const void *x, const void *y)
{
    const seg *a = (const seg *)x, *b = (const seg *)y;
    if (a->c != b->c) return a->c < b->c ? -1 : 1;
    return a->a0 < b->a0 ? -1 : a->a0 > b->a0;
}

/* sort, then join collinear rules that touch or overlap */
static size_t merge_segs(seg *v, size_t n)
{
    size_t i, m = 0;
    qsort(v, n, sizeof *v, cmp_seg);
    for (i = 0; i < n; i++) {
        size_t k;
        for (k = m; k > 0 && fabs(v[k - 1].c - v[i].c) <= 1.0; k--)
            if (v[i].a0 <= v[k - 1].a1 + 2 && v[i].a1 >= v[k - 1].a0 - 2) break;
        if (k > 0 && fabs(v[k - 1].c - v[i].c) <= 1.0 && v[i].a0 <= v[k - 1].a1 + 2 && v[i].a1 >= v[k - 1].a0 - 2) {
            if (v[i].a0 < v[k - 1].a0) v[k - 1].a0 = v[i].a0;
            if (v[i].a1 > v[k - 1].a1) v[k - 1].a1 = v[i].a1;
        } else {
            v[m++] = v[i];
        }
    }
    return m;
}

static size_t uf_find(size_t *p, size_t x)
{
    while (p[x] != x) {
        p[x] = p[p[x]];
        x = p[x];
    }
    return x;
}

static void uf_join(size_t *p, size_t a, size_t b)
{
    a = uf_find(p, a);
    b = uf_find(p, b);
    if (a != b) p[a < b ? b : a] = a < b ? a : b;
}

typedef struct {
    double top, bot; /* y range, top > bot */
    int    ruled;    /* the bottom is a rule (not a cut between lines) */
    int    sub;      /* the bottom is a cut between header lines of one band */
} band;

typedef struct {
    size_t *v;
    size_t  n, cap;
} sizev;

static int sv_push(sizev *a, size_t x)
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

static const pdf_runs *g_r; /* qsort context (single-threaded use) */

static double yc(const pdf_run *r) { return (r->y0 + r->y1) / 2; }

/* reading order inside a cell: lines top down, then left to right */
static int cmp_cell_run(const void *a, const void *b)
{
    const pdf_run *x = &g_r->v[*(const size_t *)a], *y = &g_r->v[*(const size_t *)b];
    double sz = x->size > y->size ? x->size : y->size;
    if (fabs(yc(x) - yc(y)) > 0.5 * sz) return yc(x) > yc(y) ? -1 : 1;
    return x->x0 < y->x0 ? -1 : x->x0 > y->x0;
}

static int cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static int cmp_run_desc_y(const void *a, const void *b)
{
    const pdf_run *x = &g_r->v[*(const size_t *)a], *y = &g_r->v[*(const size_t *)b];
    return yc(x) > yc(y) ? -1 : yc(x) < yc(y);
}

/* text of a cell: its runs in reading order, spaced as lines are */
static void cell_text(ux_buf *o, const pdf_runs *R, size_t *ix, size_t n)
{
    size_t i, line = o->n;
    g_r = R;
    qsort(ix, n, sizeof *ix, cmp_cell_run);
    for (i = 0; i < n; i++) {
        const pdf_run *r = &R->v[ix[i]];
        if (i) {
            const pdf_run *q = &R->v[ix[i - 1]];
            double sz = r->size > q->size ? r->size : q->size, gap = r->x0 - q->x1;
            if (fabs(yc(r) - yc(q)) > 0.5 * sz) {
                pdf_bidi_line(o, line); /* right-to-left lines in logical order */
                ux_buf_putc(o, ' ');    /* the next line of the cell */
                line = o->n;
            } else {
                if (r->n == q->n && !memcmp(R->text.p + r->off, R->text.p + q->off, r->n) && fabs(r->x0 - q->x0) < 0.3 * sz)
                    continue; /* drawn twice (fake bold) */
                if (gap > 0.11 * sz || (r->sp && gap > -0.25 * sz)) ux_buf_putc(o, ' ');
            }
        }
        ux_buf_put(o, R->text.p + r->off, r->n);
    }
    if (n) pdf_bidi_line(o, line);
}

typedef struct {
    seg   *h, *v;
    size_t nh, nv;
} cluster;

/* one candidate: build and validate the table, then take its runs */
/* Does a phrase (runs of one line less than gap apart) among runs ix[0..n)
 * cross one of the cuts? */
static int phrase_crosses(const pdf_runs *R, const size_t *ix, size_t n, const double *cuts, size_t ncuts, double gap)
{
    size_t a, b, k;
    for (a = 0; a < n; a++) {
        const pdf_run *ra = &R->v[ix[a]];
        double lo = ra->x0, hi = ra->x1;
        int grew = 1;
        while (grew) {
            grew = 0;
            for (b = 0; b < n; b++) {
                const pdf_run *rb = &R->v[ix[b]];
                if (fabs(yc(rb) - yc(ra)) > 0.5 * ra->size) continue;
                if (rb->x0 > hi + gap || rb->x1 < lo - gap || (rb->x0 >= lo && rb->x1 <= hi)) continue;
                if (rb->x0 < lo) lo = rb->x0;
                if (rb->x1 > hi) hi = rb->x1;
                grew = 1;
            }
        }
        for (k = 0; k < ncuts; k++)
            if (cuts[k] > lo && cuts[k] < hi) return 1;
    }
    return 0;
}

static int build_table(pdf_runs *R, size_t page, const cluster *cl, pdf_tablelist *out)
{
    double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30, w, msize;
    size_t i, k, nin = 0, nrows = 0, ncols, *in = NULL, nlines = 0;
    double *lines_y = NULL, (*seps)[3] = NULL, *xs = NULL, *sizes = NULL;
    unsigned char *isrule = NULL;
    band *rows = NULL;
    size_t nseps = 0, nxs = 0, header_band = 0, nbands;
    sizev *cells = NULL;
    int rc = 0, has_v = cl->nv > 0;
    size_t *row_of = NULL, *col_of = NULL;
    for (i = 0; i < cl->nh; i++) {
        if (cl->h[i].a0 < x0) x0 = cl->h[i].a0;
        if (cl->h[i].a1 > x1) x1 = cl->h[i].a1;
        if (cl->h[i].c < y0) y0 = cl->h[i].c;
        if (cl->h[i].c > y1) y1 = cl->h[i].c;
    }
    for (i = 0; i < cl->nv; i++) {
        if (cl->v[i].c < x0) x0 = cl->v[i].c;
        if (cl->v[i].c > x1) x1 = cl->v[i].c;
        if (cl->v[i].a0 < y0) y0 = cl->v[i].a0;
        if (cl->v[i].a1 > y1) y1 = cl->v[i].a1;
    }
    w = x1 - x0;
    if (w < 30 || y1 - y0 < 8) return 0;
    { /* lines around pictures (labels, callouts) are not a table */
        double cover = 0;
        for (i = 0; i < R->nimg; i++) {
            double ix = fmin(x1, R->img[i][2]) - fmax(x0, R->img[i][0]);
            double iy = fmin(y1, R->img[i][3]) - fmax(y0, R->img[i][1]);
            if (ix > 0 && iy > 0) cover += ix * iy;
        }
        if (cover > 0.3 * w * (y1 - y0)) return 0;
    }
    /* the runs inside */
    in = (size_t *)malloc((R->n + 1) * sizeof *in);
    sizes = (double *)malloc((R->n + 1) * sizeof *sizes);
    if (!in || !sizes) { rc = -1; goto out; }
    for (i = 0; i < R->n; i++) {
        const pdf_run *r = &R->v[i];
        double cx = (r->x0 + r->x1) / 2, cy = yc(r);
        if (r->table || r->dir_x < 0.95 || !r->n) continue;
        if (cx > x0 - 1 && cx < x1 + 1 && cy > y0 - 1 && cy < y1 + 1) {
            sizes[nin] = r->size;
            in[nin++] = i;
        }
    }
    if (nin < 3) goto out;
    qsort(sizes, nin, sizeof *sizes, cmp_dbl);
    msize = sizes[nin / 2];
    if (msize <= 0) msize = 8;
    /* text lines, top down */
    g_r = R;
    qsort(in, nin, sizeof *in, cmp_run_desc_y);
    lines_y = (double *)malloc(nin * sizeof *lines_y);
    if (!lines_y) { rc = -1; goto out; }
    for (i = 0; i < nin; i++) {
        double y = yc(&R->v[in[i]]);
        if (!nlines || fabs(lines_y[nlines - 1] - y) > 0.5 * msize) lines_y[nlines++] = y;
    }
    /* bands between the rules that span most of the table; in a ruled
     * table also a shorter rule from one vertical rule to another (under a
     * header that spans columns): seps[k][1] is 1 for those */
    seps = (double(*)[3])malloc((cl->nh + 2) * sizeof *seps);
    if (!seps) { rc = -1; goto out; }
    seps[nseps][0] = y1 + 1, seps[nseps][2] = w, seps[nseps++][1] = 0;
    for (i = 0; i < cl->nh; i++) {
        const seg *h = &cl->h[i];
        int part = 0;
        double cov = 0;
        if (h->c <= y0 + 1 || h->c >= y1 - 1) continue;
        for (k = 0; k < cl->nh; k++) /* pieces of one line between cells */
            if (fabs(cl->h[k].c - h->c) <= 1.5) cov += cl->h[k].a1 - cl->h[k].a0;
        if (cov < 0.95 * w && (has_v || cov < 0.5 * w)) { /* short of the edges */
            int ends = 0;
            if (!has_v || h->a1 - h->a0 < 0.05 * w) continue;
            for (k = 0; k < cl->nv; k++) { /* both ends on a vertical rule (or the edge) */
                const seg *v = &cl->v[k];
                if (v->a0 > h->c + 2 || v->a1 < h->c - 2) continue;
                if (fabs(v->c - h->a0) <= 2) ends |= 1;
                if (fabs(v->c - h->a1) <= 2) ends |= 2;
            }
            if (fabs(h->a0 - x0) <= 2) ends |= 1;
            if (fabs(h->a1 - x1) <= 2) ends |= 2;
            if (ends != 3) {
                if (cov < 0.5 * w) continue;
            } else part = 1;
        }
        if (!part) /* on the edge of a text line: a box behind the text, no row's rule (2) */
            for (k = 0; k < nin; k++) {
                const pdf_run *r = &R->v[in[k]];
                double cx = (r->x0 + r->x1) / 2;
                if (cx > h->a0 && cx < h->a1 && (fabs(r->y0 - h->c) < 0.05 || fabs(r->y1 - h->c) < 0.05)) {
                    part = 2;
                    break;
                }
            }
        for (k = 1; k < nseps; k++)
            if (fabs(seps[k][0] - h->c) <= 1.5) break;
        if (k < nseps) { /* the same line drawn in pieces */
            if (part == 0) seps[k][1] = 0;
            else if (part == 2 && seps[k][1] == 1) seps[k][1] = 2;
            continue;
        }
        seps[nseps][0] = h->c, seps[nseps][2] = cov, seps[nseps++][1] = part;
    }
    seps[nseps][0] = y0 - 1, seps[nseps][2] = w, seps[nseps++][1] = 0;
    qsort(seps, nseps, sizeof *seps, cmp_dbl); /* by y (pairs sort by their first double) */
    for (i = 0; i < nseps / 2; i++) { /* top first */
        double tmp[3];
        memcpy(tmp, seps[i], sizeof tmp);
        memcpy(seps[i], seps[nseps - 1 - i], sizeof tmp);
        memcpy(seps[nseps - 1 - i], tmp, sizeof tmp);
    }
    { /* short rules count in the header band only (below, they are a nested table's) */
        size_t kf, o = 1;
        for (kf = 1; kf + 1 < nseps; kf++)
            if (seps[kf][1] != 1 && nlines && seps[kf][0] < lines_y[0]) break;
        for (i = 1; i < nseps; i++) {
            if (i > kf && seps[i][1] == 1) { /* across most of the table: a row's rule all the same */
                if (seps[i][2] < 0.5 * w) continue;
                seps[i][1] = 0;
            }
            memmove(seps[o++], seps[i], sizeof seps[i]);
        }
        nseps = o;
    }
    nbands = nseps - 1;
    for (i = 1; i + 1 < nseps; i++) nbands -= seps[i][1] == 1; /* a split band is still one band */
    rows = (band *)malloc((nlines + nseps + 1) * sizeof *rows);
    if (!rows) { rc = -1; goto out; }
    {
        size_t filled = 0;
        int in_head = 0;
        for (k = 0; k + 1 < nseps; k++) {
            double top = seps[k][0], bot = seps[k + 1][0];
            size_t first = (size_t)-1, cnt = 0;
            for (i = 0; i < nlines; i++)
                if (lines_y[i] < top && lines_y[i] > bot) {
                    if (first == (size_t)-1) first = i;
                    cnt++;
                }
            if (!cnt) {
                /* in a ruled table, a row a cell above may span (dropped when none does) */
                if (has_v && filled) {
                    rows[nrows].top = top;
                    rows[nrows].bot = bot;
                    rows[nrows].ruled = k + 2 < nseps && seps[k + 1][1] != 2;
                    rows[nrows].sub = 0;
                    nrows++;
                    if (in_head) header_band++;
                }
                if (seps[k + 1][1] != 1) in_head = 0;
                continue;
            }
            if ((has_v && cnt <= 3) || (has_v && nbands >= 3 && cnt <= 10) || (filled == 0 && nbands >= 2 && cnt <= 4 && k + 2 < nseps)) {
                rows[nrows].top = top;
                rows[nrows].bot = bot;
                rows[nrows].ruled = k + 2 < nseps && seps[k + 1][1] != 2;
                rows[nrows].sub = 0;
                nrows++;
                /* the first band is the header, all its parts */
                if ((filled == 0 || in_head) && nbands >= 2) header_band++, in_head = seps[k + 1][1] == 1;
            } else {
                for (i = first; i < first + cnt; i++) { /* one row per line, cut halfway */
                    rows[nrows].top = i == first ? top : (lines_y[i - 1] + lines_y[i]) / 2;
                    rows[nrows].bot = i + 1 == first + cnt ? bot : (lines_y[i] + lines_y[i + 1]) / 2;
                    rows[nrows].ruled = i + 1 == first + cnt && k + 2 < nseps && seps[k + 1][1] != 2;
                    rows[nrows].sub = 0;
                    nrows++;
                }
                in_head = 0;
            }
            filled++;
        }
    }
    if (nrows < 2) goto out;
    /* columns */
    xs = (double *)malloc((cl->nv + nin * 2 + 2) * sizeof *xs);
    isrule = (unsigned char *)calloc(cl->nv + nin * 2 + 2, 1);
    if (!xs || !isrule) { rc = -1; goto out; }
    xs[nxs++] = x0 - 1;
    if (has_v) {
        double *vx = (double *)malloc((cl->nv + 1) * sizeof *vx);
        size_t nvx = 0;
        if (!vx) { rc = -1; goto out; }
        for (i = 0; i < cl->nv; i++)
            if (cl->v[i].c > x0 + 2 && cl->v[i].c < x1 - 2) vx[nvx++] = cl->v[i].c;
        qsort(vx, nvx, sizeof *vx, cmp_dbl);
        for (i = 0; i < nvx; i++)
            if (vx[i] - xs[nxs - 1] > 2) isrule[nxs] = 1, xs[nxs++] = vx[i];
        free(vx);
        xs[nxs++] = x1 + 1;
        /* within a ruled column, gutters that no body text crosses (the
         * rules part groups of columns), each column filled in half the
         * body rows or more */
        if (nrows >= header_band + 2) {
            double (*iv)[2] = (double(*)[2])malloc((nin + 1) * sizeof *iv);
            double *nx = (double *)malloc((cl->nv + nin * 2 + 2) * sizeof *nx);
            unsigned char *nr = (unsigned char *)calloc(cl->nv + nin * 2 + 2, 1);
            size_t g, nn = 0, nbody = nrows - header_band;
            unsigned char *seen = (unsigned char *)malloc(nrows + 1);
            if (!iv || !nx || !nr || !seen) {
                free(iv), free(nx), free(nr), free(seen);
                rc = -1;
                goto out;
            }
            for (g = 0; g + 1 < nxs; g++) {
                size_t niv = 0, ncut = 0, j;
                double cut[64], end = -1e30;
                int okc = 1;
                nx[nn] = xs[g], nr[nn++] = isrule[g];
                for (i = 0; i < nin; i++) {
                    const pdf_run *r = &R->v[in[i]];
                    double cx = (r->x0 + r->x1) / 2;
                    if (yc(r) > rows[header_band].top || cx < xs[g] || cx >= xs[g + 1]) continue;
                    iv[niv][0] = r->x0;
                    iv[niv][1] = r->x1;
                    niv++;
                }
                qsort(iv, niv, sizeof *iv, cmp_dbl);
                for (i = 0; i < niv && ncut < 64; i++) {
                    if (end > -1e29 && iv[i][0] - end >= 0.8 * msize) cut[ncut++] = (end + iv[i][0]) / 2;
                    if (iv[i][1] > end) end = iv[i][1];
                }
                for (j = 0; j <= ncut && ncut && okc; j++) { /* each part filled in half the body rows */
                    double lo = j ? cut[j - 1] : xs[g], hi = j < ncut ? cut[j] : xs[g + 1];
                    size_t filled = 0, rr, chars = 0;
                    memset(seen, 0, nrows);
                    for (i = 0; i < nin; i++) {
                        const pdf_run *r = &R->v[in[i]];
                        double cx = (r->x0 + r->x1) / 2, y = yc(r);
                        if (cx < lo || cx >= hi) continue;
                        for (rr = header_band; rr < nrows; rr++)
                            if (y <= rows[rr].top && y > rows[rr].bot) seen[rr] = 1, chars += r->n;
                    }
                    for (rr = header_band; rr < nrows; rr++) filled += seen[rr];
                    /* short entries (numbers, codes), not text */
                    if (filled * 2 < nbody || filled < 2 || chars > 15 * filled) okc = 0;
                }
                if (okc)
                    for (j = 0; j < ncut; j++) nx[nn] = cut[j], nr[nn++] = 0;
            }
            nx[nn] = xs[nxs - 1], nr[nn++] = 0;
            memcpy(xs, nx, nn * sizeof *xs);
            memcpy(isrule, nr, nn);
            nxs = nn;
            free(iv), free(nx), free(nr), free(seen);
        }
        nxs--; /* the right edge is added below */
    } else {
        /* gutters no body text crosses */
        double (*iv)[2] = (double(*)[2])malloc(nin * sizeof *iv);
        size_t niv = 0, body_from = header_band;
        if (!iv) { rc = -1; goto out; }
        for (i = 0; i < nin; i++) {
            const pdf_run *r = &R->v[in[i]];
            double y = yc(r);
            if (y > rows[body_from].top) continue; /* header text may span columns */
            iv[niv][0] = r->x0;
            iv[niv][1] = r->x1;
            niv++;
        }
        qsort(iv, niv, sizeof *iv, cmp_dbl); /* by x0 (pairs sort by their first double) */
        {
            double end = -1e30;
            for (i = 0; i < niv; i++) {
                if (end > -1e29 && iv[i][0] - end >= 0.8 * msize) xs[nxs++] = (end + iv[i][0]) / 2;
                if (iv[i][1] > end) end = iv[i][1];
            }
        }
        free(iv);
    }
    xs[nxs++] = x1 + 1;
    ncols = nxs - 1;
    if (ncols < 2 || ncols > 64 || nrows > 2000) goto out;
    /* a row per line: in a header band whose lines head groups of columns,
     * and in a band of stacked entries (three lines or more, two columns or
     * more with a short entry on every line) */
    if (has_v) {
        double cuts[64];
        size_t ncut = 0, r;
        for (k = 1; k + 1 < nxs && ncut < 64; k++)
            if (!isrule[k]) cuts[ncut++] = xs[k];
        for (r = 0; r < nrows; r++) {
            size_t first = (size_t)-1, cnt = 0, nr = 0, j;
            for (i = 0; i < nlines; i++)
                if (lines_y[i] < rows[r].top && lines_y[i] > rows[r].bot) {
                    if (first == (size_t)-1) first = i;
                    cnt++;
                }
            if (cnt < 2) continue;
            for (i = 0; i < nin; i++) {
                double y = yc(&R->v[in[i]]);
                if (y <= rows[r].top && y > rows[r].bot) {
                    size_t tmp = in[nr];
                    in[nr++] = in[i];
                    in[i] = tmp;
                }
            }
            /* in[0..nr) are now this band's runs (in is reordered, which is harmless) */
            if (r < header_band) {
                if (!ncut || !phrase_crosses(R, in, nr, cuts, ncut, 0.8 * msize)) continue;
            } else {
                size_t c, full = 0, ch = 0, numeric = 0;
                if (cnt < 3) continue;
                for (c = 0; c + 1 < nxs; c++) {
                    size_t on = 0, cc = 0, q, dg = 0;
                    for (j = 0; j < cnt; j++) {
                        int hit = 0, d = 0;
                        for (q = 0; q < nr; q++) {
                            const pdf_run *u = &R->v[in[q]];
                            double cx = (u->x0 + u->x1) / 2;
                            if (cx >= xs[c] && cx < xs[c + 1] && fabs(yc(u) - lines_y[first + j]) <= 0.5 * msize) {
                                size_t z;
                                hit = 1, cc += u->n;
                                for (z = 0; z < u->n; z++)
                                    if (R->text.p[u->off + z] >= '0' && R->text.p[u->off + z] <= '9') d = 1;
                            }
                        }
                        on += hit;
                        dg += d;
                    }
                    if (on == cnt) {
                        full++, ch += cc;
                        if (dg * 2 >= cnt) numeric++;
                    }
                }
                /* values (numbers) in one column at least: not lines of text or lists */
                if (full < 2 || !numeric || ch > 15 * cnt * full) continue;
            }
            memmove(rows + r + cnt, rows + r + 1, (nrows - r - 1) * sizeof *rows);
            {
                double top = rows[r].top, bot = rows[r].bot;
                int ruled = rows[r].ruled;
                for (j = 0; j < cnt; j++) {
                    band *bd = &rows[r + j];
                    bd->top = j == 0 ? top : (lines_y[first + j - 1] + lines_y[first + j]) / 2;
                    bd->bot = j + 1 == cnt ? bot : (lines_y[first + j] + lines_y[first + j + 1]) / 2;
                    bd->ruled = j + 1 == cnt ? ruled : 0;
                    bd->sub = j + 1 < cnt;
                }
            }
            nrows += cnt - 1;
            if (r < header_band) header_band += cnt - 1;
            r += cnt - 1;
        }
    }
    /* runs to cells */
    cells = (sizev *)calloc(nrows * ncols, sizeof *cells);
    row_of = (size_t *)malloc(nin * sizeof *row_of);
    col_of = (size_t *)malloc(nin * sizeof *col_of);
    if (!cells || !row_of || !col_of) { rc = -1; goto out; }
    for (i = 0; i < nin; i++) {
        const pdf_run *r = &R->v[in[i]];
        double y = yc(r), cx = (r->x0 + r->x1) / 2;
        size_t rr = 0, cc = 0;
        for (k = 0; k < nrows; k++)
            if (y <= rows[k].top && y > rows[k].bot) { rr = k; break; }
        if (k == nrows) { /* between bands: the nearest row */
            double best = 1e30;
            for (k = 0; k < nrows; k++) {
                double d = y > rows[k].top ? y - rows[k].top : rows[k].bot - y;
                if (d < best) best = d, rr = k;
            }
        }
        for (k = 0; k + 1 < nxs; k++)
            if (cx >= xs[k] && cx < xs[k + 1]) { cc = k; break; }
        if (k + 1 == nxs) cc = cx < xs[0] ? 0 : ncols - 1;
        row_of[i] = rr;
        col_of[i] = cc;
        if (sv_push(&cells[rr * ncols + cc], in[i])) { rc = -1; goto out; }
    }
    /* validate */
    {
        size_t good = 0, filled = 0, chars = 0, r, c, nfull = 0;
        for (r = 0; r < nrows; r++) {
            size_t f = 0;
            for (c = 0; c < ncols; c++)
                if (cells[r * ncols + c].n) {
                    size_t q;
                    f++;
                    for (q = 0; q < cells[r * ncols + c].n; q++) chars += R->v[cells[r * ncols + c].v[q]].n;
                }
            filled += f;
            if (f >= 2) good++;
            if (f) nfull++;
        }
        if (good < 2 || good * 2 < nfull) goto out;
        if (!has_v && chars > 40 * filled) goto out; /* running text, not cells */
        if (!has_v && filled * 3 < nfull * ncols) goto out;
        if (filled * 4 < nfull * ncols) goto out; /* a drawing with a few labels */
        if (chars * 2 < filled * 5) { /* one or two letters a cell: a diagram, unless numbers */
            size_t q, digits = 0;
            for (q = 0; q < nin; q++) {
                const pdf_run *rr = &R->v[in[q]];
                size_t z;
                for (z = 0; z < rr->n; z++)
                    if (R->text.p[rr->off + z] >= '0' && R->text.p[rr->off + z] <= '9') digits++;
            }
            if (digits * 4 < chars) goto out;
        }
    }
    /* emit */
    {
        pdf_table t;
        size_t r;
        ux_range *mg = NULL;
        size_t nmg = 0;
        memset(&t, 0, sizeof t);
        t.page = page;
        t.rows = nrows;
        t.cols = ncols;
        t.header_rows = header_band;
        t.off = (size_t *)malloc(nrows * ncols * sizeof *t.off);
        t.len = (size_t *)malloc(nrows * ncols * sizeof *t.len);
        if (has_v) mg = (ux_range *)malloc(nrows * ncols * sizeof *mg);
        if (!t.off || !t.len || (has_v && !mg)) {
            free(t.off);
            free(t.len);
            free(mg);
            rc = -1;
            goto out;
        }
        if (has_v) { /* merged cells: slots with no rule between them */
            size_t ns = nrows * ncols, pass, c;
            size_t *uf = (size_t *)malloc(ns * 5 * sizeof *uf), *bx;
            if (!uf) {
                free(t.off);
                free(t.len);
                free(mg);
                rc = -1;
                goto out;
            }
            bx = uf + ns; /* per root: r0, r1, c0, c1 */
            for (pass = 0; pass < 2; pass++) { /* without row spans when one is not a rectangle */
                int rect = 1;
                for (i = 0; i < ns; i++) uf[i] = i;
                for (r = 0; r < nrows; r++)
                    for (c = 0; c + 1 < ncols; c++) { /* no vertical rule at the boundary in this row */
                        double gx = xs[c + 1];
                        size_t q;
                        int ruled = 0;
                        for (q = 0; q < cl->nv && !ruled; q++)
                            if (fabs(cl->v[q].c - gx) <= 2 && cl->v[q].a1 > rows[r].bot + 1 && cl->v[q].a0 < rows[r].top - 1) ruled = 1;
                        if (isrule[c + 1] && !ruled) uf_join(uf, r * ncols + c, r * ncols + c + 1);
                    }
                for (r = 0; r < nrows; r++) { /* a header over a group of gutter-cut columns spans the group */
                    size_t g0 = 0, g1;
                    while (g0 < ncols) {
                        double cuts[64];
                        size_t ncut = 0, nr = 0, cc, q;
                        for (g1 = g0 + 1; g1 < ncols && !isrule[g1]; g1++)
                            if (ncut < 64) cuts[ncut++] = xs[g1];
                        if (ncut && r < header_band) {
                            size_t *tmp = (size_t *)malloc((nin + 1) * sizeof *tmp);
                            if (!tmp) {
                                free(uf), free(t.off), free(t.len), free(mg);
                                rc = -1;
                                goto out;
                            }
                            for (cc = g0; cc < g1; cc++)
                                for (q = 0; q < cells[r * ncols + cc].n; q++) tmp[nr++] = cells[r * ncols + cc].v[q];
                            if (phrase_crosses(R, tmp, nr, cuts, ncut, 0.8 * msize))
                                for (cc = g0; cc + 1 < g1; cc++) uf_join(uf, r * ncols + cc, r * ncols + cc + 1);
                            free(tmp);
                        }
                        g0 = g1;
                    }
                }
                if (pass == 0)
                    for (r = 0; r + 1 < nrows; r++) {
                        if (rows[r].sub) { /* lines of one band: a column with one text in the band spans it */
                            size_t e = r, rr;
                            while (e + 1 < nrows && rows[e].sub) e++;
                            for (c = 0; c < ncols; c++) {
                                size_t nt = 0;
                                int wide = 0;
                                for (rr = r; rr <= e; rr++) {
                                    size_t q = uf_find(uf, rr * ncols + c);
                                    nt += cells[rr * ncols + c].n > 0;
                                    if ((c > 0 && uf_find(uf, rr * ncols + c - 1) == q) || (c + 1 < ncols && uf_find(uf, rr * ncols + c + 1) == q))
                                        wide = 1; /* part of a cell across columns */
                                }
                                if (nt == 1 && !wide)
                                    for (rr = r; rr < e; rr++) uf_join(uf, rr * ncols + c, (rr + 1) * ncols + c);
                            }
                            r = e - 1; /* the band's last row: its bottom is handled next */
                            continue;
                        }
                        if (!rows[r].ruled) continue;
                        for (c = 0; c < ncols; c++) { /* no horizontal rule under this column */
                            double mx = (fmax(xs[c], x0) + fmin(xs[c + 1], x1)) / 2, by = rows[r].bot;
                            size_t q;
                            int ruled = 0;
                            for (q = 0; q < cl->nh && !ruled; q++)
                                if (fabs(cl->h[q].c - by) <= 2 && cl->h[q].a0 < mx && cl->h[q].a1 > mx) ruled = 1;
                            /* a spanning cell has its text in one slot (two texts are two cells
                             * with a rule missing) */
                            if (!ruled)
                                uf_join(uf, r * ncols + c, (r + 1) * ncols + c);
                        }
                    }
                for (i = 0; i < ns; i++) uf[i] = uf_find(uf, i);
                for (i = 0; i < ns; i++) { /* roots come first in reading order */
                    size_t q = uf[i], rr = i / ncols, cc = i % ncols;
                    if (q == i) {
                        bx[q * 4] = bx[q * 4 + 1] = rr;
                        bx[q * 4 + 2] = bx[q * 4 + 3] = cc;
                        continue;
                    }
                    if (rr > bx[q * 4 + 1]) bx[q * 4 + 1] = rr;
                    if (cc < bx[q * 4 + 2]) bx[q * 4 + 2] = cc;
                    if (cc > bx[q * 4 + 3]) bx[q * 4 + 3] = cc;
                }
                for (i = 0; i < ns && rect; i++) { /* each merged cell a rectangle */
                    size_t q = uf[i], rr = i / ncols, cc = i % ncols;
                    if (rr < bx[q * 4] || rr > bx[q * 4 + 1] || cc < bx[q * 4 + 2] || cc > bx[q * 4 + 3]) rect = 0;
                }
                if (rect) { /* every slot of a root's box is the root's */
                    for (i = 0; i < ns && rect; i++) {
                        size_t q = uf[i];
                        if (q != i) continue;
                        for (r = bx[q * 4]; r <= bx[q * 4 + 1] && rect; r++)
                            for (c = bx[q * 4 + 2]; c <= bx[q * 4 + 3]; c++)
                                if (uf[r * ncols + c] != q) { rect = 0; break; }
                    }
                }
                if (rect) break;
            }
            { /* rows without text go, unless a cell spans into them */
                size_t *newr = (size_t *)malloc((nrows + 1) * sizeof *newr), kept = 0, hk = 0;
                if (!newr) {
                    free(uf), free(t.off), free(t.len), free(mg);
                    rc = -1;
                    goto out;
                }
                for (r = 0; r < nrows; r++) {
                    int keep = 0;
                    for (c = 0; c < ncols && !keep; c++) {
                        size_t q = uf[r * ncols + c];
                        if (cells[r * ncols + c].n || bx[q * 4] < bx[q * 4 + 1]) keep = 1;
                    }
                    newr[r] = keep ? kept++ : (size_t)-1;
                    if (keep && r < header_band) hk++;
                }
                t.rows = kept;
                t.header_rows = hk;
                for (i = 0; i < ns; i++) {
                    size_t r0, r1, c0, c1, start;
                    if (uf[i] != i || newr[i / ncols] == (size_t)-1) continue;
                    r0 = bx[i * 4], r1 = bx[i * 4 + 1], c0 = bx[i * 4 + 2], c1 = bx[i * 4 + 3];
                    start = out->text.n;
                    for (r = r0; r <= r1; r++) /* row by row, left to right */
                        for (c = c0; c <= c1; c++) {
                            sizev *cv = &cells[r * ncols + c];
                            if (!cv->n) continue;
                            if (out->text.n > start) ux_buf_putc(&out->text, ' ');
                            cell_text(&out->text, R, cv->v, cv->n);
                        }
                    for (r = r0; r <= r1; r++) /* a cell spanning rows keeps them all */
                        for (c = c0; c <= c1; c++) {
                            t.off[newr[r] * ncols + c] = start;
                            t.len[newr[r] * ncols + c] = out->text.n - start;
                        }
                    if (r1 > r0 || c1 > c0) {
                        mg[nmg].r0 = newr[r0];
                        mg[nmg].r1 = newr[r1];
                        mg[nmg].c0 = c0;
                        mg[nmg].c1 = c1;
                        nmg++;
                    }
                }
                free(newr);
            }
            free(uf);
        } else
            for (i = 0; i < nrows * ncols; i++) {
                sizev *cv = &cells[i];
                t.off[i] = out->text.n;
                if (cv->n) cell_text(&out->text, R, cv->v, cv->n);
                t.len[i] = out->text.n - t.off[i];
            }
        t.merges = mg;
        t.n_merges = nmg;
        /* the table's box covers its rules and its text */
        for (i = 0; i < nin; i++) {
            pdf_run *rr = &R->v[in[i]];
            if (rr->x0 < x0) x0 = rr->x0;
            if (rr->x1 > x1) x1 = rr->x1;
            if (rr->y0 < y0) y0 = rr->y0;
            if (rr->y1 > y1) y1 = rr->y1;
            rr->table = (int)out->n + 1;
        }
        t.x0 = x0;
        t.y0 = y0;
        t.x1 = x1;
        t.y1 = y1;
        if (out->n == out->cap) {
            size_t nc = out->cap ? out->cap * 2 : 8;
            pdf_table *nv = (pdf_table *)realloc(out->v, nc * sizeof *nv);
            if (!nv) {
                free(t.off);
                free(t.len);
                free(mg);
                rc = -1;
                goto out;
            }
            out->v = nv;
            out->cap = nc;
        }
        out->v[out->n++] = t;
        if (out->text.oom) rc = -1;
    }
out:
    if (cells) {
        for (i = 0; i < nrows * (nxs ? nxs - 1 : 0); i++) free(cells[i].v);
        free(cells);
    }
    free(in);
    free(sizes);
    free(lines_y);
    free(seps);
    free(xs);
    free(isrule);
    free(rows);
    free(row_of);
    free(col_of);
    return rc;
}

int pdf_find_tables(pdf_runs *R, size_t page, pdf_tablelist *out)
{
    seg *h = NULL, *v = NULL;
    size_t nh = 0, nv = 0, i, j, *par = NULL, n;
    int rc = 0;
    if (R->nrule < 2 || R->nrule > 20000) return 0;
    h = (seg *)malloc(R->nrule * sizeof *h);
    v = (seg *)malloc(R->nrule * sizeof *v);
    if (!h || !v) { rc = -1; goto out; }
    for (i = 0; i < R->nrule; i++) {
        const double *q = R->rule[i];
        if (q[3] - q[1] < 0.5) {
            h[nh].a0 = q[0], h[nh].a1 = q[2], h[nh].c = (q[1] + q[3]) / 2;
            nh++;
        } else if (q[2] - q[0] < 0.5) {
            v[nv].a0 = q[1], v[nv].a1 = q[3], v[nv].c = (q[0] + q[2]) / 2;
            nv++;
        }
    }
    nh = merge_segs(h, nh);
    nv = merge_segs(v, nv);
    for (i = j = 0; i < nh; i++)
        if (h[i].a1 - h[i].a0 >= 10) h[j++] = h[i];
    nh = j;
    for (i = j = 0; i < nv; i++)
        if (v[i].a1 - v[i].a0 >= 5) v[j++] = v[i];
    nv = j;
    if (nh < 2) goto out;
    n = nh + nv;
    par = (size_t *)malloc(n * sizeof *par);
    if (!par) { rc = -1; goto out; }
    for (i = 0; i < n; i++) par[i] = i;
    for (i = 0; i < nh; i++)
        for (j = 0; j < nv; j++)
            if (v[j].c >= h[i].a0 - 3 && v[j].c <= h[i].a1 + 3 && h[i].c >= v[j].a0 - 3 && h[i].c <= v[j].a1 + 3)
                uf_join(par, i, nh + j);
    /* stacked rules of the same extent (booktabs): each with the next one
     * below, unless either belongs to a grid (its rows are ruled already) */
    {
        unsigned char *grid = (unsigned char *)calloc(n, 1);
        if (!grid) { rc = -1; goto out; }
        for (j = 0; j < nv; j++) grid[uf_find(par, nh + j)] = 1;
        for (i = 0; i < nh; i++) grid[i] = grid[uf_find(par, i)];
        for (i = 0; i < nh; i++) {
            double len = h[i].a1 - h[i].a0, best = 1e30;
            size_t bj = (size_t)-1;
            if (grid[i]) continue;
            for (j = 0; j < nh; j++) {
                double d = h[i].c - h[j].c, l2 = h[j].a1 - h[j].a0, m = len > l2 ? len : l2;
                if (j == i || d <= 1 || d > 500) continue;
                if (fabs(h[i].a0 - h[j].a0) > 0.05 * m || fabs(h[i].a1 - h[j].a1) > 0.05 * m) continue;
                if (d < best) best = d, bj = j;
            }
            if (bj != (size_t)-1 && !grid[bj]) uf_join(par, i, bj);
        }
        free(grid);
    }
    for (i = 0; i < n; i++) {
        cluster cl;
        size_t k;
        if (uf_find(par, i) != i) continue;
        memset(&cl, 0, sizeof cl);
        cl.h = (seg *)malloc(nh * sizeof *cl.h);
        cl.v = (seg *)malloc((nv + 1) * sizeof *cl.v);
        if (!cl.h || !cl.v) {
            free(cl.h);
            free(cl.v);
            rc = -1;
            goto out;
        }
        for (k = 0; k < nh; k++)
            if (uf_find(par, k) == i) cl.h[cl.nh++] = h[k];
        for (k = 0; k < nv; k++)
            if (uf_find(par, nh + k) == i) cl.v[cl.nv++] = v[k];
        if (cl.nh >= 2 && build_table(R, page, &cl, out)) rc = -1;
        free(cl.h);
        free(cl.v);
        if (rc) goto out;
    }
out:
    free(h);
    free(v);
    free(par);
    return rc;
}

void pdf_tables_free(pdf_tablelist *t)
{
    size_t i;
    for (i = 0; i < t->n; i++) {
        free(t->v[i].off);
        free(t->v[i].len);
        free(t->v[i].merges);
    }
    free(t->v);
    ux_buf_free(&t->text);
    memset(t, 0, sizeof *t);
}
