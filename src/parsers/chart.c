/* chart.c - DrawingML charts (c:chartSpace) as docling shows them
 *
 * A chart becomes a picture: its title is the caption, the kind of its
 * first plot the classification ("bar_chart", ...), and its series the
 * chart data table, laid out as docling's build_chart_table does:
 *
 *     | <category axis title> | <series 0 name> | <series 1 name> | ...
 *     | cat_0                 | val_0,0         | val_1,0         | ...
 *
 * The values come from the caches the chart part keeps of its ranges.
 */
#include <stdlib.h>
#include <string.h>
#include "office.h"
#include "extract/xml.h"

#define CH_MAX_CELLS  100000 /* docling's MAX_CHART_TABLE_CELLS */
#define CH_MAX_LEVELS 16
#define CH_MAX_SERIES 512
#define CH_MAX_PLOTS  32
#define CH_MAX_AXES   32
#define CH_DEPTH      48

typedef struct {
    int     has_ref;  /* a numRef/strRef with a formula */
    size_t  count;    /* ptCount */
    long   *idx;
    ux_str *v;
    size_t  n, cap;
} ch_data;

typedef struct {
    ch_data tx, cat, val, xval, yval;
    ux_str  tx_v;           /* a literal name */
    int     multi;          /* cat is a multi-level string reference */
    ch_data lvl[CH_MAX_LEVELS];
    size_t  n_lvl, multi_count;
} ch_ser;

typedef struct {
    char   tag[32];
    long   axid;  /* the first axId: its category axis */
    int    has_axid;
    size_t first_ser, n_ser;
} ch_plot;

typedef struct {
    long   id;
    ux_buf title;
} ch_axis;

typedef struct {
    ux_doc  *d;
    ch_ser  *ser;
    size_t   n_ser;
    ch_plot  plot[CH_MAX_PLOTS];
    size_t   n_plot;
    ch_axis  ax[CH_MAX_AXES];
    size_t   n_ax;
    ux_buf   title;
    int      has_title;
    int      py_num;   /* numCache values as Python's str(float(v)) (docling's Word reader) */
    int      oom;
} ch_ctx;

static void data_free(ch_data *c)
{
    free(c->idx);
    free(c->v);
}

static void data_put(ch_ctx *c, ch_data *dt, long idx, const char *s, size_t n)
{
    if (idx < 0 || idx >= CH_MAX_CELLS) return;
    if (dt->n == dt->cap) {
        size_t nc = dt->cap ? dt->cap * 2 : 16;
        long *ni = (long *)realloc(dt->idx, nc * sizeof *ni);
        ux_str *nv;
        if (!ni) { c->oom = 1; return; }
        dt->idx = ni;
        nv = (ux_str *)realloc(dt->v, nc * sizeof *nv);
        if (!nv) { c->oom = 1; return; }
        dt->v = nv;
        dt->cap = nc;
    }
    dt->idx[dt->n] = idx;
    dt->v[dt->n] = ux_doc_str(c->d, s ? s : "", n);
    dt->n++;
}

/* chart_points_to_list: one text per index up to the highest one (or the
 * declared count), "" for gaps; at most max entries */
static size_t data_list(const ch_data *dt, size_t max, ux_str **out)
{
    size_t len = 0, i;
    ux_str *v;
    *out = NULL;
    for (i = 0; i < dt->n; i++)
        if ((size_t)dt->idx[i] < max && (size_t)dt->idx[i] + 1 > len) len = (size_t)dt->idx[i] + 1;
    if (dt->count > len) len = dt->count < max ? dt->count : max;
    if (!len) return 0;
    v = (ux_str *)calloc(len, sizeof *v);
    if (!v) return 0;
    for (i = 0; i < len; i++) v[i].p = "";
    for (i = 0; i < dt->n; i++)
        if ((size_t)dt->idx[i] < len) v[dt->idx[i]] = dt->v[i];
    *out = v;
    return len;
}

static const char *classify(const char *tag)
{
    static const char *const map[][2] = {
        {"barChart", "bar_chart"}, {"bar3DChart", "bar_chart"}, {"lineChart", "line_chart"},
        {"line3DChart", "line_chart"}, {"pieChart", "pie_chart"}, {"pie3DChart", "pie_chart"},
        {"doughnutChart", "pie_chart"}, {"scatterChart", "scatter_chart"}, {"areaChart", "other_chart"},
        {"area3DChart", "other_chart"}};
    size_t i;
    for (i = 0; i < sizeof map / sizeof map[0]; i++)
        if (!strcmp(tag, map[i][0])) return map[i][1];
    return "other_chart";
}

/* " ".strip() of a buffer */
static ux_str strip(ux_doc *d, const ux_buf *b)
{
    size_t i = 0, n = b->n;
    while (i < n && (b->p[i] == ' ' || (b->p[i] >= '\t' && b->p[i] <= '\r'))) i++;
    while (n > i && (b->p[n - 1] == ' ' || (b->p[n - 1] >= '\t' && b->p[n - 1] <= '\r'))) n--;
    return ux_doc_str(d, n > i ? b->p + i : "", n - i);
}

static int is(const char *a, const char *b) { return a && !strcmp(a, b); }

/* Parse the part. The stack holds local names. */
static void ch_parse(ch_ctx *c, const char *xml, size_t len)
{
    ux_xml x;
    ux_buf v, text, tstr, trich;
    char stack[CH_DEPTH][32];
    int depth = 0, ev, i;
    long pt_idx = -1;
    int in_title = 0, title_depth = 0, title_axis = -1, title_has_str = 0;
    int axis = -1, axis_depth = 0;
    ch_ser *s = NULL;
    int ser_depth = 0;
    ch_data *field = NULL;
    int field_depth = 0;
    ux_buf_init(&v);
    ux_buf_init(&text);
    ux_buf_init(&tstr);
    ux_buf_init(&trich);
    ux_xml_init(&x, xml, len, 256);
#define TOP(k) (depth - (k) >= 1 ? stack[depth - (k)] : NULL)
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR && !c->oom) {
        if (ev == UX_XML_START) {
            const char *parent = TOP(1);
            if (depth < CH_DEPTH) {
                size_t n = x.name_len < 31 ? x.name_len : 31;
                memcpy(stack[depth], x.name, n);
                stack[depth][n] = '\0';
            }
            depth++;
            ux_buf_reset(&text);
            if (depth > CH_DEPTH) continue;
            if (is(parent, "plotArea") && x.name_len > 5 && !memcmp(x.name + x.name_len - 5, "Chart", 5)) {
                if (c->n_plot < CH_MAX_PLOTS) {
                    ch_plot *p = &c->plot[c->n_plot++];
                    memset(p, 0, sizeof *p);
                    memcpy(p->tag, stack[depth - 1], sizeof p->tag);
                    p->first_ser = c->n_ser;
                }
            } else if (is(parent, "plotArea") && (ux_xml_is(&x, "catAx") || ux_xml_is(&x, "valAx") ||
                                                 ux_xml_is(&x, "dateAx") || ux_xml_is(&x, "serAx"))) {
                if (c->n_ax < CH_MAX_AXES) {
                    axis = (int)c->n_ax++;
                    c->ax[axis].id = -1;
                    ux_buf_init(&c->ax[axis].title);
                    axis_depth = depth;
                }
            } else if (ux_xml_is(&x, "axId") && axis >= 0 && depth == axis_depth + 1) {
                if (ux_xml_attr(&x, "val", &v)) c->ax[axis].id = strtol(v.p, NULL, 10);
            } else if (ux_xml_is(&x, "axId") && c->n_plot && is(TOP(2), c->plot[c->n_plot - 1].tag) && !s) {
                ch_plot *p = &c->plot[c->n_plot - 1];
                if (!p->has_axid && ux_xml_attr(&x, "val", &v)) { p->axid = strtol(v.p, NULL, 10); p->has_axid = 1; }
            } else if (ux_xml_is(&x, "title") && !in_title && (is(parent, "chart") || (axis >= 0 && depth == axis_depth + 1))) {
                in_title = 1;
                title_depth = depth;
                title_axis = is(parent, "chart") ? -1 : axis;
                title_has_str = 0;
                ux_buf_reset(&tstr);
                ux_buf_reset(&trich);
            } else if (ux_xml_is(&x, "ser") && c->n_plot && is(parent, c->plot[c->n_plot - 1].tag)) {
                if (c->n_ser < CH_MAX_SERIES) {
                    if (!c->ser) {
                        c->ser = (ch_ser *)calloc(CH_MAX_SERIES, sizeof *c->ser);
                        if (!c->ser) { c->oom = 1; break; }
                    }
                    s = &c->ser[c->n_ser++];
                    c->plot[c->n_plot - 1].n_ser++;
                    ser_depth = depth;
                }
            } else if (s && depth == ser_depth + 1) {
                field = ux_xml_is(&x, "tx") ? &s->tx : ux_xml_is(&x, "cat") ? &s->cat : ux_xml_is(&x, "val") ? &s->val
                      : ux_xml_is(&x, "xVal") ? &s->xval : ux_xml_is(&x, "yVal") ? &s->yval : NULL;
                field_depth = depth;
            } else if (s && field && ux_xml_is(&x, "multiLvlStrRef") && field == &s->cat && depth == field_depth + 1) {
                s->multi = 1;
            } else if (s && field && s->multi && ux_xml_is(&x, "lvl")) {
                if (s->n_lvl < CH_MAX_LEVELS) s->n_lvl++;
            } else if (ux_xml_is(&x, "ptCount") && s && field && ux_xml_attr(&x, "val", &v)) {
                long n = strtol(v.p, NULL, 10);
                if (n > 0) {
                    if (s->multi) s->multi_count = (size_t)n;
                    else field->count = (size_t)n;
                }
            } else if (ux_xml_is(&x, "pt")) {
                pt_idx = ux_xml_attr(&x, "idx", &v) ? strtol(v.p, NULL, 10) : -1;
            }
        } else if (ev == UX_XML_TEXT) {
            ux_buf_put(&text, x.text.p, x.text.n);
        } else if (ev == UX_XML_END) {
            const char *name;
            if (depth <= 0) continue; /* a stray end tag */
            name = depth >= 1 && depth <= CH_DEPTH ? stack[depth - 1] : NULL;
            if (name && depth <= CH_DEPTH) {
                if (in_title && is(name, "t") && is(TOP(2), "r")) {
                    ux_buf_put(&trich, text.p, text.n);
                } else if (in_title && is(name, "v") && is(TOP(2), "pt") && is(TOP(4), "strRef")) {
                    if (text.n) ux_buf_put(&tstr, text.p, text.n);
                } else if (in_title && is(name, "strCache")) {
                    title_has_str = 1;
                } else if (in_title && is(name, "title") && depth == title_depth) {
                    ux_buf *dst = title_axis >= 0 ? &c->ax[title_axis].title : &c->title;
                    ux_buf_reset(dst);
                    ux_buf_put(dst, title_has_str ? tstr.p : trich.p, title_has_str ? tstr.n : trich.n);
                    if (title_axis < 0) c->has_title = 1;
                    in_title = 0;
                } else if (s && field && is(name, "f") && depth == field_depth + 2 &&
                           (is(TOP(2), "numRef") || is(TOP(2), "strRef") || is(TOP(2), "multiLvlStrRef"))) {
                    if (text.n) field->has_ref = 1;
                } else if (s && field && is(name, "v") && is(TOP(2), "pt")) {
                    if (s->multi && field == &s->cat) {
                        if (s->n_lvl) data_put(c, &s->lvl[s->n_lvl - 1], pt_idx, text.p, text.n);
                    } else if (depth == field_depth + 4) { /* field / ref / cache / pt / v */
                        char num[48];
                        size_t nn = ux_py_number(c->py_num && is(TOP(3), "numCache") ? text.p : NULL, text.n, num, sizeof num);
                        if (nn) data_put(c, field, pt_idx, num, nn);
                        else data_put(c, field, pt_idx, text.p, text.n);
                    }
                } else if (s && field == &s->tx && is(name, "v") && depth == field_depth + 1) {
                    s->tx_v = ux_doc_str(c->d, text.p ? text.p : "", text.n);
                } else if (s && field && depth == field_depth) {
                    field = NULL;
                } else if (s && depth == ser_depth && is(name, "ser")) {
                    s = NULL;
                    field = NULL;
                } else if (axis >= 0 && depth == axis_depth) {
                    axis = -1;
                }
            }
            depth--;
            ux_buf_reset(&text);
        }
    }
#undef TOP
    (void)i;
    ux_xml_free(&x);
    ux_buf_free(&v);
    ux_buf_free(&text);
    ux_buf_free(&tstr);
    ux_buf_free(&trich);
    if (text.oom || tstr.oom || trich.oom) c->oom = 1;
}

/* build_category_levels: inner level first in the part, outer first here,
 * with the sparse parent labels filled in */
static size_t cat_levels(const ch_ser *s, size_t max, ux_str **lv, size_t *len)
{
    size_t k, n = s->n_lvl, rows = 0, r, i;
    for (k = 0; k < n; k++) {
        ux_str *col;
        size_t m = data_list(&s->lvl[n - 1 - k], max, &col);
        lv[k] = col;
        len[k] = m;
        if (m > rows) rows = m;
    }
    for (k = 0; k < n; k++) { /* all of the same length */
        if (len[k] < rows) {
            ux_str *nc = (ux_str *)realloc(lv[k], rows * sizeof *nc);
            if (!nc) return 0;
            for (i = len[k]; i < rows; i++) nc[i].p = "", nc[i].n = 0;
            lv[k] = nc;
            len[k] = rows;
        }
    }
    for (r = 1; r < rows; r++) {
        size_t first = 0;
        for (k = 0; k < n; k++)
            if (lv[k][r].n) { first = k; break; }
        for (k = 0; k < first; k++) lv[k][r] = lv[k][r - 1];
    }
    return rows;
}

static void axis_title(const ch_ctx *c, const ch_plot *p, ux_str *out)
{
    size_t i;
    out->p = "";
    out->n = 0;
    if (!strcmp(p->tag, "pieChart") || !strcmp(p->tag, "pie3DChart") || !strcmp(p->tag, "doughnutChart") ||
        !strcmp(p->tag, "ofPieChart") || !p->has_axid)
        return;
    for (i = 0; i < c->n_ax; i++)
        if (c->ax[i].id == p->axid) {
            *out = strip(c->d, &c->ax[i].title);
            return;
        }
}

int ux_chart_read(ux_doc *d, const char *xml, size_t n, ux_block *pic) { return ux_chart_read_py(d, xml, n, pic, 0); }

int ux_chart_read_py(ux_doc *d, const char *xml, size_t n, ux_block *pic, int py_num)
{
    ch_ctx c;
    size_t i, k, ns = 0, column_cells, n_cat = 0, n_cols, rows = 0, r;
    ux_str *catcol[CH_MAX_LEVELS], corner = {"", 0};
    size_t catlen[CH_MAX_LEVELS];
    ux_str **vals = NULL, *names = NULL;
    size_t *vlen = NULL;
    int rc = 0;
    memset(&c, 0, sizeof c);
    memset(catcol, 0, sizeof catcol);
    c.d = d;
    c.py_num = py_num;
    ux_buf_init(&c.title);
    ch_parse(&c, xml, n);
    if (c.oom) { rc = UX_E_NOMEM; goto done; }
    /* the caption and the classification */
    if (c.has_title) {
        ux_str t = strip(d, &c.title);
        if (t.n) pic->text = t;
    }
    pic->cls = c.n_plot ? classify(c.plot[0].tag) : "other_chart";
    ns = c.n_ser;
    if (!ns) goto done;
    column_cells = CH_MAX_CELLS / (1 + ns);
    if (!column_cells) column_cells = 1;
    /* the categories: from the first series that has them */
    for (k = 0; k < c.n_plot && !n_cat; k++)
        for (i = c.plot[k].first_ser; i < c.plot[k].first_ser + c.plot[k].n_ser && !n_cat; i++) {
            const ch_ser *s = &c.ser[i];
            if (s->multi && s->n_lvl) {
                size_t m = cat_levels(s, column_cells, catcol, catlen);
                (void)m;
                n_cat = s->n_lvl;
                axis_title(&c, &c.plot[k], &corner);
            } else if (s->cat.has_ref || (!s->multi && s->xval.has_ref)) {
                const ch_data *src = s->cat.has_ref ? &s->cat : &s->xval;
                catlen[0] = data_list(src, column_cells, &catcol[0]);
                n_cat = 1;
                axis_title(&c, &c.plot[k], &corner);
            }
        }
    if (!n_cat) { n_cat = 1; catlen[0] = 0; catcol[0] = NULL; }
    vals = (ux_str **)calloc(ns, sizeof *vals);
    vlen = (size_t *)calloc(ns, sizeof *vlen);
    names = (ux_str *)calloc(ns, sizeof *names);
    if (!vals || !vlen || !names) { rc = UX_E_NOMEM; goto done; }
    for (i = 0; i < ns; i++) {
        const ch_ser *s = &c.ser[i];
        const ch_data *src = s->val.has_ref ? &s->val : s->yval.has_ref ? &s->yval : NULL;
        if (src) vlen[i] = data_list(src, column_cells, &vals[i]);
        names[i].p = "";
        if (s->tx.has_ref) {
            size_t j;
            for (j = 0; j < s->tx.n; j++)
                if (s->tx.idx[j] == 0) names[i] = s->tx.v[j];
        } else if (s->tx_v.p) {
            names[i] = s->tx_v;
        }
    }
    /* rows: the longest column, less the trailing rows with no data */
    for (k = 0; k < n_cat; k++) if (catlen[k] > rows) rows = catlen[k];
    for (i = 0; i < ns; i++) if (vlen[i] > rows) rows = vlen[i];
    while (rows) {
        int any = 0;
        for (k = 0; k < n_cat && !any; k++) any = rows - 1 < catlen[k] && catcol[k][rows - 1].n;
        for (i = 0; i < ns && !any; i++) any = rows - 1 < vlen[i] && vals[i][rows - 1].n;
        if (any) break;
        rows--;
    }
    if (!rows) goto done;
    n_cols = n_cat + ns;
    if ((rows + 1) * n_cols > CH_MAX_CELLS) {
        rows = CH_MAX_CELLS / n_cols > 1 ? CH_MAX_CELLS / n_cols - 1 : 1;
    }
    if (!ux_doc_table_alloc(pic, d, rows + 1, n_cols)) { rc = UX_E_NOMEM; goto done; }
    pic->header_rows = 1;
    pic->header_cols = n_cat;
    for (k = 0; k < n_cat; k++) {
        pic->cells[k] = k == 0 ? corner : (ux_str){"", 0};
        for (r = 0; r < rows; r++)
            if (r < catlen[k]) pic->cells[(r + 1) * n_cols + k] = catcol[k][r];
    }
    for (i = 0; i < ns; i++) {
        pic->cells[n_cat + i] = names[i];
        for (r = 0; r < rows; r++)
            if (r < vlen[i]) pic->cells[(r + 1) * n_cols + n_cat + i] = vals[i][r];
    }
done:
    for (k = 0; k < CH_MAX_LEVELS; k++) free(catcol[k]);
    if (vals) for (i = 0; i < ns; i++) free(vals[i]);
    free(vals);
    free(vlen);
    free(names);
    for (i = 0; i < c.n_ser; i++) {
        data_free(&c.ser[i].tx);
        data_free(&c.ser[i].cat);
        data_free(&c.ser[i].val);
        data_free(&c.ser[i].xval);
        data_free(&c.ser[i].yval);
        for (k = 0; k < CH_MAX_LEVELS; k++) data_free(&c.ser[i].lvl[k]);
    }
    free(c.ser);
    for (i = 0; i < c.n_ax; i++) ux_buf_free(&c.ax[i].title);
    ux_buf_free(&c.title);
    return rc;
}
