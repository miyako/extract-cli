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
static int build_table(pdf_runs *R, size_t page, const cluster *cl, pdf_tablelist *out)
{
    double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30, w, msize;
    size_t i, k, nin = 0, nrows = 0, ncols, *in = NULL, nlines = 0;
    double *lines_y = NULL, *seps = NULL, *xs = NULL, *sizes = NULL;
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
    /* bands between the rules that span most of the table */
    seps = (double *)malloc((cl->nh + 2) * sizeof *seps);
    if (!seps) { rc = -1; goto out; }
    seps[nseps++] = y1 + 1;
    for (i = 0; i < cl->nh; i++)
        if (cl->h[i].a1 - cl->h[i].a0 >= 0.5 * w && cl->h[i].c > y0 + 1 && cl->h[i].c < y1 - 1) seps[nseps++] = cl->h[i].c;
    seps[nseps++] = y0 - 1;
    qsort(seps, nseps, sizeof *seps, cmp_dbl);
    for (i = 0; i < nseps / 2; i++) { /* top first */
        double t = seps[i];
        seps[i] = seps[nseps - 1 - i];
        seps[nseps - 1 - i] = t;
    }
    nbands = nseps - 1;
    rows = (band *)malloc((nlines + nbands + 1) * sizeof *rows);
    if (!rows) { rc = -1; goto out; }
    {
        size_t filled = 0;
        for (k = 0; k + 1 < nseps; k++) {
            double top = seps[k], bot = seps[k + 1];
            size_t first = (size_t)-1, cnt = 0;
            for (i = 0; i < nlines; i++)
                if (lines_y[i] < top && lines_y[i] > bot) {
                    if (first == (size_t)-1) first = i;
                    cnt++;
                }
            if (!cnt) continue;
            if ((has_v && cnt <= 3) || (has_v && nbands >= 3 && cnt <= 10) || (filled == 0 && nbands >= 2 && cnt <= 4 && k + 2 < nseps)) {
                rows[nrows].top = top;
                rows[nrows].bot = bot;
                nrows++;
                if (filled == 0 && nbands >= 2) header_band = 1;
            } else {
                for (i = first; i < first + cnt; i++) { /* one row per line, cut halfway */
                    rows[nrows].top = i == first ? top : (lines_y[i - 1] + lines_y[i]) / 2;
                    rows[nrows].bot = i + 1 == first + cnt ? bot : (lines_y[i] + lines_y[i + 1]) / 2;
                    nrows++;
                }
            }
            filled++;
        }
    }
    if (nrows < 2) goto out;
    /* columns */
    xs = (double *)malloc((cl->nv + nin * 2 + 2) * sizeof *xs);
    if (!xs) { rc = -1; goto out; }
    xs[nxs++] = x0 - 1;
    if (has_v) {
        double *vx = (double *)malloc((cl->nv + 1) * sizeof *vx);
        size_t nvx = 0;
        if (!vx) { rc = -1; goto out; }
        for (i = 0; i < cl->nv; i++)
            if (cl->v[i].c > x0 + 2 && cl->v[i].c < x1 - 2) vx[nvx++] = cl->v[i].c;
        qsort(vx, nvx, sizeof *vx, cmp_dbl);
        for (i = 0; i < nvx; i++)
            if (vx[i] - xs[nxs - 1] > 2) xs[nxs++] = vx[i];
        free(vx);
    } else {
        /* gutters no body text crosses */
        double (*iv)[2] = (double(*)[2])malloc(nin * sizeof *iv);
        size_t niv = 0, body_from = header_band ? 1 : 0;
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
        size_t good = 0, filled = 0, chars = 0, r, c;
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
        }
        if (good < 2 || good * 2 < nrows) goto out;
        if (!has_v && chars > 40 * filled) goto out; /* running text, not cells */
        if (!has_v && filled * 3 < nrows * ncols) goto out;
        if (filled * 4 < nrows * ncols) goto out; /* a drawing with a few labels */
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
        for (r = 0; r < nrows; r++) {
            size_t c0 = 0;
            while (c0 < ncols) {
                size_t c1 = c0;
                if (has_v) /* no vertical rule anywhere in the row at the next boundary: one cell */
                    while (c1 + 1 < ncols) {
                        double bx = xs[c1 + 1];
                        size_t q;
                        int ruled = 0;
                        for (q = 0; q < cl->nv && !ruled; q++)
                            if (fabs(cl->v[q].c - bx) <= 2 && cl->v[q].a1 > rows[r].bot + 1 && cl->v[q].a0 < rows[r].top - 1) ruled = 1;
                        if (ruled) break;
                        c1++;
                    }
                {
                    size_t start = out->text.n, cc;
                    for (cc = c0; cc <= c1; cc++) {
                        sizev *cv = &cells[r * ncols + cc];
                        if (!cv->n) continue;
                        if (out->text.n > start) ux_buf_putc(&out->text, ' ');
                        cell_text(&out->text, R, cv->v, cv->n);
                    }
                    for (cc = c0; cc <= c1; cc++) {
                        t.off[r * ncols + cc] = start;
                        t.len[r * ncols + cc] = out->text.n - start;
                    }
                    if (c1 > c0) {
                        mg[nmg].r0 = mg[nmg].r1 = r;
                        mg[nmg].c0 = c0;
                        mg[nmg].c1 = c1;
                        nmg++;
                    }
                }
                c0 = c1 + 1;
            }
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
