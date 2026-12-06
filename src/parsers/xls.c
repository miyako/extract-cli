/* xls.c - Excel 97-2003 (BIFF8) and Excel 5/95 (BIFF5) workbooks
 *
 * The Workbook (or Book) stream of the compound file is a sequence of
 * records. The globals substream gives the shared strings, number formats,
 * cell styles and the sheet list; each worksheet substream then gives its
 * cells. Output mirrors the xlsx parser: a heading with the sheet name,
 * one table per connected region of cells, and a page break between sheets.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "office.h"
#include "extract/cfb.h"
#include "extract/codepage.h"
#include "extract/utf.h"

#define XLS_MAX_CELLS ((size_t)4000000)

/* record types */
#define R_FORMULA    0x0006
#define R_EOF        0x000A
#define R_DATEMODE   0x0022
#define R_FILEPASS   0x002F
#define R_CONTINUE   0x003C
#define R_CODEPAGE   0x0042
#define R_BOUNDSHEET 0x0085
#define R_MULRK      0x00BD
#define R_RSTRING    0x00D6
#define R_XF         0x00E0
#define R_MERGECELLS 0x00E5
#define R_SST        0x00FC
#define R_LABELSST   0x00FD
#define R_NUMBER     0x0203
#define R_LABEL      0x0204
#define R_BOOLERR    0x0205
#define R_STRING     0x0207
#define R_RK         0x027E
#define R_FORMAT     0x041E
#define R_BOF        0x0809
#define R_XF_B5      0x0243
#define R_FORMAT_B4  0x001E

typedef struct {
    uint32_t    offset; /* absolute stream offset of the sheet's BOF */
    int         type;   /* 0 worksheet, 2 chart, 6 VB module */
    const char *name;
} xls_sheet;

typedef struct {
    size_t r, c;
    ux_str s;
} xls_cell;

typedef struct {
    size_t r0, r1, c0, c1;
} xls_merge;

typedef struct {
    ux_doc        *doc;
    const uint8_t *s; /* Workbook stream */
    size_t         n;
    int            biff;     /* 8 or 5 */
    int            codepage; /* BIFF5 byte strings */
    int            date1904;
    ux_str        *sst;
    size_t         n_sst;
    int           *xf_fmt;
    size_t         n_xf, cap_xf;
    int           *fmt_id;
    char         **fmt_code;
    size_t         n_fmt, cap_fmt;
    xls_sheet     *sheets;
    size_t         n_sheets, cap_sheets;
    /* the sheet being read */
    xls_cell      *cells;
    size_t         n_cells, cap_cells;
    xls_merge     *merges;
    size_t         n_merges, cap_merges;
    int            truncated;
} xls_ctx;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static double rd_double(const uint8_t *p)
{
    uint64_t u = (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}

/* Next record at *pos: returns 0 at the end of the stream. */
static int next_rec(const xls_ctx *x, size_t *pos, unsigned *type, const uint8_t **data, size_t *len)
{
    size_t p = *pos, l;
    if (p + 4 > x->n) return 0;
    *type = rd16(x->s + p);
    l = rd16(x->s + p + 2);
    if (p + 4 + l > x->n) l = x->n - p - 4; /* truncated last record */
    *data = x->s + p + 4;
    *len = l;
    *pos = p + 4 + l;
    return 1;
}

/* A record and its CONTINUE records, merged, with the offsets where each
 * CONTINUE began (a string split there restarts with a flags byte). */
typedef struct {
    ux_buf  b;
    size_t *bounds;
    size_t  nb, capb;
} xls_merged;

static void gather(const xls_ctx *x, const uint8_t *data, size_t len, size_t *pos, xls_merged *m)
{
    unsigned t;
    const uint8_t *d;
    size_t l, p = *pos;
    ux_buf_reset(&m->b);
    m->nb = 0;
    ux_buf_put(&m->b, data, len);
    while (next_rec(x, &p, &t, &d, &l) && t == R_CONTINUE) {
        if (m->nb == m->capb) {
            size_t nc = m->capb ? m->capb * 2 : 16;
            size_t *nbp = (size_t *)realloc(m->bounds, nc * sizeof(size_t));
            if (!nbp) break;
            m->bounds = nbp;
            m->capb = nc;
        }
        m->bounds[m->nb++] = m->b.n;
        ux_buf_put(&m->b, d, l);
        *pos = p;
    }
}

typedef struct {
    const uint8_t *p;
    size_t         n, off;
    const size_t  *b;
    size_t         nb, bi;
} xls_cur;

static size_t blk_end(xls_cur *c)
{
    while (c->bi < c->nb && c->b[c->bi] <= c->off) c->bi++;
    return c->bi < c->nb ? c->b[c->bi] : c->n;
}

/* cch characters, compressed (Latin-1) or UTF-16LE, crossing CONTINUEs */
static void read_chars(xls_cur *c, size_t cch, int high, ux_buf *out)
{
    while (cch) {
        size_t end = blk_end(c), w = high ? 2 : 1, avail = (end - c->off) / w, take = cch < avail ? cch : avail, i;
        for (i = 0; i < take; i++) {
            if (high) {
                /* surrogate pairs are rare here; pair them when adjacent */
                uint32_t u = rd16(c->p + c->off);
                if (u >= 0xD800 && u < 0xDC00 && i + 1 < take) {
                    uint32_t lo = rd16(c->p + c->off + 2);
                    if (lo >= 0xDC00 && lo < 0xE000) {
                        u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                        c->off += 2;
                        i++;
                    }
                }
                if (u) ux_utf8_put(out, u);
                c->off += 2;
            } else {
                if (c->p[c->off]) ux_utf8_put(out, c->p[c->off]);
                c->off++;
            }
        }
        cch -= take;
        if (!cch || end >= c->n) break;
        c->off = end;
        high = c->p[c->off++] & 1;
    }
}

/* XLUnicodeRichExtendedString (SST) or XLUnicodeString (cch16 = 1) or
 * ShortXLUnicodeString (cch16 = 0) at the cursor. */
static void read_ustr(xls_cur *c, int cch16, ux_buf *out)
{
    size_t cch, runs = 0, ext = 0;
    uint8_t fl;
    if (c->off >= c->n) return;
    if (cch16) {
        if (c->off + 3 > c->n) { c->off = c->n; return; }
        cch = rd16(c->p + c->off);
        c->off += 2;
    } else {
        if (c->off + 2 > c->n) { c->off = c->n; return; }
        cch = c->p[c->off++];
    }
    fl = c->p[c->off++];
    if (fl & 0x08) { if (c->off + 2 > c->n) { c->off = c->n; return; } runs = rd16(c->p + c->off); c->off += 2; }
    if (fl & 0x04) { if (c->off + 4 > c->n) { c->off = c->n; return; } ext = rd32(c->p + c->off); c->off += 4; }
    read_chars(c, cch, fl & 1, out);
    if (runs * 4 + ext > c->n - c->off) c->off = c->n;
    else c->off += runs * 4 + ext;
}

/* A cell or format string: BIFF8 XLUnicodeString, BIFF5 byte string with a
 * 16-bit (cell) or 8-bit (sheet name, format) count. */
static void read_cell_str(const xls_ctx *x, const uint8_t *d, size_t n, int cch16, ux_buf *out)
{
    xls_cur c;
    memset(&c, 0, sizeof c);
    c.p = d;
    c.n = n;
    if (x->biff == 8) { read_ustr(&c, cch16, out); return; }
    {
        size_t cch, hdr = cch16 ? 2 : 1;
        if (n < hdr) return;
        cch = cch16 ? rd16(d) : d[0];
        if (cch > n - hdr) cch = n - hdr;
        ux_cp_decode(out, d + hdr, cch, x->codepage);
    }
}

static char *arena_dup(ux_doc *d, const char *s, size_t n)
{
    char *p = (char *)ux_arena_alloc(&d->arena, n + 1);
    if (!p) return NULL;
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static int grow(void **p, size_t *cap, size_t need, size_t elem)
{
    size_t nc;
    void *np;
    if (need <= *cap) return 1;
    nc = *cap ? *cap * 2 : 64;
    while (nc < need) nc *= 2;
    np = realloc(*p, nc * elem);
    if (!np) return 0;
    *p = np;
    *cap = nc;
    return 1;
}

static void read_sst(xls_ctx *x, xls_merged *m)
{
    xls_cur c;
    size_t total, i;
    ux_buf s;
    if (m->b.n < 8) return;
    total = rd32((const uint8_t *)m->b.p + 4);
    if (total > m->b.n) total = m->b.n; /* every string takes at least a byte */
    x->sst = (ux_str *)ux_arena_alloc(&x->doc->arena, (total ? total : 1) * sizeof(ux_str));
    if (!x->sst) return;
    memset(&c, 0, sizeof c);
    c.p = (const uint8_t *)m->b.p;
    c.n = m->b.n;
    c.off = 8;
    c.b = m->bounds;
    c.nb = m->nb;
    ux_buf_init(&s);
    for (i = 0; i < total && c.off < c.n; i++) {
        ux_buf_reset(&s);
        read_ustr(&c, 1, &s);
        x->sst[i] = ux_doc_str(x->doc, s.p ? s.p : "", s.n);
        x->n_sst = i + 1;
    }
    ux_buf_free(&s);
}

static int fmt_kind(const xls_ctx *x, unsigned ixfe)
{
    int id;
    size_t i;
    if (ixfe >= x->n_xf) return 0;
    id = x->xf_fmt[ixfe];
    for (i = 0; i < x->n_fmt; i++)
        if (x->fmt_id[i] == id) return ux_xlsx_fmt_kind(id, x->fmt_code[i]);
    return ux_xlsx_fmt_kind(id, NULL);
}

static void add_cell(xls_ctx *x, size_t r, size_t c, const char *s, size_t n)
{
    while (n && ux_is_space((unsigned char)*s)) { s++; n--; }
    while (n && ux_is_space((unsigned char)s[n - 1])) n--;
    if (!n) return;
    if (x->n_cells >= XLS_MAX_CELLS) { x->truncated = 1; return; }
    if (!grow((void **)&x->cells, &x->cap_cells, x->n_cells + 1, sizeof(xls_cell))) return;
    x->cells[x->n_cells].r = r;
    x->cells[x->n_cells].c = c;
    x->cells[x->n_cells].s = ux_doc_str(x->doc, s, n);
    x->n_cells++;
}

static void add_number(xls_ctx *x, size_t r, size_t c, unsigned ixfe, double v)
{
    char num[64];
    int kind = fmt_kind(x, ixfe);
    if (kind) ux_excel_date(num, sizeof num, v, kind, x->date1904);
    else ux_format_number(num, sizeof num, v);
    add_cell(x, r, c, num, strlen(num));
}

static double rk_value(uint32_t rk)
{
    double v;
    if (rk & 2) v = (double)((int32_t)rk >> 2);
    else {
        uint64_t u = (uint64_t)(rk & 0xFFFFFFFCu) << 32;
        memcpy(&v, &u, sizeof v);
    }
    return (rk & 1) ? v / 100.0 : v;
}

static const char *err_text(unsigned e)
{
    switch (e) {
    case 0x00: return "#NULL!";
    case 0x07: return "#DIV/0!";
    case 0x0F: return "#VALUE!";
    case 0x17: return "#REF!";
    case 0x1D: return "#NAME?";
    case 0x24: return "#NUM!";
    case 0x2A: return "#N/A";
    default: return "#ERR";
    }
}

static int cell_cmp(const void *a, const void *b)
{
    const xls_cell *p = (const xls_cell *)a, *q = (const xls_cell *)b;
    if (p->r != q->r) return p->r < q->r ? -1 : 1;
    if (p->c != q->c) return p->c < q->c ? -1 : 1;
    return 0;
}

/* Lay the cells of the sheet out in a dense grid and emit its regions. */
static int emit_sheet(xls_ctx *x, const char *name)
{
    size_t rows = 0, cols = 0, i, k;
    ux_str *g;
    int rc;
    if (!x->n_cells) return 0;
    qsort(x->cells, x->n_cells, sizeof(xls_cell), cell_cmp);
    for (i = 0; i < x->n_cells; i++) {
        if (x->cells[i].r + 1 > rows) rows = x->cells[i].r + 1;
        if (x->cells[i].c + 1 > cols) cols = x->cells[i].c + 1;
    }
    if (rows * cols > 4 * XLS_MAX_CELLS) { /* far-away stray cells: keep the top */
        rows = 4 * XLS_MAX_CELLS / cols;
        ux_doc_warn(x->doc, UX_E_CAP, 0, "xls: sheet %s truncated at row %zu", name, rows);
    }
    g = (ux_str *)calloc(rows * cols, sizeof(ux_str));
    if (!g) return UX_E_NOMEM;
    for (i = 0; i < x->n_cells; i++)
        if (x->cells[i].r < rows) g[x->cells[i].r * cols + x->cells[i].c] = x->cells[i].s;
    for (k = 0; k < x->n_merges; k++) {
        const xls_merge *m = &x->merges[k];
        ux_str s;
        size_t r, c;
        if (m->r0 >= rows || m->c0 >= cols) continue;
        s = g[m->r0 * cols + m->c0];
        if (!s.n || (m->r1 - m->r0 + 1) * (m->c1 - m->c0 + 1) > 100000) continue;
        for (r = m->r0; r <= m->r1 && r < rows; r++)
            for (c = m->c0; c <= m->c1 && c < cols; c++) g[r * cols + c] = s;
    }
    if (name && *name) ux_doc_add_text(x->doc, UX_HEADING, 2, name, strlen(name));
    rc = ux_emit_regions(x->doc, g, rows, cols, cols);
    free(g);
    return rc;
}

/* Read one worksheet substream starting at the BOF at pos. Returns the
 * position after its EOF. */
static size_t read_sheet(xls_ctx *x, size_t pos, const char *name, int *rc)
{
    unsigned t;
    const uint8_t *d;
    size_t l, depth = 0, frow = 0, fcol = 0;
    int want_string = 0;
    ux_buf s;
    ux_buf_init(&s);
    x->n_cells = 0;
    x->n_merges = 0;
    x->truncated = 0;
    while (next_rec(x, &pos, &t, &d, &l)) {
        if (t == R_BOF) { depth++; continue; }
        if (t == R_EOF) {
            if (depth <= 1) break;
            depth--;
            continue;
        }
        if (depth > 1) continue; /* embedded chart */
        if (t != R_STRING) want_string = 0;
        switch (t) {
        case R_LABELSST:
            if (l >= 10) {
                uint32_t i = rd32(d + 6);
                if (i < x->n_sst) add_cell(x, rd16(d), rd16(d + 2), x->sst[i].p, x->sst[i].n);
            }
            break;
        case R_LABEL:
        case R_RSTRING:
            if (l >= 8) {
                ux_buf_reset(&s);
                read_cell_str(x, d + 6, l - 6, 1, &s);
                add_cell(x, rd16(d), rd16(d + 2), s.p ? s.p : "", s.n);
            }
            break;
        case R_NUMBER:
            if (l >= 14) add_number(x, rd16(d), rd16(d + 2), rd16(d + 4), rd_double(d + 6));
            break;
        case R_RK:
            if (l >= 10) add_number(x, rd16(d), rd16(d + 2), rd16(d + 4), rk_value(rd32(d + 6)));
            break;
        case R_MULRK:
            if (l >= 6) {
                size_t row = rd16(d), col = rd16(d + 2), off = 4;
                while (off + 6 <= l - 2) {
                    add_number(x, row, col++, rd16(d + off), rk_value(rd32(d + off + 2)));
                    off += 6;
                }
            }
            break;
        case R_FORMULA:
            if (l >= 14) {
                size_t row = rd16(d), col = rd16(d + 2);
                const uint8_t *v = d + 6;
                if (v[6] == 0xFF && v[7] == 0xFF) {
                    if (v[0] == 0) { want_string = 1; frow = row; fcol = col; }
                    else if (v[0] == 1) add_cell(x, row, col, v[2] ? "TRUE" : "FALSE", v[2] ? 4 : 5);
                    else if (v[0] == 2) { const char *e = err_text(v[2]); add_cell(x, row, col, e, strlen(e)); }
                } else {
                    add_number(x, row, col, rd16(d + 4), rd_double(v));
                }
            }
            break;
        case R_STRING:
            if (want_string) {
                xls_merged m;
                memset(&m, 0, sizeof m);
                ux_buf_init(&m.b);
                gather(x, d, l, &pos, &m);
                ux_buf_reset(&s);
                if (x->biff == 8) {
                    xls_cur c;
                    memset(&c, 0, sizeof c);
                    c.p = (const uint8_t *)m.b.p;
                    c.n = m.b.n;
                    c.b = m.bounds;
                    c.nb = m.nb;
                    read_ustr(&c, 1, &s);
                } else {
                    read_cell_str(x, (const uint8_t *)m.b.p, m.b.n, 1, &s);
                }
                add_cell(x, frow, fcol, s.p ? s.p : "", s.n);
                ux_buf_free(&m.b);
                free(m.bounds);
                want_string = 0;
            }
            break;
        case R_BOOLERR:
            if (l >= 8) {
                const char *e = d[7] ? err_text(d[6]) : (d[6] ? "TRUE" : "FALSE");
                add_cell(x, rd16(d), rd16(d + 2), e, strlen(e));
            }
            break;
        case R_MERGECELLS:
            if (l >= 2) {
                size_t k, cnt = rd16(d);
                for (k = 0; k < cnt && 2 + 8 * k + 8 <= l; k++) {
                    const uint8_t *q = d + 2 + 8 * k;
                    xls_merge mg;
                    mg.r0 = rd16(q);
                    mg.r1 = rd16(q + 2);
                    mg.c0 = rd16(q + 4);
                    mg.c1 = rd16(q + 6);
                    if (mg.r1 < mg.r0 || mg.c1 < mg.c0) continue;
                    if (!grow((void **)&x->merges, &x->cap_merges, x->n_merges + 1, sizeof(xls_merge))) break;
                    x->merges[x->n_merges++] = mg;
                }
            }
            break;
        default:
            break;
        }
    }
    ux_buf_free(&s);
    if (x->truncated) ux_doc_warn(x->doc, UX_E_CAP, 0, "xls: sheet %s truncated at %zu cells", name, XLS_MAX_CELLS);
    *rc = emit_sheet(x, name);
    return pos;
}

static int read_globals(xls_ctx *x, size_t *pos, ux_err *err)
{
    unsigned t;
    const uint8_t *d;
    size_t l, p = 0;
    int first = 1;
    xls_merged m;
    ux_buf s;
    memset(&m, 0, sizeof m);
    ux_buf_init(&m.b);
    ux_buf_init(&s);
    while (next_rec(x, &p, &t, &d, &l)) {
        if (first) {
            unsigned vers;
            first = 0;
            if (t != R_BOF || l < 4) break;
            vers = rd16(d);
            x->biff = vers == 0x0500 ? 5 : 8;
            if (vers != 0x0600 && vers != 0x0500 && l >= 8) x->biff = 8;
            continue;
        }
        if (t == R_EOF) break;
        switch (t) {
        case R_FILEPASS:
            ux_buf_free(&m.b);
            free(m.bounds);
            ux_buf_free(&s);
            return ux_fail(err, UX_E_PASSWORD, p, "xls: workbook is encrypted");
        case R_CODEPAGE:
            if (l >= 2) {
                unsigned cp = rd16(d);
                x->codepage = cp == 0x8000 ? 10000 : cp == 0x8001 ? 1252 : cp == 367 ? 20127 : (int)cp;
                if (!ux_cp_supported(x->codepage)) x->codepage = 1252;
            }
            break;
        case R_DATEMODE:
            if (l >= 2) x->date1904 = rd16(d) == 1;
            break;
        case R_XF:
        case R_XF_B5:
            if (l >= 4 && grow((void **)&x->xf_fmt, &x->cap_xf, x->n_xf + 1, sizeof(int)))
                x->xf_fmt[x->n_xf++] = rd16(d + 2);
            break;
        case R_FORMAT:
        case R_FORMAT_B4:
            if (l >= 3) {
                size_t need = x->n_fmt + 1, cap = x->cap_fmt;
                ux_buf_reset(&s);
                read_cell_str(x, d + 2, l - 2, x->biff == 8, &s);
                if (grow((void **)&x->fmt_id, &cap, need, sizeof(int)) &&
                    grow((void **)&x->fmt_code, &x->cap_fmt, need, sizeof(char *))) {
                    x->fmt_id[x->n_fmt] = rd16(d);
                    x->fmt_code[x->n_fmt] = arena_dup(x->doc, s.p ? s.p : "", s.n);
                    x->n_fmt++;
                }
            }
            break;
        case R_BOUNDSHEET:
            if (l >= 7 && grow((void **)&x->sheets, &x->cap_sheets, x->n_sheets + 1, sizeof(xls_sheet))) {
                xls_sheet *sh = &x->sheets[x->n_sheets++];
                ux_buf_reset(&s);
                read_cell_str(x, d + 6, l - 6, 0, &s);
                sh->offset = rd32(d);
                sh->type = d[5];
                sh->name = arena_dup(x->doc, s.p ? s.p : "", s.n);
            }
            break;
        case R_SST:
            gather(x, d, l, &p, &m);
            read_sst(x, &m);
            break;
        default:
            break;
        }
    }
    ux_buf_free(&m.b);
    free(m.bounds);
    ux_buf_free(&s);
    if (first || !x->biff) return ux_fail(err, UX_E_FMT, 0, "xls: no BOF record (BIFF2-4 is not supported)");
    *pos = p;
    return 0;
}

int ux_parse_xls(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ux_cfb cfb;
    ux_buf wb;
    xls_ctx x;
    uint32_t idx;
    size_t pos, i, done = 0;
    int rc;
    (void)o;
    if ((rc = ux_cfb_open(&cfb, data, len, err)) != 0) return rc;
    idx = ux_cfb_find(&cfb, 0, "Workbook");
    if (idx == UX_CFB_NONE) idx = ux_cfb_find(&cfb, 0, "Book");
    if (idx == UX_CFB_NONE) {
        if (ux_cfb_find(&cfb, 0, "EncryptedPackage") != UX_CFB_NONE) {
            ux_cfb_close(&cfb);
            return ux_fail(err, UX_E_PASSWORD, UX_NOPOS, "xls: encrypted OOXML package");
        }
        ux_cfb_close(&cfb);
        return ux_fail(err, UX_E_FMT, UX_NOPOS, "xls: no Workbook stream");
    }
    ux_buf_init(&wb);
    rc = ux_cfb_read(&cfb, idx, &wb, 0);
    ux_cfb_close(&cfb);
    if (rc) { ux_buf_free(&wb); return ux_fail(err, rc, UX_NOPOS, "xls: unreadable Workbook stream"); }
    memset(&x, 0, sizeof x);
    x.doc = doc;
    x.s = (const uint8_t *)wb.p;
    x.n = wb.n;
    x.codepage = 1252;
    rc = read_globals(&x, &pos, err);
    for (i = 0; !rc && i < x.n_sheets; i++) {
        const xls_sheet *sh = &x.sheets[i];
        size_t at = sh->offset;
        int src = 0;
        /* trust the offset when it points at a BOF; else continue in order */
        if (!(at + 4 <= x.n && rd16(x.s + at) == R_BOF)) at = pos;
        while (at + 4 <= x.n && rd16(x.s + at) != R_BOF) at += 4 + rd16(x.s + at + 2);
        if (at + 4 > x.n) break;
        if (sh->type != 0) { /* chart or macro sheet: skip its substream */
            unsigned t;
            const uint8_t *d;
            size_t l, depth = 0;
            pos = at;
            while (next_rec(&x, &pos, &t, &d, &l)) {
                if (t == R_BOF) depth++;
                else if (t == R_EOF && --depth == 0) break;
            }
            continue;
        }
        if (done) {
            ux_block *pb = ux_doc_new_block(doc, UX_PAGEBREAK);
            if (pb) ux_doc_push(doc, pb);
        }
        done++;
        pos = read_sheet(&x, at, sh->name, &src);
        if (src == UX_E_NOMEM) rc = src;
    }
    free(x.xf_fmt);
    free(x.fmt_id);
    free(x.fmt_code);
    free(x.sheets);
    free(x.cells);
    free(x.merges);
    ux_buf_free(&wb);
    return rc;
}
