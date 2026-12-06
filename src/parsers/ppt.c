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
#include <limits.h>
#include <math.h>
#include <stdio.h>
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
    size_t         page;
    double         slide_w, slide_h; /* EMU */
    uint32_t      *notes_ids;        /* pairs: notes id, persist id */
    size_t         n_notes_ids;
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
        if (ch == 0x0B) ux_buf_putc(out, ' '); /* a line break: docling reads a space */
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

/* a box on the slide in EMU, as LibreOffice exports it (master units to
 * 1/100 mm to EMU), which is what docling reads after converting a .ppt */
typedef struct {
    int    ok;
    double l, t, r, b;
} ppt_box;

static double ppt_emu(double mu)
{
    double h = mu * 1587.5 / 360.0;
    return (h < 0 ? -floor(-h + 0.5) : floor(h + 0.5)) * 360.0;
}

/* Python's str.isspace() over UTF-8 */
static int ppt_blank(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint32_t u;
        i += ux_utf8_next((const uint8_t *)s + i, n - i, &u);
        if (!((u >= 9 && u <= 13) || (u >= 0x1c && u <= 0x20) || u == 0x85 || u == 0xA0 || u == 0x1680 ||
              (u >= 0x2000 && u <= 0x200A) || u == 0x2028 || u == 0x2029 || u == 0x202F || u == 0x205F || u == 0x3000))
            return 0;
    }
    return 1;
}

static void ppt_prov(const ppt_ctx *c, ux_block *b, const ppt_box *box)
{
    b->prov.page = c->page;
    b->prov.has_bbox = 1;
    b->prov.topleft = 2;
    if (box && box->ok) {
        b->prov.l = box->l;
        b->prov.t = box->t;
        b->prov.r = box->r;
        b->prov.b = box->b;
    } else {
        b->prov.l = b->prov.t = 0;
        b->prov.r = c->slide_w;
        b->prov.b = c->slide_h;
    }
}

/* The paragraphs of a text box as docling's pptx backend reads them: a
 * title per paragraph of a title placeholder, list items by their bullet
 * (nested by indent level), other paragraphs with their text as is. */
static void emit_text(ppt_ctx *c, const ppt_text *t, int numbered, const ppt_box *box)
{
    size_t np = para_count(t), i;
    ppt_para *pp;
    ux_buf b;
    int title = t->type == 0 || t->type == 6;
    int body = t->type == 1 || t->type == 7 || t->type == 8;
    int any = 0, nol = 0;
    struct { int level; unsigned id; long counter; } ol[16];
    if (t->type == 2) return; /* notes */
    pp = (ppt_para *)calloc(np, sizeof *pp);
    if (!pp) return;
    para_props(t, text_chars(t), pp, np);
    ux_buf_init(&b);
    for (i = 0; i < np && !any; i++) {
        ux_buf_reset(&b);
        para_text(t, i, &b);
        any = !ppt_blank(b.p ? b.p : "", b.n);
    }
    for (i = 0; any && i < np; i++) {
        int bullet = title ? 0 : pp[i].bullet >= 0 ? pp[i].bullet : body;
        ux_block *blk;
        ux_buf_reset(&b);
        para_text(t, i, &b);
        if (bullet) {
            int lvl = pp[i].level;
            char marker[24] = "";
            while (nol > 1 && ol[nol - 1].level > lvl) nol--;
            if (!nol || (lvl > ol[nol - 1].level && nol < 16)) {
                ol[nol].level = lvl;
                ol[nol].id = ux_doc_new_list(c->doc);
                ol[nol].counter = 0;
                nol++;
            }
            if (numbered) snprintf(marker, sizeof marker, "%ld.", ++ol[nol - 1].counter);
            if (!(blk = ux_doc_add_text(c->doc, UX_LIST_ITEM, nol - 1, b.p ? b.p : "", b.n))) break;
            blk->list_id = ol[nol - 1].id;
            blk->ordered = numbered;
            blk->marker = ux_doc_str(c->doc, marker, strlen(marker));
        } else {
            nol = 0;
            if (!(blk = ux_doc_add_text(c->doc, title ? UX_HEADING : UX_PARAGRAPH, 1, b.p ? b.p : "", b.n))) break;
        }
        ppt_prov(c, blk, box);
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
        return *r >= *l && *b >= *t;
    }
    if (find_child(sp, RT_CLIENTANCHOR, &a) && a.len >= 16) { /* RectStruct: top, left, right, bottom */
        *t = (int32_t)rd32(a.p);
        *l = (int32_t)rd32(a.p + 4);
        *r = (int32_t)rd32(a.p + 8);
        *b = (int32_t)rd32(a.p + 12);
        return *r >= *l && *b >= *t;
    }
    if (find_child(sp, RT_CLIENTANCHOR, &a) && a.len >= 8) { /* SmallRectStruct */
        *t = (int16_t)rd16(a.p);
        *l = (int16_t)rd16(a.p + 2);
        *r = (int16_t)rd16(a.p + 4);
        *b = (int16_t)rd16(a.p + 6);
        return *r >= *l && *b >= *t;
    }
    return 0;
}

/* from a group's coordinate space to the slide's (master units) */
typedef struct {
    double ox, oy, sx, sy;
} ppt_xf;

static void ppt_box_of(const ppt_rec *sp, const ppt_xf *xf, ppt_box *box)
{
    double l, t, r, b;
    box->ok = shape_anchor(sp, &l, &t, &r, &b);
    if (!box->ok) return;
    box->l = ppt_emu(xf->ox + l * xf->sx);
    box->r = ppt_emu(xf->ox + r * xf->sx);
    box->t = ppt_emu(xf->oy + t * xf->sy);
    box->b = ppt_emu(xf->oy + b * xf->sy);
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

/* A table as docling reads it: the first row is the header, cells with
 * text are listed with their span, empty ones are not. */
static void emit_table(ppt_ctx *c, const ppt_cell *cells, size_t nc, const ppt_box *box)
{
    double *xs, *ys;
    size_t nx = 0, ny = 0, i, rows, cols, n_m = 0, filled = 0;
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
        ux_doc_table_alloc(b, c->doc, rows, cols) &&
        (b->merges = (ux_range *)ux_arena_alloc(&c->doc->arena, nc * sizeof *b->merges)) != NULL) {
        for (i = 0; i < nc; i++) {
            size_t c0 = index_of(xs, nx, cells[i].l), c1 = index_of(xs, nx, cells[i].r);
            size_t r0 = index_of(ys, ny, cells[i].t), r1 = index_of(ys, ny, cells[i].b), rr, cc;
            if (c1 <= c0) c1 = c0 + 1;
            if (r1 <= r0) r1 = r0 + 1;
            if (r1 > rows) r1 = rows;
            if (c1 > cols) c1 = cols;
            if (!cells[i].s.n || r0 >= rows || c0 >= cols) continue;
            for (rr = r0; rr < r1; rr++)
                for (cc = c0; cc < c1; cc++) b->cells[rr * cols + cc] = cells[i].s;
            if (r1 - r0 > 1 || c1 - c0 > 1) {
                b->merges[n_m].r0 = r0;
                b->merges[n_m].c0 = c0;
                b->merges[n_m].r1 = r1 - 1;
                b->merges[n_m].c1 = c1 - 1;
                n_m++;
            }
            filled++;
        }
        b->n_merges = n_m;
        b->header_rows = 1;
        b->sparse = 1;
        ppt_prov(c, b, box);
        if (filled) ux_doc_push(c->doc, b);
    }
    free(xs);
    free(ys);
}

static void walk_group(ppt_ctx *c, const ppt_rec *grp, const ppt_xf *xf, int depth);

/* the text of a shape as python-pptx gives it: paragraphs joined by "\n",
 * stripped */
static ux_str shape_plain_text(ppt_ctx *c, const ppt_text *t, char sep)
{
    ux_buf b;
    size_t k, np = para_count(t), i = 0, n;
    ux_str out;
    ux_buf_init(&b);
    for (k = 0; k < np; k++) {
        if (k) ux_buf_putc(&b, sep);
        para_text(t, k, &b);
    }
    n = b.n;
    while (i < n && ppt_blank(b.p + i, 1)) i++;
    while (n > i && ppt_blank(b.p + n - 1, 1)) n--;
    out = ux_doc_str(c->doc, b.p ? b.p + i : "", n - i);
    ux_buf_free(&b);
    return out;
}

static void table_group(ppt_ctx *c, const ppt_rec *grp, const ppt_box *box)
{
    const uint8_t *p = grp->p, *end = grp->p + grp->len;
    ppt_rec r;
    ppt_cell *cells = NULL;
    size_t nc = 0, cap = 0;
    int first = 1;
    while (rec_at(p, end, &r)) {
        p = r.p + r.len;
        if (r.type != RT_SP) continue;
        if (first) { first = 0; continue; } /* the group's own shape */
        {
            ppt_cell cell;
            ppt_text t;
            if (!shape_anchor(&r, &cell.l, &cell.t, &cell.r, &cell.b)) continue;
            cell.s.p = "";
            cell.s.n = 0;
            if (shape_text(c, &r, &t)) cell.s = shape_plain_text(c, &t, '\n');
            if (!cell.s.p) break;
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
    emit_table(c, cells, nc, box);
    free(cells);
}

typedef struct {
    ppt_rec r;
    long long top, left;
    size_t  seq;
} ppt_item;

static int item_top(const void *a, const void *b)
{
    const ppt_item *x = (const ppt_item *)a, *y = (const ppt_item *)b;
    if (x->top != y->top) return x->top < y->top ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static int item_left(const void *a, const void *b)
{
    const ppt_item *x = (const ppt_item *)a, *y = (const ppt_item *)b;
    if (x->left != y->left) return x->left < y->left ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

/* the transform into a group's child space: its FSPGR rectangle onto its anchor */
static void group_xf(const ppt_rec *grp, const ppt_xf *xf, ppt_xf *out)
{
    ppt_rec own, g;
    double l, t, r, b;
    *out = *xf;
    if (!rec_at(grp->p, grp->p + grp->len, &own) || own.type != RT_SP) return;
    if (!find_child(&own, 0xF009, &g) || g.len < 16 || !shape_anchor(&own, &l, &t, &r, &b)) return;
    {
        double gl = (int32_t)rd32(g.p), gt = (int32_t)rd32(g.p + 4), gr = (int32_t)rd32(g.p + 8), gb = (int32_t)rd32(g.p + 12);
        double sx = gr > gl ? (r - l) / (gr - gl) : 1.0, sy = gb > gt ? (b - t) / (gb - gt) : 1.0;
        out->sx = xf->sx * sx;
        out->sy = xf->sy * sy;
        out->ox = xf->ox + (l - gl * sx) * xf->sx;
        out->oy = xf->oy + (t - gt * sy) * xf->sy;
    }
}

static void emit_shape(ppt_ctx *c, const ppt_rec *r, const ppt_xf *xf, int depth)
{
    ppt_text t;
    ppt_box box;
    if (r->type == RT_SPGR) { walk_group(c, r, xf, depth + 1); return; }
    ppt_box_of(r, xf, &box);
    if (shape_text(c, r, &t)) {
        ppt_rec cd;
        int numbered = find_child(r, RT_CLIENTDATA, &cd) && has_autonumber(cd.p, cd.len, 0);
        emit_text(c, &t, numbered, &box);
    }
}

/* Shapes of a group in docling's reading order: by top, a row being the
 * shapes whose tops are within 45720 EMU of the one before, then left to
 * right. */
static void walk_group(ppt_ctx *c, const ppt_rec *grp, const ppt_xf *xf, int depth)
{
    const uint8_t *p = grp->p, *end = grp->p + grp->len;
    ppt_rec r;
    ppt_item *items = NULL;
    size_t n = 0, cap = 0, i, start;
    int first = 1;
    ppt_xf inner;
    if (depth > PPT_MAX_DEPTH) return;
    if (depth > 0) group_xf(grp, xf, &inner);
    else inner = *xf;
    /* the first shape of a group describes the group itself */
    if (rec_at(p, end, &r) && r.type == RT_SP && has_prop(&r, 0x039F)) {
        ppt_box box;
        ppt_box_of(&r, xf, &box);
        table_group(c, grp, &box);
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
        items[n].top = items[n].left = LLONG_MAX;
        {
            ppt_rec own;
            const ppt_rec *sp = &r;
            ppt_box box;
            if (r.type == RT_SPGR && rec_at(r.p, r.p + r.len, &own) && own.type == RT_SP) sp = &own;
            ppt_box_of(sp, &inner, &box);
            if (box.ok) {
                items[n].top = (long long)box.t;
                items[n].left = (long long)box.l;
            }
        }
        n++;
    }
    if (n > 1) {
        qsort(items, n, sizeof *items, item_top);
        for (start = 0, i = 1; i <= n; i++) {
            if (i < n && (unsigned long long)items[i].top - (unsigned long long)items[i - 1].top <= 45720) continue;
            qsort(items + start, i - start, sizeof *items, item_left);
            start = i;
        }
    }
    for (i = 0; i < n; i++) emit_shape(c, &items[i].r, &inner, depth);
    free(items);
}

/* the speaker notes: the notes text of the slide's notes page */
static void read_notes(ppt_ctx *c, const ppt_rec *slide)
{
    ppt_rec atom, notes, dr, dg, grp, r;
    const uint8_t *p, *end;
    uint32_t nid, k;
    if (!find_child(slide, 0x03EF, &atom) || atom.len < 20 || !(nid = rd32(atom.p + 16))) return;
    /* the notes list (SlideListWithText, instance 2) maps the notes id to a persist id */
    for (k = 0; k < c->n_notes_ids; k++)
        if (c->notes_ids[2 * k] == nid) break;
    if (k == c->n_notes_ids || !persist_rec(c, c->notes_ids[2 * k + 1], 0x03F0, &notes)) return;
    if (!find_child(&notes, RT_PPDRAWING, &dr) || !find_child(&dr, 0xF002, &dg) || !find_child(&dg, RT_SPGR, &grp)) return;
    p = grp.p;
    end = grp.p + grp.len;
    while (rec_at(p, end, &r)) {
        ppt_text t;
        p = r.p + r.len;
        if (r.type != RT_SP || !shape_text(c, &r, &t) || t.type != 2) continue;
        {
            ux_str s = shape_plain_text(c, &t, '\n');
            if (s.p && s.n) {
                ux_block *b = ux_doc_add_text(c->doc, UX_PARAGRAPH, 0, s.p, s.n);
                if (b) {
                    b->layer = UX_LAYER_NOTES;
                    b->prov.page = c->page;
                    b->prov.has_bbox = 1;
                    b->prov.topleft = 2;
                }
            }
        }
        break;
    }
}

static void read_slide(ppt_ctx *c, const ppt_rec *slide)
{
    ppt_rec dr, dg, grp;
    ppt_xf id = {0, 0, 1, 1};
    if (!find_child(slide, RT_PPDRAWING, &dr)) goto outline;
    if (!find_child(&dr, 0xF002, &dg) || !find_child(&dg, RT_SPGR, &grp)) goto outline;
    walk_group(c, &grp, &id, 0);
    read_notes(c, slide);
    return;
outline: { /* no drawing: the outline text is all there is */
        size_t i;
        for (i = 0; i < c->n_outline; i++)
            if (c->outline[i].text) emit_text(c, &c->outline[i], 0, NULL);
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
    char name[32];
    if (*slides) {
        ux_block *pb = ux_doc_new_block(c->doc, UX_PAGEBREAK);
        if (pb) ux_doc_push(c->doc, pb);
    }
    snprintf(name, sizeof name, "slide-%zu", *slides);
    ux_doc_add_text(c->doc, UX_SECTION, UX_SECTION_SLIDE, name, strlen(name));
    (*slides)++;
    c->page = *slides;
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
                            for (i = 0; i < c->n_outline; i++) emit_text(c, &c->outline[i], 0, NULL);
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
    if (persist_rec(&c, doc_ref, RT_DOCUMENT, &docr)) {
        ppt_rec da;
        if (find_child(&docr, 0x03E9, &da) && da.len >= 8) { /* DocumentAtom: the slide size */
            c.slide_w = floor((int32_t)rd32(da.p) * 1587.5 + 0.5);
            c.slide_h = floor((int32_t)rd32(da.p + 4) * 1587.5 + 0.5);
        }
        {   /* the notes pages: SlideListWithText instance 2 */
            const uint8_t *q = docr.p, *qe = docr.p + docr.len;
            ppt_rec e;
            while (rec_at(q, qe, &e)) {
                q = e.p + e.len;
                if (e.type == RT_SLWT && e.inst == 2) {
                    const uint8_t *a = e.p, *ae = e.p + e.len;
                    ppt_rec sp;
                    while (rec_at(a, ae, &sp)) {
                        a = sp.p + sp.len;
                        if (sp.type == RT_SLIDEPERSIST && sp.len >= 16 && c.n_notes_ids < 65536) {
                            uint32_t *nn = (uint32_t *)realloc(c.notes_ids, (c.n_notes_ids + 1) * 2 * sizeof *nn);
                            if (!nn) break;
                            c.notes_ids = nn;
                            nn[2 * c.n_notes_ids] = rd32(sp.p + 12);
                            nn[2 * c.n_notes_ids + 1] = rd32(sp.p);
                            c.n_notes_ids++;
                        }
                    }
                }
            }
        }
        slides = read_slides(&c, &docr);
    }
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
    free(c.notes_ids);
    ux_buf_free(&ps);
    /* docling: a page per slide, the size of the slide */
    if (slides && c.slide_w > 0 && c.slide_h > 0) {
        doc->page_w = (double *)ux_arena_alloc(&doc->arena, slides * sizeof(double));
        doc->page_h = (double *)ux_arena_alloc(&doc->arena, slides * sizeof(double));
        if (doc->page_w && doc->page_h) {
            size_t k;
            for (k = 0; k < slides; k++) {
                doc->page_w[k] = c.slide_w;
                doc->page_h[k] = c.slide_h;
            }
            doc->n_pages = slides;
        } else {
            doc->page_w = doc->page_h = NULL;
        }
    }
    return 0;
}
