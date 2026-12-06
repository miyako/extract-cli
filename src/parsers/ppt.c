/* ppt.c - PowerPoint 97-2003 presentations
 *
 * The "PowerPoint Document" stream is a tree of records. Current User
 * points at the last UserEditAtom; the chain of edits gives persist
 * directories mapping object ids to stream offsets. The DocumentContainer
 * lists the slides in order (SlideListWithText); each Slide holds an
 * OfficeArt drawing whose shapes carry text boxes (TextHeaderAtom gives
 * the placeholder kind, TextChars/TextBytes the text, StyleTextProp the
 * bullets and indent levels). A group shape with table properties is a
 * table: its cells are child shapes placed by their anchors.
 */
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "extract/cfb.h"
#include "extract/utf.h"

#define RT_DOCUMENT        0x03E8
#define RT_SLIDE           0x03EE
#define RT_SLIDEPERSIST    0x03F3
#define RT_PPDRAWING       0x040C
#define RT_SLWT            0x0FF0
#define RT_USEREDIT        0x0FF5
#define RT_TEXTHEADER      0x0F9F
#define RT_TEXTCHARS       0x0FA0
#define RT_STYLETEXTPROP   0x0FA1
#define RT_TEXTBYTES       0x0FA8
#define RT_OUTLINETEXTREF  0x0F9E
#define RT_STYLETEXTPROP9  0x0FAC
#define RT_PERSISTDIR      0x1772
#define RT_CRYPTSESSION    0x2F14
#define RT_SPGR            0xF003
#define RT_SP              0xF004
#define RT_FOPT            0xF00B
#define RT_TERTFOPT        0xF122
#define RT_CHILDANCHOR     0xF00F
#define RT_CLIENTANCHOR    0xF010
#define RT_CLIENTDATA      0xF011
#define RT_CLIENTTEXTBOX   0xF00D

#define PPT_MAX_PERSIST  (1u << 20)
#define PPT_MAX_DEPTH    32
#define PPT_MAX_CELLS    10000

typedef struct {
    const uint8_t *p; /* record data */
    size_t         len;
    unsigned       ver, inst, type;
} ppt_rec;

typedef struct {
    int            type; /* TextHeaderAtom txType, -1 unknown */
    const uint8_t *text;
    size_t         tlen;
    int            wide; /* TextChars (UTF-16) or TextBytes */
    const uint8_t *style;
    size_t         slen;
} ppt_text;

typedef struct {
    double   l, t, r, b;
    ux_str   s;
} ppt_cell;

typedef struct {
    ux_doc        *doc;
    const uint8_t *s;
    size_t         n;
    uint32_t      *persist;
    size_t         n_persist;
    /* outline texts of the slide being read (SlideListWithText) */
    ppt_text      *outline;
    size_t         n_outline, cap_outline;
    unsigned       list_id;
    int            in_list;
} ppt_ctx;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* record at p within [p, end); 0 if there is no complete header */
static int rec_at(const uint8_t *p, const uint8_t *end, ppt_rec *r)
{
    size_t len;
    if (end - p < 8) return 0;
    r->ver = rd16(p) & 0xF;
    r->inst = rd16(p) >> 4;
    r->type = rd16(p + 2);
    len = rd32(p + 4);
    if (len > (size_t)(end - p - 8)) len = (size_t)(end - p - 8);
    r->p = p + 8;
    r->len = len;
    return 1;
}

/* first child of a container with the given type */
static int find_child(const ppt_rec *parent, unsigned type, ppt_rec *out)
{
    const uint8_t *p = parent->p, *end = parent->p + parent->len;
    ppt_rec r;
    while (rec_at(p, end, &r)) {
        if (r.type == type) { *out = r; return 1; }
        p = r.p + r.len;
    }
    return 0;
}

static int rec_at_offset(const ppt_ctx *c, size_t off, unsigned type, ppt_rec *r)
{
    if (off >= c->n || !rec_at(c->s + off, c->s + c->n, r)) return 0;
    return r->type == type;
}

/* -------------------------------------------------- persist directory */

static void read_persist(ppt_ctx *c, uint32_t edit_off, uint32_t *doc_ref)
{
    uint32_t edits[256];
    size_t ne = 0, k;
    ppt_rec r;
    uint32_t off = edit_off;
    *doc_ref = 0;
    while (ne < 256 && rec_at_offset(c, off, RT_USEREDIT, &r) && r.len >= 20) {
        uint32_t last = rd32(r.p + 8);
        if (!ne) *doc_ref = rd32(r.p + 16);
        edits[ne++] = rd32(r.p + 12);
        if (last >= off) break; /* chains go backwards */
        off = last;
    }
    for (k = ne; k-- > 0;) { /* oldest first: newer entries override */
        const uint8_t *p, *end;
        if (!rec_at_offset(c, edits[k], RT_PERSISTDIR, &r)) continue;
        p = r.p;
        end = r.p + r.len;
        while (end - p >= 4) {
            uint32_t h = rd32(p), id = h & 0xFFFFF, cnt = h >> 20, i;
            p += 4;
            for (i = 0; i < cnt && end - p >= 4; i++, p += 4) {
                uint32_t pid = id + i;
                if (pid >= PPT_MAX_PERSIST) continue;
                if (pid >= c->n_persist) {
                    size_t nn = pid + 64;
                    uint32_t *np = (uint32_t *)realloc(c->persist, nn * sizeof(uint32_t));
                    if (!np) return;
                    memset(np + c->n_persist, 0xFF, (nn - c->n_persist) * sizeof(uint32_t));
                    c->persist = np;
                    c->n_persist = nn;
                }
                c->persist[pid] = rd32(p);
            }
        }
    }
}

static int persist_rec(const ppt_ctx *c, uint32_t id, unsigned type, ppt_rec *r)
{
    if (id >= c->n_persist || c->persist[id] == 0xFFFFFFFFu) return 0;
    return rec_at_offset(c, c->persist[id], type, r);
}

/* ------------------------------------------------------------- text */

typedef struct {
    int bullet; /* -1 inherit, 0 no, 1 yes */
    int level;
} ppt_para;

/* Paragraph properties from a StyleTextPropAtom, one per paragraph. */
static void para_props(const ppt_text *t, size_t nchars, ppt_para *pp, size_t np)
{
    const uint8_t *p = t->style, *end = t->style + t->slen;
    size_t para = 0, i;
    for (i = 0; i < np; i++) { pp[i].bullet = -1; pp[i].level = 0; }
    if (!p) return;
    while (para < np && end - p >= 10) {
        uint32_t count = rd32(p), mask;
        int level = rd16(p + 4), bullet = -1;
        size_t covered = 0;
        mask = rd32(p + 6);
        p += 10;
#define SKIP(nb) do { if ((size_t)(end - p) < (nb)) return; p += (nb); } while (0)
        if (mask & 0x000F) {
            if (end - p < 2) return;
            if (mask & 1) bullet = rd16(p) & 1;
            p += 2;
        }
        if (mask & 0x0080) SKIP(2);
        if (mask & 0x0010) SKIP(2);
        if (mask & 0x0040) SKIP(2);
        if (mask & 0x0020) SKIP(4);
        if (mask & 0x0800) SKIP(2);
        if (mask & 0x1000) SKIP(2);
        if (mask & 0x2000) SKIP(2);
        if (mask & 0x4000) SKIP(2);
        if (mask & 0x0100) SKIP(2);
        if (mask & 0x0400) SKIP(2);
        if (mask & 0x8000) SKIP(2);
        if (mask & 0x100000) {
            size_t ntab;
            if (end - p < 2) return;
            ntab = rd16(p);
            SKIP(2 + 4 * ntab);
        }
        if (mask & 0x10000) SKIP(2);
        if (mask & 0xE0000) SKIP(2);
        if (mask & 0x200000) SKIP(2);
#undef SKIP
        /* the run covers `count` characters: assign it to the paragraphs
         * it touches (each paragraph ends with its '\r') */
        while (para < np && covered < count) {
            size_t k, len = 0;
            pp[para].bullet = bullet;
            pp[para].level = level > 8 ? 8 : level;
            /* length of this paragraph including its terminator */
            {
                size_t pos = 0, q = 0;
                for (k = 0; k < nchars; k++) {
                    unsigned ch = t->wide ? rd16(t->text + 2 * k) : t->text[k];
                    if (q == para) {
                        len++;
                        if (ch == '\r') break;
                    }
                    if (ch == '\r') q++;
                    pos++;
                }
                (void)pos;
                if (len == 0) len = 1;
            }
            covered += len;
            para++;
        }
    }
}

/* any automatic numbering in the shape's PP9 paragraph extensions */
static int has_autonumber(const uint8_t *p, size_t n, int depth)
{
    const uint8_t *end = p + n;
    ppt_rec r;
    if (depth > 8) return 0;
    while (rec_at(p, end, &r)) {
        if (r.type == RT_STYLETEXTPROP9) {
            /* entries start with TextPFException9 masks: bit 24 hasScheme, 25 scheme */
            size_t i;
            for (i = 0; i + 4 <= r.len; i++) {
                uint32_t m = rd32(r.p + i);
                if ((m & 0x03000000u) && !(m & 0xFC7FFFFFu)) return 1;
            }
        } else if (r.ver == 0xF || r.type == 0x1388 || r.type == 0x138A || r.type == 0x138B) {
            if (r.type == 0x138B || r.ver == 0xF) {
                if (has_autonumber(r.p, r.len, depth + 1)) return 1;
            }
        }
        p = r.p + r.len;
    }
    return 0;
}

static size_t text_chars(const ppt_text *t) { return t->wide ? t->tlen / 2 : t->tlen; }

/* Append paragraph `para` of t to out ('\v' becomes a line break). */
static void para_text(const ppt_text *t, size_t para, ux_buf *out)
{
    size_t k, q = 0, n = text_chars(t);
    for (k = 0; k < n; k++) {
        uint32_t ch = t->wide ? rd16(t->text + 2 * k) : t->text[k];
        if (ch == '\r') {
            if (q == para) break;
            q++;
            continue;
        }
        if (q != para) continue;
        if (t->wide && ch >= 0xD800 && ch < 0xDC00 && k + 1 < n) {
            uint32_t lo = rd16(t->text + 2 * k + 2);
            if (lo >= 0xDC00 && lo < 0xE000) { ch = 0x10000 + ((ch - 0xD800) << 10) + (lo - 0xDC00); k++; }
        }
        if (ch == 0x0B) ux_buf_putc(out, '\n');
        else if (ch == '\t') ux_buf_putc(out, '\t');
        else if (ch >= 0x20) ux_utf8_put(out, ch);
    }
}

static size_t para_count(const ppt_text *t)
{
    size_t k, n = text_chars(t), cnt = 1;
    for (k = 0; k < n; k++)
        if ((t->wide ? rd16(t->text + 2 * k) : t->text[k]) == '\r') cnt++;
    return cnt;
}

static ux_block *add_trimmed(ux_doc *d, ux_kind kind, int level, const char *s, size_t n)
{
    ux_buf clean;
    ux_block *b = NULL;
    ux_buf_init(&clean);
    ux_collapse_ws(&clean, s, n);
    if (clean.n) b = ux_doc_add_text(d, kind, level, clean.p, clean.n);
    ux_buf_free(&clean);
    return b;
}

static void emit_text(ppt_ctx *c, const ppt_text *t, int numbered)
{
    size_t np = para_count(t), i;
    ppt_para *pp;
    ux_buf b;
    int title = t->type == 0 || t->type == 6;
    int body = t->type == 1 || t->type == 7 || t->type == 8;
    if (t->type == 2) return; /* notes */
    pp = (ppt_para *)calloc(np, sizeof *pp);
    if (!pp) return;
    para_props(t, text_chars(t), pp, np);
    ux_buf_init(&b);
    if (title) {
        for (i = 0; i < np; i++) {
            if (b.n) ux_buf_putc(&b, ' ');
            para_text(t, i, &b);
        }
        if (add_trimmed(c->doc, UX_HEADING, 1, b.p ? b.p : "", b.n)) c->in_list = 0;
    } else {
        for (i = 0; i < np; i++) {
            int bullet = pp[i].bullet >= 0 ? pp[i].bullet : body;
            ux_block *blk;
            ux_buf_reset(&b);
            para_text(t, i, &b);
            if (bullet) {
                blk = add_trimmed(c->doc, UX_LIST_ITEM, pp[i].level, b.p ? b.p : "", b.n);
                if (blk) {
                    char *q = (char *)blk->text.p;
                    size_t k;
                    if (!c->in_list) c->list_id = ux_doc_new_list(c->doc);
                    c->in_list = 1;
                    blk->list_id = c->list_id;
                    blk->ordered = numbered;
                    for (k = 0; k < blk->text.n; k++)
                        if (q[k] == '\n' || q[k] == '\t') q[k] = ' ';
                }
            } else if (add_trimmed(c->doc, UX_PARAGRAPH, 0, b.p ? b.p : "", b.n)) {
                c->in_list = 0;
            }
        }
    }
    ux_buf_free(&b);
    free(pp);
}

/* Text of a shape: its ClientTextbox, or the slide outline text it
 * references. Returns 1 if t was filled. */
static int shape_text(const ppt_ctx *c, const ppt_rec *sp, ppt_text *t)
{
    ppt_rec box, r;
    const uint8_t *p, *end;
    int have = 0;
    memset(t, 0, sizeof *t);
    t->type = -1;
    if (!find_child(sp, RT_CLIENTTEXTBOX, &box)) return 0;
    p = box.p;
    end = box.p + box.len;
    while (rec_at(p, end, &r)) {
        switch (r.type) {
        case RT_TEXTHEADER:
            if (have) return 1; /* a second text: keep the first */
            if (r.len >= 4) t->type = (int)rd32(r.p);
            break;
        case RT_TEXTCHARS: t->text = r.p; t->tlen = r.len; t->wide = 1; have = 1; break;
        case RT_TEXTBYTES: t->text = r.p; t->tlen = r.len; t->wide = 0; have = 1; break;
        case RT_STYLETEXTPROP: t->style = r.p; t->slen = r.len; break;
        case RT_OUTLINETEXTREF:
            if (r.len >= 4) {
                uint32_t idx = rd32(r.p);
                if (idx < c->n_outline) {
                    *t = c->outline[idx];
                    return t->text != NULL;
                }
            }
            break;
        default: break;
        }
        p = r.p + r.len;
    }
    return have;
}

/* OfficeArt property tables of a shape contain property id pid */
static int has_prop(const ppt_rec *sp, unsigned pid)
{
    const uint8_t *p = sp->p, *end = sp->p + sp->len;
    ppt_rec r;
    while (rec_at(p, end, &r)) {
        if (r.type == RT_FOPT || r.type == RT_TERTFOPT) {
            size_t i;
            for (i = 0; i < r.inst && 6 * i + 6 <= r.len; i++)
                if ((rd16(r.p + 6 * i) & 0x3FFF) == pid) return 1;
        }
        p = r.p + r.len;
    }
    return 0;
}

static int shape_anchor(const ppt_rec *sp, double *l, double *t, double *r, double *b)
{
    ppt_rec a;
    if (find_child(sp, RT_CHILDANCHOR, &a) && a.len >= 16) {
        *l = (int32_t)rd32(a.p);
        *t = (int32_t)rd32(a.p + 4);
        *r = (int32_t)rd32(a.p + 8);
        *b = (int32_t)rd32(a.p + 12);
        return *r > *l && *b > *t;
    }
    if (find_child(sp, RT_CLIENTANCHOR, &a) && a.len >= 8) { /* top, left, right, bottom */
        *t = (int16_t)rd16(a.p);
        *l = (int16_t)rd16(a.p + 2);
        *r = (int16_t)rd16(a.p + 4);
        *b = (int16_t)rd16(a.p + 6);
        return *r > *l && *b > *t;
    }
    return 0;
}

static int dbl_cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static size_t uniq(double *v, size_t n)
{
    size_t i, k = 0;
    qsort(v, n, sizeof *v, dbl_cmp);
    for (i = 0; i < n; i++)
        if (!k || v[i] - v[k - 1] > 0.5) v[k++] = v[i];
    return k;
}

static size_t index_of(const double *v, size_t n, double x)
{
    size_t i, best = 0;
    double bd = -1;
    for (i = 0; i < n; i++) {
        double d = v[i] > x ? v[i] - x : x - v[i];
        if (bd < 0 || d < bd) { bd = d; best = i; }
    }
    return best;
}

static void emit_table(ppt_ctx *c, const ppt_cell *cells, size_t nc)
{
    double *xs, *ys;
    size_t nx = 0, ny = 0, i, rows, cols;
    ux_block *b;
    if (!nc) return;
    xs = (double *)malloc(2 * nc * sizeof(double));
    ys = (double *)malloc(2 * nc * sizeof(double));
    if (!xs || !ys) { free(xs); free(ys); return; }
    for (i = 0; i < nc; i++) {
        xs[nx++] = cells[i].l;
        xs[nx++] = cells[i].r;
        ys[ny++] = cells[i].t;
        ys[ny++] = cells[i].b;
    }
    nx = uniq(xs, nx);
    ny = uniq(ys, ny);
    rows = ny > 1 ? ny - 1 : 1;
    cols = nx > 1 ? nx - 1 : 1;
    if (rows * cols <= 4 * PPT_MAX_CELLS && (b = ux_doc_new_block(c->doc, UX_TABLE)) != NULL &&
        ux_doc_table_alloc(b, c->doc, rows, cols)) {
        for (i = 0; i < nc; i++) {
            size_t c0 = index_of(xs, nx, cells[i].l), c1 = index_of(xs, nx, cells[i].r);
            size_t r0 = index_of(ys, ny, cells[i].t), r1 = index_of(ys, ny, cells[i].b), rr, cc;
            if (c1 <= c0) c1 = c0 + 1;
            if (r1 <= r0) r1 = r0 + 1;
            for (rr = r0; rr < r1 && rr < rows; rr++)
                for (cc = c0; cc < c1 && cc < cols; cc++) b->cells[rr * cols + cc] = cells[i].s;
        }
        b->header_rows = 1;
        ux_doc_push(c->doc, b);
        c->in_list = 0;
    }
    free(xs);
    free(ys);
}

static void walk_group(ppt_ctx *c, const ppt_rec *grp, int depth);

static void table_group(ppt_ctx *c, const ppt_rec *grp)
{
    const uint8_t *p = grp->p, *end = grp->p + grp->len;
    ppt_rec r;
    ppt_cell *cells = NULL;
    size_t nc = 0, cap = 0, k;
    int first = 1;
    ux_buf b;
    ux_buf_init(&b);
    while (rec_at(p, end, &r)) {
        p = r.p + r.len;
        if (r.type != RT_SP) continue;
        if (first) { first = 0; continue; } /* the group's own shape */
        {
            ppt_cell cell;
            ppt_text t;
            if (!shape_anchor(&r, &cell.l, &cell.t, &cell.r, &cell.b)) continue;
            ux_buf_reset(&b);
            if (shape_text(c, &r, &t)) {
                size_t np = para_count(&t);
                for (k = 0; k < np; k++) {
                    if (b.n) ux_buf_putc(&b, ' ');
                    para_text(&t, k, &b);
                }
            }
            {
                ux_buf clean;
                ux_buf_init(&clean);
                ux_collapse_ws(&clean, b.p ? b.p : "", b.n);
                cell.s = ux_doc_str(c->doc, clean.p ? clean.p : "", clean.n);
                ux_buf_free(&clean);
            }
            if (nc >= PPT_MAX_CELLS) break;
            if (nc == cap) {
                size_t ncap = cap ? cap * 2 : 32;
                ppt_cell *np = (ppt_cell *)realloc(cells, ncap * sizeof *np);
                if (!np) break;
                cells = np;
                cap = ncap;
            }
            cells[nc++] = cell;
        }
    }
    emit_table(c, cells, nc);
    free(cells);
    ux_buf_free(&b);
}

typedef struct {
    ppt_rec r;
    double  top, left;
    size_t  seq;
} ppt_item;

static int item_cmp(const void *a, const void *b)
{
    const ppt_item *x = (const ppt_item *)a, *y = (const ppt_item *)b;
    if (x->top != y->top) return x->top < y->top ? -1 : 1;
    if (x->left != y->left) return x->left < y->left ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static void emit_shape(ppt_ctx *c, const ppt_rec *r, int depth)
{
    ppt_text t;
    if (r->type == RT_SPGR) { walk_group(c, r, depth + 1); return; }
    if (shape_text(c, r, &t)) {
        ppt_rec cd;
        int numbered = find_child(r, RT_CLIENTDATA, &cd) && has_autonumber(cd.p, cd.len, 0);
        emit_text(c, &t, numbered);
    }
}

/* Shapes of a group. On the slide itself they are read top to bottom,
 * then left to right, as docling orders them; inside a group in
 * drawing order. */
static void walk_group(ppt_ctx *c, const ppt_rec *grp, int depth)
{
    const uint8_t *p = grp->p, *end = grp->p + grp->len;
    ppt_rec r;
    ppt_item *items = NULL;
    size_t n = 0, cap = 0, i;
    int first = 1;
    if (depth > PPT_MAX_DEPTH) return;
    /* the first shape of a group describes the group itself */
    if (rec_at(p, end, &r) && r.type == RT_SP && has_prop(&r, 0x039F)) {
        table_group(c, grp);
        return;
    }
    while (rec_at(p, end, &r)) {
        p = r.p + r.len;
        if (r.type != RT_SPGR && r.type != RT_SP) continue;
        if (r.type == RT_SP && first) { first = 0; continue; }
        first = 0;
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 16;
            ppt_item *ni = (ppt_item *)realloc(items, nc * sizeof *ni);
            if (!ni) break;
            items = ni;
            cap = nc;
        }
        items[n].r = r;
        items[n].seq = n;
        items[n].top = items[n].left = 0;
        if (depth == 0) {
            double l, t, rr, b;
            ppt_rec own;
            const ppt_rec *sp = &r;
            if (r.type == RT_SPGR && find_child(&r, RT_SP, &own)) sp = &own;
            if (shape_anchor(sp, &l, &t, &rr, &b)) { items[n].top = t; items[n].left = l; }
        }
        n++;
    }
    if (depth == 0 && n > 1) qsort(items, n, sizeof *items, item_cmp);
    for (i = 0; i < n; i++) emit_shape(c, &items[i].r, depth);
    free(items);
}

static void read_slide(ppt_ctx *c, const ppt_rec *slide)
{
    ppt_rec dr, dg, grp;
    if (!find_child(slide, RT_PPDRAWING, &dr)) goto outline;
    if (!find_child(&dr, 0xF002, &dg) || !find_child(&dg, RT_SPGR, &grp)) goto outline;
    walk_group(c, &grp, 0);
    return;
outline: { /* no drawing: the outline text is all there is */
        size_t i;
        for (i = 0; i < c->n_outline; i++)
            if (c->outline[i].text) emit_text(c, &c->outline[i], 0);
    }
}

static void add_outline(ppt_ctx *c, const ppt_text *t)
{
    if (c->n_outline == c->cap_outline) {
        size_t nc = c->cap_outline ? c->cap_outline * 2 : 16;
        ppt_text *np = (ppt_text *)realloc(c->outline, nc * sizeof *np);
        if (!np) return;
        c->outline = np;
        c->cap_outline = nc;
    }
    c->outline[c->n_outline++] = *t;
}

static void page_break(ppt_ctx *c, size_t *slides)
{
    if (*slides) {
        ux_block *pb = ux_doc_new_block(c->doc, UX_PAGEBREAK);
        if (pb) ux_doc_push(c->doc, pb);
    }
    (*slides)++;
    c->in_list = 0;
}

/* Slides in SlideListWithText order, each with its outline texts. */
static size_t read_slides(ppt_ctx *c, const ppt_rec *docr)
{
    const uint8_t *p = docr->p, *end = docr->p + docr->len;
    ppt_rec r;
    size_t slides = 0;
    while (rec_at(p, end, &r)) {
        p = r.p + r.len;
        if (r.type == RT_SLWT && r.inst == 0) {
            const uint8_t *q = r.p, *qe = r.p + r.len;
            ppt_rec e;
            uint32_t ref = 0;
            int have = 0;
            ppt_text t;
            memset(&t, 0, sizeof t);
            t.type = -1;
            for (;;) {
                int more = rec_at(q, qe, &e);
                if (!more || e.type == RT_SLIDEPERSIST) {
                    if (t.text) add_outline(c, &t);
                    if (have) {
                        ppt_rec s;
                        page_break(c, &slides);
                        if (persist_rec(c, ref, RT_SLIDE, &s)) read_slide(c, &s);
                        else {
                            size_t i;
                            for (i = 0; i < c->n_outline; i++) emit_text(c, &c->outline[i], 0);
                        }
                    }
                    if (!more) break;
                    c->n_outline = 0;
                    memset(&t, 0, sizeof t);
                    t.type = -1;
                    have = e.len >= 4;
                    ref = have ? rd32(e.p) : 0;
                } else if (e.type == RT_TEXTHEADER) {
                    if (t.text) add_outline(c, &t);
                    memset(&t, 0, sizeof t);
                    t.type = e.len >= 4 ? (int)rd32(e.p) : -1;
                } else if (e.type == RT_TEXTCHARS || e.type == RT_TEXTBYTES) {
                    t.text = e.p;
                    t.tlen = e.len;
                    t.wide = e.type == RT_TEXTCHARS;
                } else if (e.type == RT_STYLETEXTPROP) {
                    t.style = e.p;
                    t.slen = e.len;
                }
                q = e.p + e.len;
            }
        }
    }
    return slides;
}

int ux_parse_ppt(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ux_cfb cfb;
    ux_buf ps, cu;
    ppt_ctx c;
    uint32_t idx, edit = 0, doc_ref = 0;
    ppt_rec docr, r;
    size_t slides = 0;
    int rc;
    (void)o;
    if ((rc = ux_cfb_open(&cfb, data, len, err)) != 0) return rc;
    idx = ux_cfb_find(&cfb, 0, "PowerPoint Document");
    if (idx == UX_CFB_NONE) {
        rc = ux_cfb_find(&cfb, 0, "EncryptedPackage") != UX_CFB_NONE
                 ? ux_fail(err, UX_E_PASSWORD, UX_NOPOS, "ppt: encrypted OOXML package")
                 : ux_fail(err, UX_E_FMT, UX_NOPOS, "ppt: no PowerPoint Document stream");
        ux_cfb_close(&cfb);
        return rc;
    }
    ux_buf_init(&ps);
    ux_buf_init(&cu);
    if ((rc = ux_cfb_read(&cfb, idx, &ps, 0)) != 0) {
        ux_cfb_close(&cfb);
        ux_buf_free(&ps);
        return ux_fail(err, rc, UX_NOPOS, "ppt: unreadable PowerPoint Document stream");
    }
    idx = ux_cfb_find(&cfb, 0, "Current User");
    if (idx != UX_CFB_NONE && ux_cfb_read(&cfb, idx, &cu, 1 << 20) == 0 && cu.n >= 20) {
        uint32_t token = rd32((const uint8_t *)cu.p + 12);
        if (token == 0xF3D1C4DFu) {
            ux_cfb_close(&cfb);
            ux_buf_free(&ps);
            ux_buf_free(&cu);
            return ux_fail(err, UX_E_PASSWORD, UX_NOPOS, "ppt: presentation is encrypted");
        }
        edit = rd32((const uint8_t *)cu.p + 16);
    }
    ux_cfb_close(&cfb);
    ux_buf_free(&cu);
    memset(&c, 0, sizeof c);
    c.doc = doc;
    c.s = (const uint8_t *)ps.p;
    c.n = ps.n;
    if (!rec_at_offset(&c, edit, RT_USEREDIT, &r)) { /* find the last UserEditAtom by scanning */
        size_t off = 0;
        edit = 0xFFFFFFFFu;
        while (rec_at(c.s + off, c.s + c.n, &r)) {
            if (r.type == RT_USEREDIT) edit = (uint32_t)off;
            off = (size_t)(r.p + r.len - c.s);
        }
    }
    if (rec_at_offset(&c, edit, RT_USEREDIT, &r) && r.len >= 32 && rd32(r.p + 28)) {
        ux_buf_free(&ps);
        return ux_fail(err, UX_E_PASSWORD, edit, "ppt: presentation is encrypted");
    }
    read_persist(&c, edit, &doc_ref);
    if (persist_rec(&c, doc_ref, RT_DOCUMENT, &docr)) slides = read_slides(&c, &docr);
    if (!slides) { /* no usable directory: slides in stream order */
        size_t off = 0;
        while (rec_at(c.s + off, c.s + c.n, &r)) {
            if (r.type == RT_SLIDE) {
                c.n_outline = 0;
                page_break(&c, &slides);
                read_slide(&c, &r);
            }
            off = (size_t)(r.p + r.len - c.s);
        }
    }
    free(c.persist);
    free(c.outline);
    ux_buf_free(&ps);
    return 0;
}
