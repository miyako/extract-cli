/* pdf_font.c - turning character codes into Unicode text and widths
 *
 * Simple fonts: ToUnicode, else /Encoding (base encoding + Differences, or
 * the built-in encoding of an embedded Type 1 program) through the Adobe
 * Glyph List. Composite fonts: the code -> CID CMap (Identity, UCS-2/UTF-16
 * or embedded) for code lengths and widths, ToUnicode for text. */
#include <stdlib.h>
#include <string.h>

#include "extract/utf.h"
#include "pdf_internal.h"

#define CMAP_MAX_RANGES 1000000

/* --------------------------------------------------------- glyph names */

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static uint32_t agl_lookup(const char *name, size_t n)
{
    size_t lo = 0, hi = ux_pdf_agl_n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int c = strncmp(ux_pdf_agl[mid].name, name, n);
        if (c == 0 && ux_pdf_agl[mid].name[n]) c = 1;
        if (c == 0) return ux_pdf_agl[mid].cp;
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

uint32_t pdf_glyph_unicode(const char *name)
{
    size_t n = strlen(name), k;
    uint32_t cp;
    const char *dot = strchr(name, '.');
    if (dot && dot != name) n = (size_t)(dot - name); /* "a.sc", "one.oldstyle" */
    if (!n) return 0;
    cp = agl_lookup(name, n);
    if (cp) return cp;
    if (n >= 7 && !strncmp(name, "uni", 3)) { /* uniXXXX[XXXX...]: the first one */
        uint32_t v = 0;
        for (k = 3; k < 7; k++) {
            int h = hexval(name[k]);
            if (h < 0) return 0;
            v = v << 4 | (uint32_t)h;
        }
        return v;
    }
    if (n >= 5 && n <= 7 && name[0] == 'u') {
        uint32_t v = 0;
        for (k = 1; k < n; k++) {
            int h = hexval(name[k]);
            if (h < 0) return 0;
            v = v << 4 | (uint32_t)h;
        }
        return v <= 0x10FFFF ? v : 0;
    }
    /* "f_f_i" style ligatures: the first component (rarely needed: ToUnicode) */
    {
        const char *us = memchr(name, '_', n);
        if (us && us != name) return agl_lookup(name, (size_t)(us - name));
    }
    return 0;
}

/* ---------------------------------------------------------------- CMaps */

static int cmap_add(pdf *p, pdf_cmap *m, uint32_t lo, uint32_t hi, uint32_t dst, const uint32_t *seq, size_t nseq)
{
    pdf_cmap_range *r;
    if (hi < lo || m->nr >= CMAP_MAX_RANGES) return -1;
    if (m->nr == m->cap) {
        size_t nc = m->cap ? m->cap * 2 : 64;
        pdf_cmap_range *nr =
            (pdf_cmap_range *)ux_arena_realloc(&p->arena, m->r, m->cap * sizeof *nr, nc * sizeof *nr);
        if (!nr) return -1;
        m->r = nr;
        m->cap = nc;
    }
    r = &m->r[m->nr++];
    r->lo = lo;
    r->hi = hi;
    r->dst = dst;
    r->seq = NULL;
    r->nseq = 0;
    if (seq && nseq > 1) {
        if (nseq > 255) nseq = 255;
        r->seq = (uint32_t *)ux_arena_alloc(&p->arena, nseq * sizeof(uint32_t));
        if (!r->seq) return -1;
        memcpy(r->seq, seq, nseq * sizeof(uint32_t));
        r->nseq = (uint8_t)nseq;
    }
    return 0;
}

static uint32_t str_code(const pdf_obj *o, uint8_t *nbytes)
{
    uint32_t v = 0;
    size_t k, n = o->u.s.n > 4 ? 4 : o->u.s.n;
    for (k = 0; k < n; k++) v = v << 8 | o->u.s.p[o->u.s.n - n + k];
    if (nbytes) *nbytes = (uint8_t)(o->u.s.n ? (o->u.s.n > 4 ? 4 : o->u.s.n) : 1);
    return v;
}

/* UTF-16BE -> code points */
static size_t utf16_cps(const pdf_obj *o, uint32_t *cp, size_t cap)
{
    size_t k = 0, n = 0;
    while (k + 1 < o->u.s.n && n < cap) {
        uint32_t u = (uint32_t)o->u.s.p[k] << 8 | o->u.s.p[k + 1];
        k += 2;
        if (u >= 0xD800 && u < 0xDC00 && k + 1 < o->u.s.n) {
            uint32_t l = (uint32_t)o->u.s.p[k] << 8 | o->u.s.p[k + 1];
            if (l >= 0xDC00 && l < 0xE000) {
                u = 0x10000 + ((u - 0xD800) << 10) + (l - 0xDC00);
                k += 2;
            }
        }
        cp[n++] = u;
    }
    if (o->u.s.n == 1 && cap) cp[n++] = o->u.s.p[0]; /* sloppy one-byte destination */
    return n;
}

static int cmp_range(const void *a, const void *b)
{
    const pdf_cmap_range *x = (const pdf_cmap_range *)a, *y = (const pdf_cmap_range *)b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

/* Parse a CMap stream. unicode: destinations are UTF-16BE (ToUnicode);
 * otherwise they are CIDs. Sets *identity on "usecmap /Identity-H". */
static void cmap_parse(pdf *p, const uint8_t *s, size_t n, int unicode, pdf_cmap *m, int *identity)
{
    pdf_lex l;
    ux_arena tmp;
    pdf_tok t;
    pdf_obj *st[3];
    int nst = 0;
    enum { NONE, CSPACE, BFCHAR, BFRANGE, CIDCHAR, CIDRANGE } mode = NONE;
    size_t ncs_cap = 0;
    ux_arena_init(&tmp, (size_t)64 << 20);
    l.s = s;
    l.n = n;
    l.pos = 0;
    while (pdf_lex_next(&l, &tmp, 16, 0, &t) != PT_EOF) {
        if (t.kind == PT_KW) {
#define KW(x) (t.kwn == sizeof(x) - 1 && !memcmp(t.kw, x, sizeof(x) - 1))
            if (KW("begincodespacerange")) mode = CSPACE;
            else if (KW("beginbfchar")) mode = BFCHAR;
            else if (KW("beginbfrange")) mode = BFRANGE;
            else if (KW("begincidchar")) mode = CIDCHAR;
            else if (KW("begincidrange")) mode = CIDRANGE;
            else if (KW("endcodespacerange") || KW("endbfchar") || KW("endbfrange") || KW("endcidchar") ||
                     KW("endcidrange"))
                mode = NONE;
            else if (KW("usecmap") && nst >= 1 && st[nst - 1]->t == PO_NAME) {
                const char *nm = (const char *)st[nst - 1]->u.s.p;
                if (identity && (!strcmp(nm, "Identity-H") || !strcmp(nm, "Identity-V"))) *identity = 1;
            }
#undef KW
            nst = 0;
            continue;
        }
        if (!t.obj) continue;
        if (nst == 3) { /* resynchronise on junk */
            st[0] = st[1];
            st[1] = st[2];
            nst = 2;
        }
        st[nst++] = t.obj;
        switch (mode) {
        case CSPACE:
            if (nst == 2) {
                uint8_t nb;
                if (st[0]->t == PO_STR && st[1]->t == PO_STR) {
                    uint32_t lo = str_code(st[0], &nb), hi = str_code(st[1], NULL);
                    if (m->ncs == ncs_cap) {
                        size_t nc = ncs_cap ? ncs_cap * 2 : 8;
                        pdf_cspace *ncs = (pdf_cspace *)ux_arena_realloc(&p->arena, m->cs, ncs_cap * sizeof *ncs,
                                                                         nc * sizeof *ncs);
                        if (!ncs) goto done;
                        m->cs = ncs;
                        ncs_cap = nc;
                    }
                    m->cs[m->ncs].lo = lo;
                    m->cs[m->ncs].hi = hi;
                    m->cs[m->ncs].nbytes = nb;
                    m->ncs++;
                }
                nst = 0;
            }
            break;
        case BFCHAR:
        case CIDCHAR:
            if (nst == 2) {
                if (st[0]->t == PO_STR) {
                    uint32_t code = str_code(st[0], NULL);
                    if (mode == CIDCHAR || !unicode) {
                        if (st[1]->t == PO_INT && st[1]->u.i >= 0) cmap_add(p, m, code, code, (uint32_t)st[1]->u.i, NULL, 0);
                    } else if (st[1]->t == PO_STR) {
                        uint32_t cps[64];
                        size_t k = utf16_cps(st[1], cps, 64);
                        if (k) cmap_add(p, m, code, code, cps[0], cps, k);
                    } else if (st[1]->t == PO_NAME) {
                        uint32_t cp = pdf_glyph_unicode((const char *)st[1]->u.s.p);
                        if (cp) cmap_add(p, m, code, code, cp, NULL, 0);
                    }
                }
                nst = 0;
            }
            break;
        case BFRANGE:
        case CIDRANGE:
            if (nst == 3) {
                if (st[0]->t == PO_STR && st[1]->t == PO_STR) {
                    uint32_t lo = str_code(st[0], NULL), hi = str_code(st[1], NULL);
                    if (hi >= lo && hi - lo <= 0xFFFFFF) {
                        if (mode == CIDRANGE || !unicode) {
                            if (st[2]->t == PO_INT && st[2]->u.i >= 0) cmap_add(p, m, lo, hi, (uint32_t)st[2]->u.i, NULL, 0);
                        } else if (st[2]->t == PO_STR) {
                            uint32_t cps[64];
                            size_t k = utf16_cps(st[2], cps, 64);
                            if (k == 1) cmap_add(p, m, lo, hi, cps[0], NULL, 0);
                            else if (k > 1 && hi - lo < 256) { /* the last code point increments */
                                uint32_t c;
                                for (c = lo; c <= hi; c++) {
                                    cmap_add(p, m, c, c, cps[0], cps, k);
                                    cps[k - 1]++;
                                }
                            }
                        } else if (st[2]->t == PO_ARR && hi - lo < 65536) {
                            uint32_t c;
                            size_t i;
                            for (c = lo, i = 0; c <= hi && i < st[2]->u.a.n; c++, i++) {
                                pdf_obj *d = st[2]->u.a.v[i];
                                if (d->t == PO_STR) {
                                    uint32_t cps[64];
                                    size_t k = utf16_cps(d, cps, 64);
                                    if (k) cmap_add(p, m, c, c, cps[0], cps, k);
                                }
                            }
                        }
                    }
                }
                nst = 0;
            }
            break;
        default:
            if (nst == 3) nst = 0;
            break;
        }
    }
done:
    ux_arena_free(&tmp);
    if (m->nr > 1) qsort(m->r, m->nr, sizeof *m->r, cmp_range);
}

static const pdf_cmap_range *cmap_find(const pdf_cmap *m, uint32_t code)
{
    size_t lo = 0, hi = m->nr, k, steps;
    if (!m->nr) return NULL;
    /* last range with r.lo <= code */
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (m->r[mid].lo <= code) lo = mid + 1;
        else hi = mid;
    }
    /* ranges may overlap; prefer the most specific (latest starting) */
    for (k = lo, steps = 0; k > 0 && steps < 64; k--, steps++)
        if (m->r[k - 1].hi >= code) return &m->r[k - 1];
    return NULL;
}

/* ---------------------------------------------------------------- fonts */

static const char *strip_subset(const char *name)
{
    /* "ABCDEF+Name" */
    size_t k;
    for (k = 0; k < 6; k++)
        if (name[k] < 'A' || name[k] > 'Z') return name;
    return name[6] == '+' ? name + 7 : name;
}

static int contains_ci(const char *s, const char *pat)
{
    size_t n = strlen(pat), k;
    for (; *s; s++) {
        for (k = 0; k < n; k++) {
            char a = s[k], b = pat[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
        }
        if (k == n) return 1;
    }
    return 0;
}

/* standard-14 metrics for a base font name: index into ux_pdf_std_fonts,
 * -2 for Courier (all 600), -1 for none */
static int std_font(const char *name, int bold, int italic)
{
    if (contains_ci(name, "courier") || contains_ci(name, "mono")) return -2;
    if (contains_ci(name, "symbol")) return 6;
    if (contains_ci(name, "dingbat")) return 7;
    if (contains_ci(name, "times") || contains_ci(name, "roman") || contains_ci(name, "serif") ||
        contains_ci(name, "georgia") || contains_ci(name, "garamond") || contains_ci(name, "cambria"))
        return 2 + (bold ? 1 : 0) + (italic ? 2 : 0);
    if (contains_ci(name, "helvetica") || contains_ci(name, "arial") || contains_ci(name, "sans")) return bold ? 1 : 0;
    return -1;
}

static double std_width(int idx, uint32_t cp)
{
    const ux_pdf_std_font *f;
    size_t lo = 0, hi;
    if (idx == -2) return 600;
    if (idx < 0) return -1;
    f = &ux_pdf_std_fonts[idx];
    hi = f->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (f->w[mid][0] == cp) return f->w[mid][1];
        if (f->w[mid][0] < cp) lo = mid + 1;
        else hi = mid;
    }
    return -1;
}

/* The built-in encoding in the clear-text part of an embedded Type 1
 * program ("dup 32 /space put" lines); 1 if one was found. */
static int type1_builtin(pdf *p, pdf_obj *fontfile, uint32_t uni[256])
{
    ux_buf b;
    pdf_lex l;
    ux_arena tmp;
    pdf_tok t;
    pdf_obj *prev[2] = {NULL, NULL};
    int found = 0, saw_dup = 0;
    size_t clear;
    ux_buf_init(&b);
    if (pdf_stream(p, fontfile, &b) && !b.n) {
        ux_buf_free(&b);
        return 0;
    }
    clear = (size_t)pdf_int_or(p, pdf_dget_raw(fontfile, "Length1"), (long long)b.n);
    if (clear > b.n || clear == 0) clear = b.n;
    if (clear > ((size_t)1 << 20)) clear = (size_t)1 << 20;
    ux_arena_init(&tmp, (size_t)32 << 20);
    l.s = (const uint8_t *)b.p;
    l.n = clear;
    l.pos = 0;
    while (pdf_lex_next(&l, &tmp, 8, 0, &t) != PT_EOF) {
        if (t.kind == PT_KW) {
            if (t.kwn == 5 && !memcmp(t.kw, "eexec", 5)) break;
            if (t.kwn == 3 && !memcmp(t.kw, "dup", 3)) saw_dup = 1;
            else if (t.kwn == 3 && !memcmp(t.kw, "put", 3) && saw_dup && prev[0] && prev[1] &&
                     prev[0]->t == PO_INT && prev[1]->t == PO_NAME && prev[0]->u.i >= 0 && prev[0]->u.i < 256) {
                uint32_t cp = pdf_glyph_unicode((const char *)prev[1]->u.s.p);
                if (cp) uni[prev[0]->u.i] = cp;
                found = 1;
                saw_dup = 0;
            } else saw_dup = 0;
            prev[0] = prev[1] = NULL;
            continue;
        }
        prev[0] = prev[1];
        prev[1] = t.obj;
    }
    ux_arena_free(&tmp);
    ux_buf_free(&b);
    return found;
}

static void load_tounicode(pdf *p, pdf_font *f, pdf_obj *tu)
{
    ux_buf b;
    if (!tu) return;
    if (tu->t == PO_NAME) { /* /Identity-H as ToUnicode: codes are UCS-2 */
        if (!strncmp((const char *)tu->u.s.p, "Identity", 8)) {
            cmap_add(p, &f->tounicode, 0, 0xFFFF, 0, NULL, 0);
            f->has_tounicode = 1;
        }
        return;
    }
    if (tu->t != PO_STREAM) return;
    ux_buf_init(&b);
    pdf_stream(p, tu, &b);
    if (b.n) {
        cmap_parse(p, (const uint8_t *)b.p, b.n, 1, &f->tounicode, NULL);
        f->has_tounicode = f->tounicode.nr > 0;
    }
    ux_buf_free(&b);
}

static void load_descriptor(pdf *p, pdf_font *f, pdf_obj *fd, const char *base)
{
    long long flags = pdf_int_or(p, pdf_dget_raw(fd, "Flags"), 0);
    double asc = pdf_num_or(p, pdf_dget_raw(fd, "Ascent"), 0), desc = pdf_num_or(p, pdf_dget_raw(fd, "Descent"), 0);
    double weight = pdf_num_or(p, pdf_dget_raw(fd, "FontWeight"), 0);
    double angle = pdf_num_or(p, pdf_dget_raw(fd, "ItalicAngle"), 0);
    if (asc > 0 && asc < 3000) f->ascent = asc;
    if (desc < 0 && desc > -3000) f->descent = desc;
    f->missing_w = pdf_num_or(p, pdf_dget_raw(fd, "MissingWidth"), 0);
    f->mono = (flags & 1) != 0 || contains_ci(base, "mono") || contains_ci(base, "courier");
    f->italic = (flags & 64) != 0 || angle < -1 || angle > 1 || contains_ci(base, "italic") ||
                contains_ci(base, "oblique");
    f->bold = (flags & (1 << 18)) != 0 || weight >= 600 || contains_ci(base, "bold") ||
              contains_ci(base, "black") || contains_ci(base, "heavy") || contains_ci(base, "semibold") ||
              contains_ci(base, "demi") || contains_ci(base, ",bd") || contains_ci(base, "-bd") ||
              contains_ci(base, "-medi") || contains_ci(base, "-md") || contains_ci(base, "cmbx") || contains_ci(base, "sfbx") || contains_ci(base, "ecbx") || contains_ci(base, "tcbx") ||
              contains_ci(base, "cmb10") || contains_ci(base, "-sb") || contains_ci(base, "-hv");
}

/* before reading an embedded Type 1 program's encoding: Symbol and
 * ZapfDingbats subsets keep their standard codes but name glyphs in ways
 * the glyph list does not know (a19, a20, ...), so those codes keep the
 * standard meaning */
static void init_builtin(uint32_t tab[256], int stdidx, const uint16_t *basetab)
{
    int k;
    for (k = 0; k < 256; k++) tab[k] = (stdidx == 6 || stdidx == 7) && basetab ? basetab[k] : 0;
}

static void load_simple(pdf *p, pdf_font *f, pdf_obj *d, const char *base)
{
    pdf_obj *enc = pdf_dget(p, d, "Encoding"), *fd = pdf_dget(p, d, "FontDescriptor");
    pdf_obj *widths = pdf_dget(p, d, "Widths");
    long long first = pdf_int_or(p, pdf_dget_raw(d, "FirstChar"), 0);
    long long flags = pdf_int_or(p, pdf_dget_raw(fd, "Flags"), 0);
    const uint16_t *basetab = NULL;
    int stdidx, k, symbolic = (flags & 4) != 0 && !(flags & 32);
    pdf_obj *subtype = pdf_dget(p, d, "Subtype");
    stdidx = std_font(base, f->bold, f->italic);
    /* base encoding */
    if (stdidx == 6) basetab = ux_pdf_enc_symbol;
    else if (stdidx == 7) basetab = ux_pdf_enc_zapf;
    else if (pdf_is_name(subtype, "TrueType")) basetab = ux_pdf_enc_win;
    else basetab = ux_pdf_enc_std;
    if (enc && enc->t == PO_DICT) {
        pdf_obj *be = pdf_dget(p, enc, "BaseEncoding");
        if (be) enc = be;
        else if (!f->type3 && fd) {
            pdf_obj *ff = pdf_dget(p, fd, "FontFile");
            uint32_t tab[256];
            init_builtin(tab, stdidx, basetab);
            if (ff && type1_builtin(p, ff, tab)) {
                for (k = 0; k < 256; k++) f->uni[k] = tab[k];
                basetab = NULL;
            }
        }
        enc = pdf_dget(p, d, "Encoding");
        if (be) {
            if (pdf_is_name(be, "WinAnsiEncoding")) basetab = ux_pdf_enc_win;
            else if (pdf_is_name(be, "MacRomanEncoding")) basetab = ux_pdf_enc_mac;
            else if (pdf_is_name(be, "StandardEncoding")) basetab = ux_pdf_enc_std;
            else if (pdf_is_name(be, "PDFDocEncoding")) basetab = ux_pdf_enc_pdf;
        }
    } else if (enc && enc->t == PO_NAME) {
        if (pdf_is_name(enc, "WinAnsiEncoding")) basetab = ux_pdf_enc_win;
        else if (pdf_is_name(enc, "MacRomanEncoding")) basetab = ux_pdf_enc_mac;
        else if (pdf_is_name(enc, "StandardEncoding")) basetab = ux_pdf_enc_std;
        else if (pdf_is_name(enc, "PDFDocEncoding")) basetab = ux_pdf_enc_pdf;
    } else if (!f->type3 && fd && (symbolic || !enc)) {
        /* no /Encoding: an embedded Type 1 program's own encoding applies */
        pdf_obj *ff = pdf_dget(p, fd, "FontFile");
        uint32_t tab[256];
        init_builtin(tab, stdidx, basetab);
        if (ff && type1_builtin(p, ff, tab)) {
            for (k = 0; k < 256; k++) f->uni[k] = tab[k];
            basetab = NULL;
        }
    }
    if (basetab)
        for (k = 0; k < 256; k++) f->uni[k] = basetab[k];
    if (enc && enc->t == PO_DICT) {
        pdf_obj *diff = pdf_dget(p, enc, "Differences");
        if (diff && diff->t == PO_ARR) {
            size_t i;
            long long code = 0;
            for (i = 0; i < diff->u.a.n; i++) {
                pdf_obj *e = pdf_res(p, diff->u.a.v[i]);
                if (!e) continue;
                if (e->t == PO_INT) code = e->u.i;
                else if (e->t == PO_NAME) {
                    if (code >= 0 && code < 256) {
                        uint32_t cp = pdf_glyph_unicode((const char *)e->u.s.p);
                        f->uni[code] = cp;
                    }
                    code++;
                }
            }
        }
    }
    /* widths */
    for (k = 0; k < 256; k++) f->w[k] = -1;
    if (widths && widths->t == PO_ARR) {
        size_t i;
        for (i = 0; i < widths->u.a.n && first + (long long)i < 256; i++) {
            double w;
            if (first + (long long)i < 0) continue;
            if (pdf_num(pdf_res(p, widths->u.a.v[i]), &w)) f->w[first + (long long)i] = w;
        }
    } else if (stdidx != -1) {
        for (k = 0; k < 256; k++) {
            uint32_t cp = f->uni[k] ? f->uni[k] : (uint32_t)k;
            f->w[k] = std_width(stdidx, cp);
        }
        if (stdidx >= 0) {
            f->ascent = ux_pdf_std_fonts[stdidx].ascent;
            f->descent = ux_pdf_std_fonts[stdidx].descent;
        }
    }
    if (f->missing_w <= 0) f->missing_w = stdidx == -2 ? 600 : 500;
}

static int cmp_wr(const void *a, const void *b)
{
    const pdf_wrange *x = (const pdf_wrange *)a, *y = (const pdf_wrange *)b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static void load_composite(pdf *p, pdf_font *f, pdf_obj *d)
{
    pdf_obj *enc = pdf_dget(p, d, "Encoding"), *desc = pdf_dget(p, d, "DescendantFonts"), *df = NULL, *w;
    f->composite = 1;
    f->dw = 1000;
    if (desc && desc->t == PO_ARR && desc->u.a.n) df = pdf_res(p, desc->u.a.v[0]);
    else if (desc && desc->t == PO_DICT) df = desc;
    if (enc && enc->t == PO_NAME) {
        const char *nm = (const char *)enc->u.s.p;
        size_t n = strlen(nm);
        f->vertical = n >= 2 && !strcmp(nm + n - 2, "-V");
        if (!strncmp(nm, "Identity", 8)) f->enc_identity = 1;
        else if (strstr(nm, "UCS2") || strstr(nm, "UTF16")) f->enc_unicode = 1;
        else if (strstr(nm, "RKSJ") || strstr(nm, "EUC") || strstr(nm, "GBK") || strstr(nm, "GBpc") ||
                 strstr(nm, "B5") || strstr(nm, "KSC") || strstr(nm, "ETen") || strstr(nm, "HKscs")) {
            /* multi-byte legacy encodings: one byte below 0x80, else two */
            static pdf_cspace cs[2] = {{0x00, 0x80, 1}, {0x8100, 0xFEFF, 2}};
            f->enc.cs = cs;
            f->enc.ncs = 2;
        } else f->enc_identity = 1;
    } else if (enc && enc->t == PO_STREAM) {
        ux_buf b;
        int ident = 0;
        pdf_obj *wm = pdf_dget(p, enc, "WMode");
        ux_buf_init(&b);
        pdf_stream(p, enc, &b);
        cmap_parse(p, (const uint8_t *)b.p, b.n, 0, &f->enc, &ident);
        ux_buf_free(&b);
        if (ident && !f->enc.nr) f->enc_identity = 1;
        if (!f->enc.ncs && !f->enc.nr) f->enc_identity = 1;
        f->vertical = wm && wm->t == PO_INT && wm->u.i == 1;
    } else f->enc_identity = 1;
    if (!df) return;
    f->dw = pdf_num_or(p, pdf_dget_raw(df, "DW"), 1000);
    w = pdf_dget(p, df, "W");
    if (w && w->t == PO_ARR) {
        size_t i = 0, cap = 0;
        while (i < w->u.a.n) {
            double a, b2, ww;
            pdf_obj *x = pdf_res(p, w->u.a.v[i]);
            pdf_obj *y = i + 1 < w->u.a.n ? pdf_res(p, w->u.a.v[i + 1]) : NULL;
            if (!pdf_num(x, &a) || !y) break;
            if (y->t == PO_ARR) { /* c [w1 w2 ...] */
                size_t j;
                for (j = 0; j < y->u.a.n; j++) {
                    if (!pdf_num(pdf_res(p, y->u.a.v[j]), &ww)) continue;
                    if (f->ncw == cap) {
                        size_t nc = cap ? cap * 2 : 64;
                        pdf_wrange *ncw = (pdf_wrange *)ux_arena_realloc(&p->arena, f->cw, cap * sizeof *ncw, nc * sizeof *ncw);
                        if (!ncw) return;
                        f->cw = ncw;
                        cap = nc;
                    }
                    f->cw[f->ncw].lo = f->cw[f->ncw].hi = (uint32_t)a + (uint32_t)j;
                    f->cw[f->ncw].w = ww;
                    f->ncw++;
                }
                i += 2;
            } else { /* c1 c2 w */
                pdf_obj *z = i + 2 < w->u.a.n ? pdf_res(p, w->u.a.v[i + 2]) : NULL;
                if (!pdf_num(y, &b2) || !pdf_num(z, &ww)) break;
                if (f->ncw == cap) {
                    size_t nc = cap ? cap * 2 : 64;
                    pdf_wrange *ncw = (pdf_wrange *)ux_arena_realloc(&p->arena, f->cw, cap * sizeof *ncw, nc * sizeof *ncw);
                    if (!ncw) return;
                    f->cw = ncw;
                    cap = nc;
                }
                f->cw[f->ncw].lo = (uint32_t)a;
                f->cw[f->ncw].hi = (uint32_t)b2;
                f->cw[f->ncw].w = ww;
                f->ncw++;
                i += 3;
            }
        }
    }
    if (f->ncw > 1) qsort(f->cw, f->ncw, sizeof *f->cw, cmp_wr);
    {
        pdf_obj *fd = pdf_dget(p, df, "FontDescriptor");
        pdf_obj *bf = pdf_dget(p, df, "BaseFont");
        if (fd) load_descriptor(p, f, fd, bf && bf->t == PO_NAME ? strip_subset((const char *)bf->u.s.p) : f->name);
        /* CID-keyed predefined orderings with a UCS-2 encoding need nothing
         * more; Identity without ToUnicode cannot be decoded (no cmap use) */
    }
}

pdf_font *pdf_font_load(pdf *p, pdf_obj *d)
{
    pdf_font *f;
    pdf_obj *sub, *bf;
    const char *base = "";
    size_t i;
    for (i = 0; i < p->nfonts; i++)
        if (p->fonts[i].dict == d) return p->fonts[i].font;
    f = (pdf_font *)ux_arena_alloc(&p->arena, sizeof *f);
    if (!f) return NULL;
    f->fm[0] = f->fm[3] = 0.001;
    f->ascent = 750;
    f->descent = -250;
    f->missing_w = 0;
    if (d && (d->t == PO_DICT || d->t == PO_STREAM)) {
        sub = pdf_dget(p, d, "Subtype");
        bf = pdf_dget(p, d, "BaseFont");
        if (bf && bf->t == PO_NAME) base = strip_subset((const char *)bf->u.s.p);
        {
            size_t n = strlen(base);
            if (n >= sizeof f->name) n = sizeof f->name - 1;
            memcpy(f->name, base, n);
        }
        load_descriptor(p, f, pdf_dget(p, d, "FontDescriptor"), base);
        if (pdf_is_name(sub, "Type0")) {
            load_composite(p, f, d);
        } else {
            if (pdf_is_name(sub, "Type3")) {
                pdf_obj *fm = pdf_dget(p, d, "FontMatrix");
                f->type3 = 1;
                if (fm && fm->t == PO_ARR && fm->u.a.n == 6) {
                    int k;
                    for (k = 0; k < 6; k++) f->fm[k] = pdf_num_or(p, fm->u.a.v[k], k == 0 || k == 3 ? 0.001 : 0);
                    if (f->fm[0] == 0 && f->fm[1] == 0) f->fm[0] = 0.001;
                    if (f->fm[3] == 0 && f->fm[2] == 0) f->fm[3] = 0.001;
                }
                f->ascent = 800;
                f->descent = -200;
            }
            load_simple(p, f, d, base);
        }
        load_tounicode(p, f, pdf_dget(p, d, "ToUnicode"));
    } else {
        int k;
        for (k = 0; k < 256; k++) {
            f->uni[k] = ux_pdf_enc_std[k];
            f->w[k] = std_width(0, f->uni[k]);
        }
        f->missing_w = 500;
    }
    if (p->nfonts == p->capfonts) {
        size_t nc = p->capfonts ? p->capfonts * 2 : 16;
        struct pdf_fcache *nf = (struct pdf_fcache *)realloc(p->fonts, nc * sizeof *nf);
        if (!nf) return f;
        p->fonts = nf;
        p->capfonts = nc;
    }
    p->fonts[p->nfonts].dict = d;
    p->fonts[p->nfonts].font = f;
    p->nfonts++;
    return f;
}

size_t pdf_font_code(const pdf_font *f, const uint8_t *s, size_t n, uint32_t *code)
{
    if (!f->composite || n == 0) {
        *code = n ? s[0] : 0;
        return 1;
    }
    if (f->enc_identity || f->enc_unicode || !f->enc.ncs) {
        if (n < 2) {
            *code = s[0];
            return 1;
        }
        *code = (uint32_t)s[0] << 8 | s[1];
        return 2;
    }
    {
        size_t nb, i;
        uint32_t v = 0;
        for (nb = 1; nb <= 4 && nb <= n; nb++) {
            v = v << 8 | s[nb - 1];
            for (i = 0; i < f->enc.ncs; i++) {
                const pdf_cspace *c = &f->enc.cs[i];
                if (c->nbytes == nb && v >= c->lo && v <= c->hi) {
                    /* compare byte by byte for multi-byte ranges */
                    int ok = 1;
                    size_t b;
                    for (b = 0; b < nb && ok; b++) {
                        unsigned sh = (unsigned)(8 * (nb - 1 - b));
                        unsigned vb = (v >> sh) & 255, lb = (c->lo >> sh) & 255, hb = (c->hi >> sh) & 255;
                        ok = vb >= lb && vb <= hb;
                    }
                    if (ok) {
                        *code = v;
                        return nb;
                    }
                }
            }
        }
    }
    *code = s[0];
    return 1;
}

static void put_cp(ux_buf *out, uint32_t cp)
{
    /* ligatures decompose as text extractors usually render them */
    switch (cp) {
    case 0xFB00: ux_buf_puts(out, "ff"); return;
    case 0xFB01: ux_buf_puts(out, "fi"); return;
    case 0xFB02: ux_buf_puts(out, "fl"); return;
    case 0xFB03: ux_buf_puts(out, "ffi"); return;
    case 0xFB04: ux_buf_puts(out, "ffl"); return;
    case 0xFB05:
    case 0xFB06: ux_buf_puts(out, "st"); return;
    default: break;
    }
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000) || cp == 0xFFFE || cp == 0xFFFF) return;
    if (cp < 0x20 || cp == 0x7F) {
        if (cp == 9 || cp == 10 || cp == 13) ux_buf_putc(out, ' ');
        return;
    }
    if (cp == 0xA0 || cp == 0x2002 || cp == 0x2003 || cp == 0x2009 || cp == 0x200A || cp == 0x3000) cp = ' ';
    if (cp == 0xAD) cp = '-';
    ux_utf8_put(out, cp);
}

int pdf_font_text(const pdf_font *f, uint32_t code, ux_buf *out)
{
    size_t before = out->n;
    if (f->has_tounicode) {
        const pdf_cmap_range *r = cmap_find(&f->tounicode, code);
        if (r) {
            if (r->seq) {
                int k;
                /* a ligature of RTL letters is in logical order, but the
                 * glyphs around it are visual: emit it reversed so the
                 * line-level reversal restores it */
                uint32_t c0 = r->seq[0];
                int rtl = (c0 >= 0x0590 && c0 <= 0x08FF) || (c0 >= 0xFB1D && c0 <= 0xFDFF) || (c0 >= 0xFE70 && c0 <= 0xFEFF);
                if (rtl)
                    for (k = r->nseq; k > 0; k--) put_cp(out, r->seq[k - 1]);
                else
                    for (k = 0; k < r->nseq; k++) put_cp(out, r->seq[k]);
            } else put_cp(out, r->dst + (code - r->lo));
            return out->n > before;
        }
    }
    if (!f->composite) {
        uint32_t cp = f->uni[code & 255];
        if (!cp && code >= 32 && code < 127 && !f->type3) cp = code; /* best guess */
        put_cp(out, cp);
    } else if (f->enc_unicode) {
        put_cp(out, code);
    }
    return out->n > before;
}

double pdf_font_width(const pdf_font *f, uint32_t code)
{
    double w;
    if (!f->composite) {
        w = f->w[code & 255];
        if (w < 0) w = f->missing_w;
        return w * f->fm[0];
    } else {
        uint32_t cid = code;
        size_t i;
        if (f->enc.nr) {
            const pdf_cmap_range *r = cmap_find(&f->enc, code);
            cid = r ? r->dst + (code - r->lo) : 0;
        }
        size_t lo = 0, hi = f->ncw;
        w = f->dw;
        while (lo < hi) { /* last range starting at or before cid */
            size_t mid = (lo + hi) / 2;
            if (f->cw[mid].lo <= cid) lo = mid + 1;
            else hi = mid;
        }
        for (i = lo; i > 0 && lo - i < 8; i--)
            if (cid >= f->cw[i - 1].lo && cid <= f->cw[i - 1].hi) {
                w = f->cw[i - 1].w;
                break;
            }
        return w * 0.001;
    }
}
