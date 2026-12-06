/* doc.c - Word 97-2003 binary documents (and the text of Word 6/95)
 *
 * The WordDocument stream starts with the FIB, which locates structures in
 * the table stream (0Table or 1Table):
 *   CLX       the piece table mapping character positions (CP) to file
 *             offsets (FC), 8-bit cp1252 or UTF-16 per piece
 *   PlcBtePapx paragraph property pages (FKPs): style index and sprms
 *   STSH      styles: built-in style ids (sti 1-9 are headings), base
 *             styles, default paragraph properties
 *   PlfLst/PlfLfo  list definitions: bullet or numbered per level
 * Only the main document story (CP 0 .. ccpText) is read; headers,
 * footnotes and comments follow it in the CP space and are skipped.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "extract/cfb.h"
#include "extract/codepage.h"
#include "extract/utf.h"

#define DOC_MAX_STYLES 4096
#define DOC_MAX_DEPTH  16

typedef struct {
    int ilfo, ilvl, outline, in_table, ttp, itap, inner_cell, inner_ttp;
    int has_ilfo, has_ilvl, has_outline;
    const uint8_t *tdef; /* sprmTDefTable operand of a row end */
    size_t tdef_n;
} doc_pap;

typedef struct {
    int         sti;
    int         stk;  /* 1 paragraph, 2 character, 3 table, 4 numbering */
    int         base; /* istdBase, 0xFFF = none */
    const uint8_t *papx;
    size_t      papx_n;
    char        name[64];
    int         resolving;
} doc_style;

typedef struct {
    int32_t lsid;
    int     simple;
    uint8_t nfc[9];
} doc_list;

typedef struct {
    uint32_t fc_lo, fc_hi; /* run of FCs covered by one PAPX */
    const uint8_t *grpprl;
    size_t  n;
    int     istd;
} doc_papx;

typedef struct {
    uint32_t cp0, cp1; /* [cp0, cp1) */
    uint32_t fc;       /* byte offset of cp0 in WordDocument */
    int      compressed;
} doc_piece;

typedef struct {
    ux_doc        *doc;
    const uint8_t *wd;  /* WordDocument */
    size_t         wn;
    const uint8_t *tb;  /* table stream */
    size_t         tn;
    doc_piece     *pieces;
    size_t         n_pieces;
    doc_style     *styles;
    size_t         n_styles;
    doc_list      *lists;
    size_t         n_lists;
    int32_t       *lfo_lsid;
    size_t         n_lfo;
    doc_papx      *papx;
    size_t         n_papx, cap_papx;
    int            codepage; /* compressed pieces */
    /* output state */
    unsigned       list_id;
    int            in_list;
} doc_ctx;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* fc/lcb pair i of FibRgFcLcb97, which starts at 0x9A */
static int fib_pair(const doc_ctx *c, unsigned i, uint32_t *fc, uint32_t *lcb)
{
    size_t off = 0x9A + 8 * (size_t)i;
    unsigned cb = c->wn >= 0x9A ? rd16(c->wd + 0x98) : 0;
    if (i >= cb || off + 8 > c->wn) { *fc = *lcb = 0; return 0; }
    *fc = rd32(c->wd + off);
    *lcb = rd32(c->wd + off + 4);
    return *lcb && *fc <= c->tn && *lcb <= c->tn - *fc;
}

/* ------------------------------------------------------------- sprms */

static size_t sprm_size(const uint8_t *p, size_t n, unsigned sprm)
{
    switch (sprm >> 13) {
    case 0: case 1: return 1;
    case 2: case 4: case 5: return 2;
    case 3: return 4;
    case 7: return 3;
    default:
        if (sprm == 0xD608 || sprm == 0xD606) return n >= 2 ? (size_t)rd16(p) + 1 : n; /* cb16, counts itself less 1 */
        if (sprm == 0xC615 && n >= 1 && p[0] == 255) { /* sprmPChgTabs: rare long form */
            size_t k = 1, del, add;
            if (k >= n) return n;
            del = p[k];
            k += 1 + 4 * del;
            if (k >= n) return n;
            add = p[k];
            return k + 1 + 3 * add;
        }
        return n >= 1 ? (size_t)p[0] + 1 : n;
    }
}

static void apply_sprms(doc_pap *pp, const uint8_t *g, size_t n)
{
    size_t i = 0;
    while (i + 2 <= n) {
        unsigned sprm = rd16(g + i);
        const uint8_t *op = g + i + 2;
        size_t rem = n - i - 2, sz = sprm_size(op, rem, sprm);
        if (sz > rem) break;
        switch (sprm) {
        case 0x460B: if (sz >= 2) { pp->ilfo = rd16(op); pp->has_ilfo = 1; } break;  /* sprmPIlfo */
        case 0x260A: pp->ilvl = op[0]; pp->has_ilvl = 1; break;                    /* sprmPIlvl */
        case 0x2640: pp->outline = op[0]; pp->has_outline = 1; break;              /* sprmPOutLvl */
        case 0x2416: pp->in_table = op[0]; break;                                  /* sprmPFInTable */
        case 0x2417: pp->ttp = op[0]; break;                                       /* sprmPFTtp */
        case 0x6649: if (sz >= 4) pp->itap = (int)rd32(op); break;                 /* sprmPItap */
        case 0x664A: if (sz >= 4) pp->itap += (int)rd32(op); break;                /* sprmPDtap */
        case 0x244B: pp->inner_cell = op[0]; break;                                /* sprmPFInnerTableCell */
        case 0x244C: pp->inner_ttp = op[0]; break;                                 /* sprmPFInnerTtp */
        case 0xD608: pp->tdef = op; pp->tdef_n = sz; break;                        /* sprmTDefTable */
        default: break;
        }
        i += 2 + sz;
    }
}

/* ------------------------------------------------------------ styles */

static void read_styles(doc_ctx *c)
{
    uint32_t fc, lcb;
    const uint8_t *p, *end;
    size_t cstd, cbbase, i, off;
    if (!fib_pair(c, 1, &fc, &lcb) || lcb < 4) return;
    p = c->tb + fc;
    end = p + lcb;
    off = 2 + rd16(p); /* skip Stshi */
    if (off > lcb || rd16(p) < 4) return;
    cstd = rd16(p + 2);
    cbbase = rd16(p + 4);
    if (cstd > DOC_MAX_STYLES) cstd = DOC_MAX_STYLES;
    c->styles = (doc_style *)ux_arena_alloc(&c->doc->arena, (cstd ? cstd : 1) * sizeof(doc_style));
    if (!c->styles) return;
    memset(c->styles, 0, (cstd ? cstd : 1) * sizeof(doc_style));
    for (i = 0; i < cstd; i++) {
        doc_style *s = &c->styles[i];
        const uint8_t *std;
        size_t cb, k, cch, upx, cupx;
        s->base = 0xFFF;
        s->sti = -1;
        if (p + off + 2 > end) break;
        cb = rd16(p + off);
        std = p + off + 2;
        off += 2 + cb;
        c->n_styles = i + 1;
        if (!cb || std + cb > end || cb < 10 || cbbase < 10 || cbbase > cb) continue;
        s->sti = rd16(std) & 0x0FFF;
        s->stk = rd16(std + 2) & 0xF;
        s->base = rd16(std + 2) >> 4;
        cupx = rd16(std + 4) & 0xF;
        /* name: Xstz (cch + UTF-16 + NUL) */
        k = cbbase;
        if (k + 2 > cb) continue;
        cch = rd16(std + k);
        if (k + 2 + 2 * cch > cb) continue;
        {
            ux_buf nb;
            ux_buf_init(&nb);
            ux_utf16_to_utf8(&nb, std + k + 2, 2 * cch, 0);
            snprintf(s->name, sizeof s->name, "%.*s", (int)(nb.n < 63 ? nb.n : 63), nb.p ? nb.p : "");
            ux_buf_free(&nb);
        }
        k += 2 + 2 * cch + 2;
        /* paragraph styles: UPX 1 is the PAPX (istd + grpprl) */
        if (s->stk == 1 && cupx >= 1) {
            if (k & 1) k++;
            if (k + 2 > cb) continue;
            upx = rd16(std + k);
            if (upx >= 2 && k + 2 + upx <= cb) {
                s->papx = std + k + 4;
                s->papx_n = upx - 2;
            }
        }
    }
}

static void style_pap(doc_ctx *c, int istd, doc_pap *pp, int depth)
{
    doc_style *s;
    if (istd < 0 || (size_t)istd >= c->n_styles || depth > DOC_MAX_DEPTH) return;
    s = &c->styles[istd];
    if (s->resolving) return;
    s->resolving = 1;
    if (s->base != 0xFFF && s->base != istd) style_pap(c, s->base, pp, depth + 1);
    if (s->papx) apply_sprms(pp, s->papx, s->papx_n);
    s->resolving = 0;
}

static int heading_from_name(const char *name)
{
    char low[64];
    size_t i, n = strlen(name);
    if (n >= sizeof low) return 0;
    for (i = 0; i <= n; i++) low[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
    if (!strncmp(low, "heading", 7)) {
        const char *q = low + 7;
        while (*q == ' ') q++;
        if (*q >= '1' && *q <= '9' && q[1] == '\0') return *q - '0';
    }
    return 0;
}

/* heading level 1-9 from the style chain (Title counts as 1), 0 for body text */
static int style_heading(const doc_ctx *c, int istd)
{
    int guard = 0;
    while (istd >= 0 && (size_t)istd < c->n_styles && guard++ < DOC_MAX_DEPTH) {
        const doc_style *s = &c->styles[istd];
        int h;
        if (s->sti >= 1 && s->sti <= 9) return s->sti;
        if (s->sti == 62) return 1; /* Title: a top-level section header, as docling reads it */
        if ((h = heading_from_name(s->name)) != 0) return h;
        if (!strcmp(s->name, "Title")) return 1;
        if (s->base == 0xFFF || s->base == istd) break;
        istd = s->base;
    }
    return 0;
}

/* code styles: "HTML Preformatted", "Code", "Source Code" (inherited) */
static int style_code(const doc_ctx *c, int istd)
{
    int guard = 0;
    while (istd >= 0 && (size_t)istd < c->n_styles && guard++ < DOC_MAX_DEPTH) {
        const doc_style *s = &c->styles[istd];
        if (strstr(s->name, "Preformatted") || !strcmp(s->name, "Code") || strstr(s->name, "Source Code")) return 1;
        if (s->base == 0xFFF || s->base == istd) break;
        istd = s->base;
    }
    return 0;
}

/* ------------------------------------------------------------- lists */

static void read_lists(doc_ctx *c)
{
    uint32_t fc, lcb;
    size_t n, i, off;
    if (fib_pair(c, 73, &fc, &lcb) && lcb >= 2) {
        const uint8_t *p = c->tb + fc;
        n = rd16(p);
        if (2 + 28 * n > lcb) n = (lcb - 2) / 28;
        c->lists = (doc_list *)ux_arena_alloc(&c->doc->arena, (n ? n : 1) * sizeof(doc_list));
        if (c->lists) {
            memset(c->lists, 0, (n ? n : 1) * sizeof(doc_list));
            c->n_lists = n;
            for (i = 0; i < n; i++) {
                c->lists[i].lsid = (int32_t)rd32(p + 2 + 28 * i);
                c->lists[i].simple = p[2 + 28 * i + 26] & 1;
                memset(c->lists[i].nfc, 0xFF, 9);
            }
            /* the LVLs follow the PlfLst (outside lcbPlfLst), in the same order */
            off = 2 + 28 * n;
            lcb = (uint32_t)(c->tn - fc);
            for (i = 0; i < n; i++) {
                int lv, nlv = c->lists[i].simple ? 1 : 9;
                for (lv = 0; lv < nlv; lv++) {
                    size_t cbx, cbp, cch;
                    if (off + 28 > lcb) { i = n; break; }
                    c->lists[i].nfc[lv] = p[off + 4];
                    cbx = p[off + 24];
                    cbp = p[off + 25];
                    off += 28 + cbp + cbx;
                    if (off + 2 > lcb) { i = n; break; }
                    cch = rd16(p + off);
                    off += 2 + 2 * cch;
                }
            }
        }
    }
    if (fib_pair(c, 74, &fc, &lcb) && lcb >= 4) {
        const uint8_t *p = c->tb + fc;
        n = rd32(p);
        if (n > (lcb - 4) / 16) n = (lcb - 4) / 16;
        c->lfo_lsid = (int32_t *)ux_arena_alloc(&c->doc->arena, (n ? n : 1) * sizeof(int32_t));
        if (c->lfo_lsid) {
            for (i = 0; i < n; i++) c->lfo_lsid[i] = (int32_t)rd32(p + 4 + 16 * i);
            c->n_lfo = n;
        }
    }
}

/* nfc of a list level: 23 bullet, 255 none, others numbered; -1 unknown */
static int list_nfc(const doc_ctx *c, int ilfo, int ilvl)
{
    size_t i;
    int32_t lsid;
    if (ilfo < 1 || (size_t)ilfo > c->n_lfo) return -1;
    lsid = c->lfo_lsid[ilfo - 1];
    for (i = 0; i < c->n_lists; i++)
        if (c->lists[i].lsid == lsid) {
            int lv = c->lists[i].simple ? 0 : (ilvl < 0 ? 0 : ilvl > 8 ? 8 : ilvl);
            return c->lists[i].nfc[lv];
        }
    return -1;
}

/* ------------------------------------------------------- piece table */

static int read_pieces(doc_ctx *c, ux_err *err)
{
    uint32_t fc, lcb;
    const uint8_t *p;
    size_t i = 0;
    if (!fib_pair(c, 33, &fc, &lcb)) return ux_fail(err, UX_E_FMT, 0x1A2, "doc: no piece table");
    p = c->tb + fc;
    while (i < lcb) {
        if (p[i] == 1) { /* Prc: skip */
            if (i + 3 > lcb) break;
            i += 3 + rd16(p + i + 1);
        } else if (p[i] == 2) {
            size_t len, n, k;
            if (i + 5 > lcb) break;
            len = rd32(p + i + 1);
            if (len > lcb - i - 5) len = lcb - i - 5;
            p += i + 5;
            if (len < 4) break;
            n = (len - 4) / 12;
            c->pieces = (doc_piece *)ux_arena_alloc(&c->doc->arena, (n ? n : 1) * sizeof(doc_piece));
            if (!c->pieces) return UX_E_NOMEM;
            for (k = 0; k < n; k++) {
                const uint8_t *pcd = p + 4 * (n + 1) + 8 * k;
                uint32_t fcc = rd32(pcd + 2);
                doc_piece *pc = &c->pieces[c->n_pieces];
                pc->cp0 = rd32(p + 4 * k);
                pc->cp1 = rd32(p + 4 * k + 4);
                if (pc->cp1 <= pc->cp0) continue;
                pc->compressed = (fcc >> 30) & 1;
                pc->fc = pc->compressed ? (fcc & 0x3FFFFFFFu) / 2 : fcc;
                c->n_pieces++;
            }
            return 0;
        } else {
            break;
        }
    }
    return ux_fail(err, UX_E_FMT, fc, "doc: malformed piece table");
}

/* --------------------------------------------------------- PAPX FKPs */

static void read_papx(doc_ctx *c)
{
    uint32_t fc, lcb;
    const uint8_t *p;
    size_t n, k;
    if (!fib_pair(c, 13, &fc, &lcb) || lcb < 8) return;
    p = c->tb + fc;
    n = (lcb - 4) / 8;
    for (k = 0; k < n; k++) {
        uint32_t pn = rd32(p + 4 * (n + 1) + 4 * k) & 0x3FFFFF;
        const uint8_t *fkp;
        size_t crun, r;
        if (((size_t)pn + 1) * 512 > c->wn) continue;
        fkp = c->wd + (size_t)pn * 512;
        crun = fkp[511];
        if (4 * (crun + 1) + 13 * crun > 511) continue;
        for (r = 0; r < crun; r++) {
            size_t bo = (size_t)fkp[4 * (crun + 1) + 13 * r] * 2, cb, size;
            doc_papx *x;
            if (c->n_papx == c->cap_papx) {
                size_t nc = c->cap_papx ? c->cap_papx * 2 : 256;
                doc_papx *np = (doc_papx *)realloc(c->papx, nc * sizeof *np);
                if (!np) return;
                c->papx = np;
                c->cap_papx = nc;
            }
            x = &c->papx[c->n_papx];
            x->fc_lo = rd32(fkp + 4 * r);
            x->fc_hi = rd32(fkp + 4 * r + 4);
            x->istd = 0;
            x->grpprl = NULL;
            x->n = 0;
            if (bo) {
                if (bo >= 511) continue;
                cb = fkp[bo];
                if (cb) size = 2 * cb - 1, bo += 1;
                else {
                    if (bo + 1 >= 511) continue;
                    size = 2 * (size_t)fkp[bo + 1];
                    bo += 2;
                }
                if (bo + size > 511 || size < 2) continue;
                x->istd = rd16(fkp + bo);
                x->grpprl = fkp + bo + 2;
                x->n = size - 2;
            }
            c->n_papx++;
        }
    }
}

/* Properties of the paragraph whose mark is at file offset fc. */
static void pap_at(doc_ctx *c, uint32_t fc, doc_pap *pp, int *istd)
{
    size_t lo = 0, hi = c->n_papx;
    const doc_papx *x = NULL;
    memset(pp, 0, sizeof *pp);
    *istd = 0;
    /* FKPs are in FC order; fall back to a linear scan when they are not */
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (c->papx[mid].fc_hi <= fc) lo = mid + 1;
        else hi = mid;
    }
    if (lo < c->n_papx && c->papx[lo].fc_lo <= fc && fc < c->papx[lo].fc_hi) x = &c->papx[lo];
    else {
        size_t k;
        for (k = 0; k < c->n_papx; k++)
            if (c->papx[k].fc_lo <= fc && fc < c->papx[k].fc_hi) { x = &c->papx[k]; break; }
    }
    if (!x) return;
    *istd = x->istd;
    style_pap(c, x->istd, pp, 0);
    if (x->grpprl) apply_sprms(pp, x->grpprl, x->n);
}

/* ------------------------------------------------------------ output */

typedef struct {
    ux_buf  text;      /* current paragraph */
    int     picture;   /* paragraph holds an inline picture */
    /* table being built */
    ux_str *cells;
    size_t  n_cells, cap_cells;
    size_t  row_start; /* index of the current row's first cell */
    int    *cl, *cr;   /* per cell: left and right edges (twips) */
    uint8_t *hm, *vm;  /* per cell: horizontal / vertical merge flags */
    size_t  cap_geom;
    size_t *row_len;
    uint8_t *row_geom; /* per row: cell edges known */
    size_t  n_rows, cap_rows;
    ux_buf  cell;
    int     in_table;
} doc_out;

/* Headings collapse white space; other text keeps tabs and line breaks
 * and is only trimmed, as in the docx parser. */
static ux_block *add_trimmed(ux_doc *d, ux_kind kind, int level, const char *s, size_t n)
{
    ux_buf clean;
    ux_block *b = NULL;
    if (kind != UX_HEADING) {
        while (n && ux_is_space((unsigned char)*s)) { s++; n--; }
        while (n && ux_is_space((unsigned char)s[n - 1])) n--;
        return n ? ux_doc_add_text(d, kind, level, s, n) : NULL;
    }
    ux_buf_init(&clean);
    ux_collapse_ws(&clean, s, n);
    if (clean.n) b = ux_doc_add_text(d, kind, level, clean.p, clean.n);
    ux_buf_free(&clean);
    return b;
}

static int int_cmp(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return x < y ? -1 : x > y;
}

static size_t edge_index(const int *v, size_t n, int x)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (v[mid] < x) lo = mid + 1;
        else hi = mid;
    }
    return lo < n ? lo : n - 1;
}

/* Lay the rows out on the union of their cell edges, so a cell wider than
 * its neighbours spans several columns; merged cells repeat their text. */
static void flush_table(doc_ctx *c, doc_out *o)
{
    size_t r, cols = 0, k = 0, ne = 0;
    int geom = o->n_rows > 0, *edges = NULL;
    ux_block *b;
    if (!o->in_table) return;
    o->in_table = 0;
    for (r = 0; r < o->n_rows; r++) {
        if (o->row_len[r] > cols) cols = o->row_len[r];
        if (!o->row_geom[r]) geom = 0;
    }
    if (geom && o->n_cells) {
        edges = (int *)malloc(2 * o->n_cells * sizeof(int));
        if (edges) {
            size_t i;
            for (i = 0; i < o->n_cells; i++) {
                edges[ne++] = o->cl[i];
                edges[ne++] = o->cr[i];
            }
            qsort(edges, ne, sizeof(int), int_cmp);
            for (i = 0, k = 0; i < ne; i++)
                if (!k || edges[i] - edges[k - 1] > 10) edges[k++] = edges[i];
            ne = k;
            k = 0;
            if (ne >= 2 && ne - 1 <= 64) cols = ne - 1;
            else geom = 0;
        } else geom = 0;
    }
    if (o->n_rows && cols && (b = ux_doc_new_block(c->doc, UX_TABLE)) != NULL &&
        ux_doc_table_alloc(b, c->doc, o->n_rows, cols)) {
        for (r = 0; r < o->n_rows; r++) {
            size_t j;
            for (j = 0; j < o->row_len[r]; j++) {
                size_t i = k + j, c0 = j, c1 = j + 1, cc;
                ux_str s = o->cells[i];
                if (geom) {
                    c0 = edge_index(edges, ne, o->cl[i]);
                    c1 = edge_index(edges, ne, o->cr[i]);
                    if (c1 <= c0) c1 = c0 + 1;
                    if (o->hm[i] >= 2 && j > 0) s = o->cells[i - 1];
                    if (o->vm[i] == 1 && r > 0 && c0 < cols) s = b->cells[(r - 1) * cols + c0];
                }
                for (cc = c0; cc < c1 && cc < cols; cc++) b->cells[r * cols + cc] = s;
            }
            k += o->row_len[r];
        }
        b->header_rows = 1;
        ux_doc_push(c->doc, b);
    }
    free(edges);
    o->n_cells = o->n_rows = o->row_start = 0;
    ux_buf_reset(&o->cell);
    c->in_list = 0;
}

static void end_cell(doc_ctx *c, doc_out *o)
{
    ux_buf clean;
    if (o->n_cells == o->cap_cells) {
        size_t nc = o->cap_cells ? o->cap_cells * 2 : 64;
        ux_str *ns = (ux_str *)realloc(o->cells, nc * sizeof *ns);
        if (!ns) return;
        o->cells = ns;
        o->cap_cells = nc;
    }
    ux_buf_init(&clean);
    ux_collapse_ws(&clean, o->cell.p ? o->cell.p : "", o->cell.n);
    if (o->n_cells >= o->cap_geom) {
        size_t nc = o->cap_cells;
        int *a = (int *)realloc(o->cl, nc * sizeof(int)), *bb;
        uint8_t *h, *v;
        if (a) o->cl = a;
        bb = (int *)realloc(o->cr, nc * sizeof(int));
        if (bb) o->cr = bb;
        h = (uint8_t *)realloc(o->hm, nc);
        if (h) o->hm = h;
        v = (uint8_t *)realloc(o->vm, nc);
        if (v) o->vm = v;
        if (!a || !bb || !h || !v) { ux_buf_free(&clean); return; }
        o->cap_geom = nc;
    }
    o->cl[o->n_cells] = o->cr[o->n_cells] = 0;
    o->hm[o->n_cells] = o->vm[o->n_cells] = 0;
    o->cells[o->n_cells++] = ux_doc_str(c->doc, clean.p ? clean.p : "", clean.n);
    ux_buf_free(&clean);
    ux_buf_reset(&o->cell);
}

static void end_row(doc_ctx *c, doc_out *o, const doc_pap *pp)
{
    size_t ncell = o->n_cells - o->row_start, itc = 0, i;
    int geom = 0;
    (void)c;
    if (o->n_rows == o->cap_rows) {
        size_t nc = o->cap_rows ? o->cap_rows * 2 : 32;
        size_t *nr = (size_t *)realloc(o->row_len, nc * sizeof *nr);
        uint8_t *ng;
        if (!nr) return;
        o->row_len = nr;
        ng = (uint8_t *)realloc(o->row_geom, nc);
        if (!ng) return;
        o->row_geom = ng;
        o->cap_rows = nc;
    }
    /* TDefTableOperand: cb, itcMac, rgdxaCenter[itcMac + 1], rgTc80[] */
    if (pp && pp->tdef && pp->tdef_n >= 3) {
        const uint8_t *t = pp->tdef;
        itc = t[2];
        if (itc >= ncell && 3 + 2 * (itc + 1) <= pp->tdef_n) {
            const uint8_t *tc = t + 3 + 2 * (itc + 1);
            size_t ntc = (pp->tdef_n - (size_t)(tc - t)) / 20;
            geom = 1;
            for (i = 0; i < ncell; i++) {
                size_t k = o->row_start + i;
                o->cl[k] = (int16_t)rd16(t + 3 + 2 * i);
                o->cr[k] = (int16_t)rd16(t + 5 + 2 * i);
                if (o->cr[k] <= o->cl[k]) geom = 0;
                if (i < ntc) {
                    unsigned grf = rd16(tc + 20 * i);
                    o->hm[k] = (uint8_t)(grf & 3);
                    o->vm[k] = (uint8_t)((grf >> 5) & 3);
                }
            }
        }
    }
    o->row_geom[o->n_rows] = (uint8_t)geom;
    o->row_len[o->n_rows++] = ncell;
    o->row_start = o->n_cells;
    ux_buf_reset(&o->cell);
}

static void emit_para(doc_ctx *c, doc_out *o, const doc_pap *pp, int istd)
{
    ux_doc *d = c->doc;
    int h = style_heading(c, istd);
    ux_block *b;
    if (!h && pp->has_outline && pp->outline < 9) h = pp->outline + 1;
    if (h) {
        if (add_trimmed(d, UX_HEADING, h < 0 ? 1 : (h + 1 > 10 ? 10 : h + 1), o->text.p ? o->text.p : "", o->text.n))
            c->in_list = 0;
    } else if (pp->ilfo > 0 && pp->ilfo < 2000) {
        int nfc = list_nfc(c, pp->ilfo, pp->ilvl), lvl = pp->ilvl;
        size_t i;
        if (lvl <= 0 && (size_t)istd < c->n_styles) { /* "List Bullet 3" -> depth 2, as in docx */
            const char *nm = c->styles[istd].name;
            size_t nl = strlen(nm);
            if (!strncmp(nm, "List", 4) && nl > 5 && nm[nl - 2] == ' ' && nm[nl - 1] >= '2' && nm[nl - 1] <= '9')
                lvl = nm[nl - 1] - '1';
        }
        b = add_trimmed(d, UX_LIST_ITEM, lvl < 0 ? 0 : (lvl > 8 ? 8 : lvl),
                        o->text.p ? o->text.p : "", o->text.n);
        if (b) {
            char *q = (char *)b->text.p;
            if (!c->in_list) c->list_id = ux_doc_new_list(d);
            c->in_list = 1;
            b->list_id = c->list_id;
            b->ordered = nfc >= 0 && nfc != 23 && nfc != 255;
            for (i = 0; i < b->text.n; i++)
                if (q[i] == '\t' || q[i] == '\n') q[i] = ' ';
        }
    } else if (add_trimmed(d, style_code(c, istd) ? UX_CODE : UX_PARAGRAPH, 0, o->text.p ? o->text.p : "", o->text.n)) {
        c->in_list = 0;
    }
    if (o->picture) {
        b = ux_doc_new_block(d, UX_PICTURE);
        if (b) ux_doc_push(d, b);
        c->in_list = 0;
    }
    ux_buf_reset(&o->text);
    o->picture = 0;
}

/* Walk the main story character by character. */
static int walk_text(doc_ctx *c, uint32_t ccp)
{
    doc_out o;
    size_t pi;
    int field_depth = 0;
    unsigned char field_show[64]; /* per nesting level: 1 after the separator */
    memset(&o, 0, sizeof o);
    ux_buf_init(&o.text);
    ux_buf_init(&o.cell);
    memset(field_show, 0, sizeof field_show);
    for (pi = 0; pi < c->n_pieces; pi++) {
        const doc_piece *pc = &c->pieces[pi];
        uint32_t cp;
        for (cp = pc->cp0; cp < pc->cp1 && cp < ccp; cp++) {
            size_t fc = pc->compressed ? pc->fc + (cp - pc->cp0) : pc->fc + 2 * (size_t)(cp - pc->cp0);
            uint32_t ch;
            int visible = 1, k;
            if (fc + (pc->compressed ? 1 : 2) > c->wn) break;
            if (pc->compressed) {
                uint8_t b = c->wd[fc];
                if (b < 0x80) ch = b;
                else ux_cp_char(c->codepage, &b, 1, &ch);
            } else {
                ch = rd16(c->wd + fc);
                if (ch >= 0xD800 && ch < 0xDC00 && cp + 1 < pc->cp1 && fc + 4 <= c->wn) {
                    uint32_t lo = rd16(c->wd + fc + 2);
                    if (lo >= 0xDC00 && lo < 0xE000) {
                        ch = 0x10000 + ((ch - 0xD800) << 10) + (lo - 0xDC00);
                        cp++;
                    }
                }
            }
            /* fields: show only the result between separator and end */
            if (ch == 0x13) {
                if (field_depth < 64) field_show[field_depth] = 0;
                field_depth++;
                continue;
            }
            if (ch == 0x14) {
                if (field_depth > 0 && field_depth <= 64) field_show[field_depth - 1] = 1;
                continue;
            }
            if (ch == 0x15) {
                if (field_depth > 0) field_depth--;
                continue;
            }
            for (k = 0; k < field_depth && k < 64; k++)
                if (!field_show[k]) { visible = 0; break; }
            if (ch == 0x0D || ch == 0x07 || ch == 0x0C || ch == 0x0E) {
                doc_pap pp;
                int istd;
                pap_at(c, (uint32_t)fc, &pp, &istd);
                if (!visible && ch != 0x07) visible = 1; /* a paragraph mark always ends the paragraph */
                if (pp.in_table && pp.itap <= 1 && !pp.inner_cell) {
                    if (!o.in_table) { o.in_table = 1; c->in_list = 0; }
                    if (o.cell.n && o.text.n) ux_buf_putc(&o.cell, ' ');
                    ux_buf_put(&o.cell, o.text.p, o.text.n);
                    ux_buf_reset(&o.text);
                    o.picture = 0;
                    if (ch == 0x07) {
                        if (pp.ttp) end_row(c, &o, &pp);
                        else end_cell(c, &o);
                    }
                    continue;
                }
                if (pp.in_table && o.in_table) { /* nested table text joins the outer cell */
                    if (o.text.n) ux_buf_putc(&o.text, ' ');
                    continue;
                }
                if (o.in_table) flush_table(c, &o);
                if (ch == 0x07) { ux_buf_putc(&o.text, ' '); continue; }
                emit_para(c, &o, &pp, istd);
                continue;
            }
            if (!visible) continue;
            switch (ch) {
            case 0x01: case 0x08: o.picture = 1; break; /* inline picture, drawn object */
            case 0x09: ux_buf_putc(&o.text, '\t'); break;
            case 0x0B: ux_buf_putc(&o.text, '\n'); break;
            case 0x1E: case 0x2011: ux_buf_putc(&o.text, '-'); break;
            case 0x1F: case 0x02: case 0x03: case 0x04: case 0x05: case 0x00: break;
            default:
                if (ch >= 0xF000 && ch <= 0xF0FF) ch -= 0xF000; /* symbol font */
                if (ch >= 0x20) ux_utf8_put(&o.text, ch);
                break;
            }
        }
    }
    if (o.in_table) {
        if (o.n_cells > o.row_start) end_row(c, &o, NULL);
        flush_table(c, &o);
    }
    if (o.text.n || o.picture) {
        doc_pap pp;
        memset(&pp, 0, sizeof pp);
        emit_para(c, &o, &pp, 0);
    }
    ux_buf_free(&o.text);
    ux_buf_free(&o.cell);
    free(o.cells);
    free(o.row_len);
    free(o.row_geom);
    free(o.cl);
    free(o.cr);
    free(o.hm);
    free(o.vm);
    return 0;
}

/* Word 6/95: plain text between fcMin and fcMac when not complex. */
static int parse_word95(doc_ctx *c, ux_err *err)
{
    uint32_t fcmin, fcmac;
    unsigned flags;
    ux_buf t;
    size_t i, s = 0;
    if (c->wn < 0x40) return ux_fail(err, UX_E_FMT, 0, "doc: truncated FIB");
    flags = rd16(c->wd + 0x0A);
    if (flags & 0x0100) return ux_fail(err, UX_E_PASSWORD, 0x0A, "doc: document is encrypted");
    fcmin = rd32(c->wd + 0x18);
    fcmac = rd32(c->wd + 0x1C);
    if (fcmac > c->wn) fcmac = (uint32_t)c->wn;
    if (fcmin >= fcmac) return ux_fail(err, UX_E_FMT, 0x18, "doc: empty text range");
    {
        uint32_t ccp = rd32(c->wd + 0x34);
        if (ccp && ccp < fcmac - fcmin) fcmac = fcmin + ccp;
    }
    ux_buf_init(&t);
    ux_cp_decode(&t, c->wd + fcmin, fcmac - fcmin, c->codepage);
    for (i = 0; i <= t.n; i++) {
        if (i == t.n || t.p[i] == '\r' || t.p[i] == 0x07 || t.p[i] == 0x0C) {
            add_trimmed(c->doc, UX_PARAGRAPH, 0, t.p + s, i - s);
            s = i + 1;
        }
    }
    ux_buf_free(&t);
    if (flags & 0x0004)
        ux_doc_warn(c->doc, UX_E_FMT, 0, "doc: Word 6/95 fast-saved file: text may be out of order");
    return 0;
}

int ux_parse_doc(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ux_cfb cfb;
    ux_buf wd, tb;
    doc_ctx c;
    uint32_t idx;
    unsigned ident, flags;
    int rc;
    (void)o;
    if ((rc = ux_cfb_open(&cfb, data, len, err)) != 0) return rc;
    ux_buf_init(&wd);
    ux_buf_init(&tb);
    idx = ux_cfb_find(&cfb, 0, "WordDocument");
    if (idx == UX_CFB_NONE) {
        rc = ux_cfb_find(&cfb, 0, "EncryptedPackage") != UX_CFB_NONE
                 ? ux_fail(err, UX_E_PASSWORD, UX_NOPOS, "doc: encrypted OOXML package")
                 : ux_fail(err, UX_E_FMT, UX_NOPOS, "doc: no WordDocument stream");
        ux_cfb_close(&cfb);
        return rc;
    }
    if ((rc = ux_cfb_read(&cfb, idx, &wd, 0)) != 0 || wd.n < 0x20) {
        ux_cfb_close(&cfb);
        ux_buf_free(&wd);
        return ux_fail(err, rc ? rc : UX_E_FMT, UX_NOPOS, "doc: unreadable WordDocument stream");
    }
    memset(&c, 0, sizeof c);
    c.doc = doc;
    c.wd = (const uint8_t *)wd.p;
    c.wn = wd.n;
    ident = rd16(c.wd);
    flags = rd16(c.wd + 0x0A);
    c.codepage = ux_cp_from_lcid(rd16(c.wd + 6));
    if (ident != 0xA5EC && ident != 0xA5DC) {
        ux_cfb_close(&cfb);
        ux_buf_free(&wd);
        return ux_fail(err, UX_E_FMT, 0, "doc: bad FIB signature");
    }
    if (ident == 0xA5DC || rd16(c.wd + 2) < 101) {
        ux_cfb_close(&cfb);
        rc = parse_word95(&c, err);
        ux_buf_free(&wd);
        return rc;
    }
    if (flags & 0x0100) {
        ux_cfb_close(&cfb);
        ux_buf_free(&wd);
        return ux_fail(err, UX_E_PASSWORD, 0x0A, "doc: document is encrypted");
    }
    idx = ux_cfb_find(&cfb, 0, (flags & 0x0200) ? "1Table" : "0Table");
    if (idx == UX_CFB_NONE || (rc = ux_cfb_read(&cfb, idx, &tb, 0)) != 0) {
        ux_cfb_close(&cfb);
        ux_buf_free(&wd);
        ux_buf_free(&tb);
        return ux_fail(err, rc ? rc : UX_E_FMT, UX_NOPOS, "doc: no table stream");
    }
    ux_cfb_close(&cfb);
    c.tb = (const uint8_t *)tb.p;
    c.tn = tb.n;
    rc = read_pieces(&c, err);
    if (!rc) {
        uint32_t ccp = c.wn >= 0x50 ? rd32(c.wd + 0x4C) : 0;
        read_styles(&c);
        read_lists(&c);
        read_papx(&c);
        rc = walk_text(&c, ccp);
    }
    free(c.papx);
    ux_buf_free(&wd);
    ux_buf_free(&tb);
    return rc;
}
