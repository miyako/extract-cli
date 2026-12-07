/* html.c - HTML as docling's HTMLDocumentBackend reads it (no browser).
 *
 * The page is parsed into a tree the way Beautiful Soup's html.parser
 * builder makes it (hdom.c), mended the way docling mends it (implied end
 * tags, block elements inside <p>, <br> as a sentinel character, <q>
 * quotation marks), and walked with docling's rules: runs of inline text
 * become text items (an inline group when they differ in formatting or
 * link), headings open sections, lists, tables (rich cells), pictures,
 * code blocks, footers and details. The hierarchy docling builds is kept
 * as it is (doc->tree). What precedes the first heading is furniture.
 *
 * Forms (class "form_region") are walked as plain content: docling's field
 * regions are not made. Charset: a BOM, then a declared charset, then UTF-8
 * when the bytes are valid UTF-8, else Windows-1252.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _MSC_VER
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif

#include "extract/codepage.h"
#include "common.h"
#include "hdom.h"

#define SENT "\xEE\x80\x80" /* U+E000: docling's <br> */
#define SENT_N 3

/* tree.c: docling's CodeLanguageLabel for a language name or alias */
const char *ux_code_language(const char *info, size_t n);

#define CAPTIONED 1u /* hnode flag: a figure whose caption is used */

/* ------------------------------------------------- Python str on UTF-8 */

/* str.isspace() for one code point */
static int py_space(uint32_t c)
{
    return (c >= 9 && c <= 13) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F ||
           c == 0x3000;
}

static size_t next_cp(const char *s, size_t n, uint32_t *c) { return ux_utf8_next((const uint8_t *)s, n, c); }

static size_t last_start(const char *s, size_t n)
{
    size_t i = n;
    while (i > 0) {
        i--;
        if (((unsigned char)s[i] & 0xC0) != 0x80) break;
    }
    return i;
}

static int first_space(const char *s, size_t n)
{
    uint32_t c;
    if (!n) return 0;
    next_cp(s, n, &c);
    return py_space(c);
}

static int last_space(const char *s, size_t n)
{
    uint32_t c;
    size_t i;
    if (!n) return 0;
    i = last_start(s, n);
    next_cp(s + i, n - i, &c);
    return py_space(c);
}

static void lstrip(const char **s, size_t *n)
{
    while (*n) {
        uint32_t c;
        size_t l = next_cp(*s, *n, &c);
        if (!py_space(c)) break;
        *s += l;
        *n -= l;
    }
}

static void rstrip(const char *s, size_t *n)
{
    while (*n) {
        size_t i = last_start(s, *n);
        uint32_t c;
        next_cp(s + i, *n - i, &c);
        if (!py_space(c)) break;
        *n = i;
    }
}

static void strip(const char **s, size_t *n)
{
    lstrip(s, n);
    rstrip(*s, n);
}

static int blank(const char *s, size_t n)
{
    strip(&s, &n);
    return n == 0;
}

/* re.sub(r"\s+", " ", s) */
static void put_collapsed(ux_buf *o, const char *s, size_t n)
{
    size_t i = 0;
    int in = 0;
    while (i < n) {
        uint32_t c;
        size_t l = next_cp(s + i, n - i, &c);
        if (py_space(c)) {
            if (!in) ux_buf_putc(o, ' ');
            in = 1;
        } else {
            ux_buf_put(o, s + i, l);
            in = 0;
        }
        i += l;
    }
}

static int has_sent(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i + SENT_N <= n; i++)
        if (!memcmp(s + i, SENT, SENT_N)) return 1;
    return 0;
}

/* docling's _resolve_line_breaks: " *[ ]*" becomes "\n" */
static void put_resolved(ux_buf *o, const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        if (s[i] == ' ') {
            size_t j = i;
            while (j < n && s[j] == ' ') j++;
            if (!(j + SENT_N <= n && !memcmp(s + j, SENT, SENT_N))) {
                ux_buf_put(o, s + i, j - i);
                i = j;
                continue;
            }
            i = j;
        }
        if (i + SENT_N <= n && !memcmp(s + i, SENT, SENT_N)) {
            i += SENT_N;
            for (;;) {
                if (i < n && s[i] == ' ') i++;
                else if (i + SENT_N <= n && !memcmp(s + i, SENT, SENT_N)) i += SENT_N;
                else break;
            }
            ux_buf_putc(o, '\n');
            continue;
        }
        ux_buf_putc(o, s[i]);
        i++;
    }
}

/* docling's _clean_unicode: no-break spaces become spaces, dashes "-",
 * curly quotes straight ones, invisible marks go */
static void put_clean(ux_buf *o, const char *s, size_t n)
{
    size_t i = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (i < n) {
        unsigned c0 = p[i], c1 = i + 1 < n ? p[i + 1] : 0, c2 = i + 2 < n ? p[i + 2] : 0;
        const char *rep = NULL;
        size_t len = 0;
        if (c0 == 0xC2 && (c1 == 0xA0 || c1 == 0xAD)) {
            rep = c1 == 0xA0 ? " " : "";
            len = 2;
        } else if (c0 == 0xE2 && c1 == 0x80) {
            len = 3;
            if (c2 >= 0x8B && c2 <= 0x8D) rep = "";
            else if (c2 >= 0x90 && c2 <= 0x95) rep = "-";
            else if (c2 == 0x98 || c2 == 0x99) rep = "'";
            else if (c2 == 0x9C || c2 == 0x9D) rep = "\"";
            else if (c2 == 0xA6) rep = "...";
            else if (c2 == 0xAF) rep = " ";
        } else if (c0 == 0xE2 && c1 == 0x81 && c2 == 0xA0) {
            rep = "";
            len = 3;
        } else if (c0 == 0xEF && c1 == 0xBB && c2 == 0xBF) {
            rep = "";
            len = 3;
        }
        if (rep) {
            ux_buf_puts(o, rep);
            i += len;
        } else {
            ux_buf_putc(o, s[i]);
            i++;
        }
    }
}

/* ------------------------------------------------------ annotated text */

/* docling's AnnotatedText: a run with its formatting (UX_F_*, 0 for none)
 * and link (normalized, NULL for none) */
typedef struct {
    char       *t;
    size_t      n;
    unsigned    fmt;
    const char *href;
    int         code, formula;
} at_t;

typedef struct {
    at_t  *v;
    size_t n, cap;
    int    oom;
} atl;

static int same_href(const char *a, const char *b) { return a == b || (a && b && !strcmp(a, b)); }

static at_t *atl_add(atl *l, const char *t, size_t n, unsigned fmt, const char *href, int code, int formula)
{
    at_t *a;
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 8;
        at_t *nv = (at_t *)realloc(l->v, nc * sizeof *nv);
        if (!nv) { l->oom = 1; return NULL; }
        l->v = nv;
        l->cap = nc;
    }
    a = &l->v[l->n];
    a->t = (char *)malloc(n + 1);
    if (!a->t) { l->oom = 1; return NULL; }
    if (n) memcpy(a->t, t, n);
    a->t[n] = '\0';
    a->n = n;
    a->fmt = fmt;
    a->href = href;
    a->code = code;
    a->formula = formula;
    l->n++;
    return a;
}

static void atl_free(atl *l)
{
    size_t i;
    for (i = 0; i < l->n; i++) free(l->v[i].t);
    free(l->v);
    memset(l, 0, sizeof *l);
}

/* append text to a run */
static void at_cat(atl *l, at_t *a, const char *s, size_t n)
{
    char *nt = (char *)realloc(a->t, a->n + n + 1);
    if (!nt) { l->oom = 1; return; }
    memcpy(nt + a->n, s, n);
    a->n += n;
    nt[a->n] = '\0';
    a->t = nt;
}

/* simplify_text_elements: neighbours alike are joined */
static void atl_simplify(const atl *in, atl *out)
{
    ux_buf text;
    const at_t *f;
    unsigned fmt;
    const char *href;
    int code;
    size_t i;
    if (!in->n) return;
    ux_buf_init(&text);
    f = &in->v[0];
    ux_buf_put(&text, f->t, f->n);
    fmt = f->fmt;
    href = f->href;
    code = f->code;
    for (i = 1; i < in->n; i++) {
        const at_t *a = &in->v[i];
        if (!in->v[i - 1].formula && !a->formula && same_href(href, a->href) && fmt == a->fmt && code == a->code) {
            ux_buf_put(&text, a->t, a->n);
        } else {
            atl_add(out, text.p ? text.p : "", text.n, fmt, href, code, in->v[i - 1].formula);
            ux_buf_reset(&text);
            ux_buf_put(&text, a->t, a->n);
            fmt = a->fmt;
            href = a->href;
            code = a->code;
        }
    }
    if (text.n) atl_add(out, text.p, text.n, fmt, href, code, in->v[in->n - 1].formula);
    if (text.oom) out->oom = 1;
    ux_buf_free(&text);
}

/* normalize_whitespace: each run stripped, one space between runs where
 * there was white space */
static void atl_normalize(const atl *in, atl *out)
{
    int pending = 0;
    size_t i;
    for (i = 0; i < in->n && !out->oom; i++) {
        const at_t *a = &in->v[i];
        const char *core = a->t;
        size_t cn = a->n;
        ux_buf pre;
        if (!a->n) continue;
        strip(&core, &cn);
        if (!cn) {
            pending = 1;
            continue;
        }
        ux_buf_init(&pre);
        if ((pending || first_space(a->t, a->n)) && out->n) {
            at_t *last = &out->v[out->n - 1];
            if (!(last->code || last->formula)) at_cat(out, last, " ", 1);
            else if (!(a->code || a->formula)) ux_buf_putc(&pre, ' ');
            else atl_add(out, " ", 1, 0, NULL, 0, 0);
        }
        pending = last_space(a->t, a->n);
        ux_buf_put(&pre, core, cn);
        atl_add(out, pre.p ? pre.p : "", pre.n, a->fmt, a->href, a->code, a->formula);
        if (pre.oom) out->oom = 1;
        ux_buf_free(&pre);
    }
}

typedef struct {
    atl   *v;
    size_t n, cap;
} atll;

static atl *atll_new(atll *ll)
{
    if (ll->n == ll->cap) {
        size_t nc = ll->cap ? ll->cap * 2 : 4;
        atl *nv = (atl *)realloc(ll->v, nc * sizeof *nv);
        if (!nv) return NULL;
        ll->v = nv;
        ll->cap = nc;
    }
    memset(&ll->v[ll->n], 0, sizeof(atl));
    return &ll->v[ll->n++];
}

static void atll_free(atll *ll)
{
    size_t i;
    for (i = 0; i < ll->n; i++) atl_free(&ll->v[i]);
    free(ll->v);
    memset(ll, 0, sizeof *ll);
}

/* split_by_newline: two sentinels end a paragraph, one is a line break */
static int atl_split(const atl *in, atll *out)
{
    atl *cur = NULL;
    size_t i;
    for (i = 0; i < in->n; i++) {
        const at_t *a = &in->v[i];
        size_t s = 0;
        if (!cur && !(cur = atll_new(out))) return -1;
        if (!has_sent(a->t, a->n)) {
            atl_add(cur, a->t, a->n, a->fmt, a->href, a->code, a->formula);
            continue;
        }
        for (;;) { /* the pieces between double sentinels */
            size_t e = s, k;
            ux_buf piece, fixed;
            int last;
            while (e + 2 * SENT_N <= a->n && memcmp(a->t + e, SENT SENT, 2 * SENT_N)) e++;
            last = e + 2 * SENT_N > a->n;
            if (last) e = a->n;
            ux_buf_init(&piece);
            ux_buf_init(&fixed);
            for (k = s; k < e;) {
                if (k + SENT_N <= e && !memcmp(a->t + k, SENT, SENT_N)) {
                    ux_buf_putc(&piece, '\n');
                    k += SENT_N;
                } else {
                    ux_buf_putc(&piece, a->t[k++]);
                }
            }
            for (k = 0; k < piece.n;) { /* re.sub(" *\n *", "\n") */
                if (piece.p[k] == ' ' || piece.p[k] == '\n') {
                    size_t j = k;
                    int nl = 0;
                    while (j < piece.n && piece.p[j] == ' ') j++;
                    if (j < piece.n && piece.p[j] == '\n') {
                        nl = 1;
                        j++;
                        while (j < piece.n && piece.p[j] == ' ') j++;
                    }
                    if (nl) {
                        ux_buf_putc(&fixed, '\n');
                        k = j;
                        continue;
                    }
                    ux_buf_put(&fixed, piece.p + k, j - k);
                    k = j;
                    continue;
                }
                ux_buf_putc(&fixed, piece.p[k++]);
            }
            atl_add(cur, fixed.p ? fixed.p : "", fixed.n, a->fmt, a->href, a->code, a->formula);
            ux_buf_free(&piece);
            ux_buf_free(&fixed);
            if (last) break;
            if (!(cur = atll_new(out))) return -1;
            s = e + 2 * SENT_N;
        }
    }
    return 0;
}

/* to_single_text_element */
typedef struct {
    ux_buf      text;
    unsigned    fmt;
    const char *href;
    int         code;
} at_one;

static void atl_single(const atl *l, at_one *o)
{
    ux_buf raw;
    const char *s;
    size_t i, n;
    int first = 1, same_f = 1, same_h = 1;
    unsigned f = 0;
    const char *h = NULL;
    ux_buf_init(&o->text);
    ux_buf_init(&raw);
    o->code = 0;
    for (i = 0; i < l->n; i++) {
        const at_t *a = &l->v[i];
        if (!blank(a->t, a->n)) {
            if (first) {
                f = a->fmt;
                h = a->href;
                first = 0;
            } else {
                if (a->fmt != f) same_f = 0;
                if (!same_href(a->href, h)) same_h = 0;
            }
        }
        ux_buf_put(&raw, a->t, a->n);
        if (a->code) o->code = 1;
    }
    o->fmt = same_f ? f : 0;
    o->href = same_h ? h : NULL;
    {
        ux_buf r;
        ux_buf_init(&r);
        put_resolved(&r, raw.p ? raw.p : "", raw.n);
        s = r.p ? r.p : "";
        n = r.n;
        strip(&s, &n);
        ux_buf_put(&o->text, s, n);
        ux_buf_free(&r);
    }
    ux_buf_free(&raw);
}

/* --------------------------------------------------------- the context */

/* a docling item: its block and where it hangs */
typedef struct hdn hdn;
struct hdn {
    ux_block *b; /* NULL for the body */
    hdn      *parent;
    hdn     **kids;
    size_t    nk, ck;
};

typedef struct {
    hdn  **v;
    size_t n, cap;
} refs;

typedef struct {
    ux_doc     *d;
    hdom        dom;
    hnode      *content;
    hdn         body;
    hdn       **par; /* docling's parents: par[i] NULL is the body */
    size_t      npar;
    int         level;
    int         layer;
    int        *ftags; /* format tags in effect (indexes into FMT_TAGS) */
    size_t      nf, cf;
    const char *href;  /* the link in effect */
    int         ntables;
    int         oom;
} hx;

static const char *const FMT_TAGS[] = {"b", "strong", "i", "em", "var", "s", "del", "u", "ins",
                                       "sub", "sup", "code", "kbd", "samp", NULL};
static const char *const INLINE_TAGS[] = {"a", "abbr", "b", "bdi", "bdo", "cite", "code", "data", "dfn",
                                          "em", "i", "kbd", "label", "mark", "q", "s", "samp", "small",
                                          "span", "strong", "sub", "sup", "u", "var", NULL};
static const char *const BLOCK_TAGS[] = {"address", "details", "dl", "figure", "footer", "img", "h1", "h2",
                                         "h3", "h4", "h5", "h6", "ol", "p", "pre", "signature", "stamp",
                                         "summary", "table", "ul", NULL};
static const char *const PARA_BREAKERS[] = {"address", "article", "aside", "blockquote", "div", "dl",
                                            "fieldset", "figcaption", "figure", "footer", "form", "h1",
                                            "h2", "h3", "h4", "h5", "h6", "header", "hr", "main", "nav",
                                            "ol", "ul", "li", "p", "pre", "section", "table", "thead",
                                            "tbody", "tfoot", "tr", "td", NULL};
static const char *const TEXT_BLOCK_TAGS[] = {"p", "li", "th", "td", NULL};
static const char *const LIST_TAGS[] = {"ul", "ol", "dl", NULL};
static const char *const LIST_TABLE_TAGS[] = {"ul", "ol", "dl", "table", NULL};
static const char *const HEADINGS[] = {"h1", "h2", "h3", "h4", "h5", "h6", NULL};
static const char *const TABLE_SECTIONS[] = {"thead", "tbody", "tfoot", NULL};

static int in_set(const char *name, const char *const *l)
{
    for (; *l; l++)
        if (!strcmp(name, *l)) return 1;
    return 0;
}

static int tag_in(const hnode *x, const char *const *l) { return x && x->type == HN_TAG && in_set(x->name, l); }

static int fmt_index(const char *name)
{
    int k;
    for (k = 0; FMT_TAGS[k]; k++)
        if (!strcmp(name, FMT_TAGS[k])) return k;
    return -1;
}

static void push_fmt(hx *x, int k)
{
    if (x->nf == x->cf) {
        size_t nc = x->cf ? x->cf * 2 : 16;
        int *nv = (int *)realloc(x->ftags, nc * sizeof *nv);
        if (!nv) { x->oom = 1; return; }
        x->ftags = nv;
        x->cf = nc;
    }
    x->ftags[x->nf++] = k;
}

/* docling's _formatting: 0 when no format tag sets anything */
static unsigned cur_fmt(const hx *x)
{
    unsigned f = 0;
    size_t i;
    for (i = 0; i < x->nf; i++) switch (x->ftags[i]) {
        case 0: case 1: f |= UX_F_BOLD; break;
        case 2: case 3: case 4: f |= UX_F_ITALIC; break;
        case 5: case 6: f |= UX_F_STRIKE; break;
        case 7: case 8: f |= UX_F_UNDERLINE; break;
        case 9: f = (f & ~(unsigned)UX_F_SUP) | UX_F_SUB; break;
        case 10: f = (f & ~(unsigned)UX_F_SUB) | UX_F_SUP; break;
        default: break;
        }
    return f ? f | UX_F_FMT : 0;
}

static int cur_code(const hx *x)
{
    size_t i;
    for (i = 0; i < x->nf; i++)
        if (x->ftags[i] >= 11) return 1;
    return 0;
}

static hdn *par(const hx *x, int i) { return i >= 0 && (size_t)i < x->npar ? x->par[i] : NULL; }

static void set_par(hx *x, int i, hdn *v)
{
    if (i < 0) return;
    if ((size_t)i >= x->npar) {
        size_t nc = (size_t)i + 16, k;
        hdn **nv;
        if (!v) return;
        nv = (hdn **)realloc(x->par, nc * sizeof *nv);
        if (!nv) { x->oom = 1; return; }
        for (k = x->npar; k < nc; k++) nv[k] = NULL;
        x->par = nv;
        x->npar = nc;
    }
    x->par[i] = v;
}

static void refs_add(hx *x, refs *r, hdn *h)
{
    if (!h) return;
    if (r->n == r->cap) {
        size_t nc = r->cap ? r->cap * 2 : 8;
        hdn **nv = (hdn **)realloc(r->v, nc * sizeof *nv);
        if (!nv) { x->oom = 1; return; }
        r->v = nv;
        r->cap = nc;
    }
    r->v[r->n++] = h;
}

static void refs_cat(hx *x, refs *dst, refs *src)
{
    size_t i;
    for (i = 0; i < src->n; i++) refs_add(x, dst, src->v[i]);
    free(src->v);
    memset(src, 0, sizeof *src);
}

static void kid_add(hx *x, hdn *p, hdn *k)
{
    if (p->nk == p->ck) {
        size_t nc = p->ck ? p->ck * 2 : 4;
        hdn **nv = (hdn **)ux_arena_realloc(&x->d->arena, p->kids, p->ck * sizeof *nv, nc * sizeof *nv);
        if (!nv) { x->oom = 1; return; }
        p->kids = nv;
        p->ck = nc;
    }
    p->kids[p->nk++] = k;
    k->parent = p;
}

static void kid_remove(hdn *p, hdn *k)
{
    size_t i;
    for (i = 0; i < p->nk; i++)
        if (p->kids[i] == k) {
            memmove(p->kids + i, p->kids + i + 1, (p->nk - i - 1) * sizeof *p->kids);
            p->nk--;
            return;
        }
}

/* a new item under parent (NULL: the body) */
static hdn *new_item(hx *x, ux_kind kind, int level, hdn *parent, int layer)
{
    ux_block *b;
    hdn *h, *pp = parent ? parent : &x->body;
    if (x->oom) return NULL;
    b = ux_doc_new_block(x->d, kind);
    h = b ? (hdn *)ux_arena_alloc(&x->d->arena, sizeof *h) : NULL;
    if (!h) { x->oom = 1; return NULL; }
    b->level = level;
    b->layer = layer;
    b->parent = pp->b;
    ux_doc_push(x->d, b);
    h->b = b;
    kid_add(x, pp, h);
    return h;
}

static void set_text(hx *x, ux_block *b, const char *t, size_t n, const char *orig, size_t on, unsigned fmt,
                     const char *href)
{
    b->text = ux_doc_str(x->d, t, n);
    if (!b->text.p) x->oom = 1;
    if (orig && (on != n || memcmp(orig, t, n))) {
        b->orig = ux_doc_str(x->d, orig, on);
        if (!b->orig.p) x->oom = 1;
    }
    if (fmt || href) {
        ux_span *sp = (ux_span *)ux_arena_alloc(&x->d->arena, sizeof *sp);
        if (!sp) { x->oom = 1; return; }
        sp->start = 0;
        sp->len = n;
        sp->fmt = fmt;
        if (href) sp->href = ux_doc_str(x->d, href, strlen(href));
        b->spans = sp;
        b->n_spans = 1;
    }
}

/* a text item; orig NULL: the text */
static hdn *add_text(hx *x, ux_kind kind, int level, hdn *parent, const char *t, size_t n, const char *orig,
                     size_t on, unsigned fmt, const char *href, int layer)
{
    hdn *h = new_item(x, kind, level, parent, layer);
    if (h) set_text(x, h->b, t, n, orig, on, fmt, href);
    return h;
}

/* a text item of cleaned text */
static hdn *add_clean(hx *x, ux_kind kind, int level, hdn *parent, const char *t, size_t n, const char *orig,
                      size_t on, unsigned fmt, const char *href)
{
    ux_buf c;
    hdn *h;
    ux_buf_init(&c);
    put_clean(&c, t, n);
    h = add_text(x, kind, level, parent, c.p ? c.p : "", c.n, orig, on, fmt, href, x->layer);
    if (c.oom) x->oom = 1;
    ux_buf_free(&c);
    return h;
}

static hdn *add_group(hx *x, int label, const char *name, hdn *parent, int layer)
{
    hdn *h = new_item(x, UX_GROUP, label, parent, layer);
    if (h) set_text(x, h->b, name, strlen(name), NULL, 0, 0, NULL);
    return h;
}

/* ------------------------------------------------------------ tag tests */

static const char *attr(const hnode *t, const char *name, size_t *n)
{
    size_t dummy;
    return hd_attr(t, name, n ? n : &dummy);
}

static int has_class(const hnode *t, const char *c) { return t && t->type == HN_TAG && hd_has_class(t, c); }

/* the attribute value lower-cased and stripped equals one of l */
static int attr_in(const hnode *t, const char *name, const char *const *l)
{
    size_t n, k;
    const char *v = attr(t, name, &n);
    char low[16];
    if (!v) return 0;
    strip(&v, &n);
    if (n >= sizeof low) return 0;
    for (k = 0; k < n; k++) low[k] = (char)tolower((unsigned char)v[k]);
    low[n] = '\0';
    return in_set(low, l);
}

static const char *const TRUTHY[] = {"true", "1", "yes", "on", NULL};
static const char *const TRUTHY3[] = {"true", "1", "yes", NULL};

/* _has_inline_hidden_style */
static int hidden_style(const hnode *t)
{
    size_t n, i, m = 0;
    const char *v = attr(t, "style", &n);
    char *s;
    int r = 0;
    if (!v || blank(v, n)) return 0;
    s = (char *)malloc(n + 1);
    if (!s) return 0;
    for (i = 0; i < n;) { /* lower-cased, white space removed */
        uint32_t c;
        size_t l = next_cp(v + i, n - i, &c);
        if (!py_space(c)) {
            size_t k;
            for (k = 0; k < l; k++) s[m++] = (char)tolower((unsigned char)v[i + k]);
        }
        i += l;
    }
    s[m] = '\0';
    if (strstr(s, "display:none") || strstr(s, "visibility:hidden") || strstr(s, "visibility:collapse")) r = 1;
    else {
        const char *p = s;
        while ((p = strstr(p, "opacity:0")) != NULL) {
            p += 9;
            if (*p == ';' || *p == '\0') { r = 1; break; }
        }
    }
    free(s);
    return r;
}

/* _is_suppressed_tag without a browser: hidden, aria-hidden or a hiding style */
static int suppressed(const hnode *t)
{
    if (!t || t->type != HN_TAG) return 0;
    if (hd_has_attr(t, "hidden")) return 1;
    if (attr_in(t, "aria-hidden", TRUTHY3)) return 1;
    return hidden_style(t);
}

static int custom_checkbox(const hnode *t)
{
    return has_class(t, "checkbox") || has_class(t, "checkbox-box") || has_class(t, "checkbox-input");
}

static int input_checkbox(const hnode *t)
{
    static const char *const types[] = {"checkbox", "radio", NULL};
    return hd_is(t, "input") && attr_in(t, "type", types);
}

static int checkbox_like(const hnode *t) { return input_checkbox(t) || custom_checkbox(t); }

static int checkbox_container(const hnode *t)
{
    const hnode *k;
    if (!(has_class(t, "checkbox-container") || has_class(t, "checkbox-item") || has_class(t, "checkbox-option") ||
          has_class(t, "option")))
        return 0;
    for (k = t->first; k; k = k->next)
        if (k->type == HN_TAG && checkbox_like(k)) return 1;
    return 0;
}

static int checkbox_label(const hnode *t)
{
    if (checkbox_like(t)) return 0;
    if (has_class(t, "checkbox-label")) return 1;
    return t->parent && t->parent->type == HN_TAG && checkbox_container(t->parent);
}

/* an id docling's form extraction gives meaning: key<id>, key<id>_marker, key<id>_value<id> */
static int form_semantic(const hnode *t)
{
    size_t n, i = 3, s;
    const char *v = attr(t, "id", &n);
#define ALNUM(c) (((c) >= 'a' && (c) <= 'z') || ((c) >= 'A' && (c) <= 'Z') || ((c) >= '0' && (c) <= '9'))
    if (!v || n < 4 || memcmp(v, "key", 3)) return 0;
    while (i < n && ALNUM(v[i])) i++;
    if (i == 3) return 0;
    if (i == n) return 1;
    if (n - i == 7 && !memcmp(v + i, "_marker", 7)) return 1;
    if (n - i > 6 && !memcmp(v + i, "_value", 6)) {
        for (s = i + 6; s < n && ALNUM(v[s]); s++) {}
        return s == n;
    }
#undef ALNUM
    return 0;
}

static int has_block_desc(const hnode *t)
{
    const hnode *k;
    for (k = hd_walk(t, t); k; k = hd_walk(t, k))
        if (k->type == HN_TAG && (in_set(k->name, BLOCK_TAGS) || !strcmp(k->name, "input") || custom_checkbox(k)))
            return 1;
    return 0;
}

/* _has_inline_display_style: display: inline... or contents */
static int inline_display(const hnode *t)
{
    size_t n, i;
    const char *v = attr(t, "style", &n);
    if (!v) return 0;
    for (i = 0; i + 7 <= n; i++) {
        size_t j, e;
        const char *val;
        size_t vn;
        char low[16];
        if (strncasecmp(v + i, "display", 7)) continue;
        j = i + 7;
        while (j < n && (v[j] == ' ' || v[j] == '\t' || v[j] == '\n' || v[j] == '\r' || v[j] == '\f' || v[j] == '\v')) j++;
        if (j >= n || v[j] != ':') continue;
        j++;
        while (j < n && (v[j] == ' ' || v[j] == '\t' || v[j] == '\n' || v[j] == '\r' || v[j] == '\f' || v[j] == '\v')) j++;
        e = j;
        while (e < n && v[e] != ';') e++;
        if (e == j) continue; /* [^;]+ needs a character */
        val = v + j;
        vn = e - j;
        strip(&val, &vn);
        if (vn >= 6 && !strncasecmp(val, "inline", 6)) return 1;
        if (vn == 8) {
            size_t k;
            for (k = 0; k < 8; k++) low[k] = (char)tolower((unsigned char)val[k]);
            low[8] = '\0';
            return !strcmp(low, "contents");
        }
        return 0;
    }
    return 0;
}

static int buffer_inline(const hnode *t)
{
    if (in_set(t->name, INLINE_TAGS)) return 1;
    return !strcmp(t->name, "div") && inline_display(t);
}

/* a list (ul/ol/dl) between elem and boundary */
static int list_ancestor(const hnode *elem, const hnode *boundary)
{
    const hnode *p;
    for (p = elem->parent; p && p != boundary; p = p->parent)
        if (tag_in(p, LIST_TAGS)) return 1;
    return 0;
}

static hnode *find_child(const hnode *t, const char *name)
{
    hnode *k;
    for (k = t->first; k; k = k->next)
        if (hd_is(k, name)) return k;
    return NULL;
}

/* --------------------------------------------------------------- links */

/* the target of a link the way docling stores it, in the document's arena.
 * parse: docling's parse_hyperlink (an address without a scheme of two
 * letters or more is a path, a bad URL is no link); else pydantic's
 * AnyUrl | Path. NULL for none. */
static const char *link_target(hx *x, const char *s, size_t n, int parse)
{
    ux_buf u, in;
    const char *r = NULL;
    ux_buf_init(&u);
    ux_buf_init(&in);
    if (parse) {
        size_t i = 0;
        strip(&s, &n);
        if (n >= 7 && !memcmp(s, "file://", 7)) {
            s += 7;
            n -= 7;
        }
        if (!n) return NULL;
        if (isalpha((unsigned char)s[0])) /* urlsplit's scheme */
            while (i < n && (isalnum((unsigned char)s[i]) || s[i] == '+' || s[i] == '-' || s[i] == '.')) i++;
        if (i < n && s[i] == ':' && i > 1) { /* a URL: one pydantic takes */
            const char *p = s + i + 1;
            size_t pn = n - i - 1, k, hs, he;
            char sc[8];
            int special = 0;
            if (i < sizeof sc) {
                for (k = 0; k < i; k++) sc[k] = (char)tolower((unsigned char)s[k]);
                sc[i] = '\0';
                special = !strcmp(sc, "http") || !strcmp(sc, "https") || !strcmp(sc, "ws") || !strcmp(sc, "wss") ||
                          !strcmp(sc, "ftp");
            }
            if (special) {
                while (pn && (*p == '/' || *p == '\\')) { p++; pn--; }
                for (he = 0; he < pn && p[he] != '/' && p[he] != '\\' && p[he] != '?' && p[he] != '#'; he++) {}
                hs = 0;
                for (k = 0; k < he; k++)
                    if (p[k] == '@') hs = k + 1;
                if (hs >= he) return NULL; /* no host */
                if (p[hs] != '[') {
                    size_t c = he;
                    for (k = hs; k < he; k++)
                        if (p[k] == ':') c = k;
                    if (c < he) { /* a port: digits up to 65535 */
                        unsigned long v = 0;
                        if (c == hs) return NULL;
                        for (k = c + 1; k < he; k++) {
                            if (p[k] < '0' || p[k] > '9') return NULL;
                            v = v * 10 + (unsigned long)(p[k] - '0');
                            if (v > 65535) return NULL;
                        }
                    }
                    for (k = hs; k < c; k++)
                        if (strchr(" #%<>?@[\\]^|\t\n\r", p[k])) return NULL;
                }
            }
        } else if (i == 1 && i < n && s[i] == ':') { /* a drive letter: a path */
            ux_buf_puts(&in, "./");
        }
    }
    ux_buf_put(&in, s, n);
    ux_url_normalize(&u, in.p ? in.p : "", in.n);
    if (u.oom || in.oom) x->oom = 1;
    else r = ux_doc_str(x->d, u.p ? u.p : "", u.n).p;
    ux_buf_free(&u);
    ux_buf_free(&in);
    return r;
}

/* _use_hyperlink: returns the link to restore */
static const char *use_link(hx *x, const hnode *a)
{
    const char *old = x->href;
    size_t n;
    const char *h = attr(a, "href", &n);
    if (h && n) x->href = link_target(x, h, n, 1);
    return old;
}

/* ------------------------------------------------------------ get_text */

/* docling's get_text: strings as they are (<br> a line break), a space
 * after p/li/th/td and before one that follows text */
static void get_text(ux_buf *o, const hnode *t)
{
    const hnode *k;
    size_t last = (size_t)-1; /* where the last child's text begins */
    if (t->type == HN_TEXT) {
        size_t i;
        for (i = 0; i < t->tn;) {
            if (i + SENT_N <= t->tn && !memcmp(t->text + i, SENT, SENT_N)) {
                ux_buf_putc(o, '\n');
                i += SENT_N;
            } else {
                ux_buf_putc(o, t->text[i++]);
            }
        }
        return;
    }
    if (t->type == HN_PRE) return;
    for (k = t->first; k; k = k->next) {
        size_t start;
        if (k->type == HN_PRE) continue;
        if (k->type == HN_TAG && in_set(k->name, TEXT_BLOCK_TAGS) && last != (size_t)-1 && o->n > last &&
            !last_space(o->p + last, o->n - last))
            ux_buf_putc(o, ' ');
        start = o->n;
        get_text(o, k);
        last = start;
    }
    if (t->type == HN_TAG && in_set(t->name, TEXT_BLOCK_TAGS)) ux_buf_putc(o, ' ');
}

/* -------------------------------------------- text and links of a subtree */

/* _collect_parent_format_tags: in the map's order */
static size_t parent_fmt_tags(const hnode *item, int *out)
{
    size_t n = 0;
    int k;
    for (k = 0; FMT_TAGS[k]; k++) {
        const hnode *p;
        for (p = item->parent; p; p = p->parent)
            if (hd_is(p, FMT_TAGS[k])) {
                out[n++] = k;
                break;
            }
    }
    return n;
}

static void extract(hx *x, const hnode *item, int ignore_list, int find_parent, int keep_nl, atl *out);

static void extract_children(hx *x, const hnode *t, int ignore_list, int keep_nl, atl *out)
{
    size_t base = out->n, *edges = NULL, ne = 0, ce = 0, i;
    const hnode *k;
    for (k = t->first; k && !x->oom; k = k->next) {
        int fi = k->type == HN_TAG ? fmt_index(k->name) : -1;
        if (fi >= 0) {
            push_fmt(x, fi);
            extract(x, k, ignore_list, 0, keep_nl, out);
            x->nf--;
        } else if (hd_is(k, "a")) {
            const char *old = use_link(x, k);
            extract(x, k, ignore_list, 0, keep_nl, out);
            x->href = old;
        } else {
            size_t before = out->n;
            extract(x, k, ignore_list, 0, keep_nl, out);
            if (tag_in(k, PARA_BREAKERS)) {
                if (ne + 2 > ce) {
                    size_t nc = ce ? ce * 2 : 8;
                    size_t *nv = (size_t *)realloc(edges, nc * sizeof *nv);
                    if (!nv) { x->oom = 1; break; }
                    edges = nv;
                    ce = nc;
                }
                edges[ne++] = before - base;
                edges[ne++] = out->n - base;
            }
        }
    }
    if (!keep_nl && ne) {
        size_t a, b;
        for (a = 1; a < ne; a++) { /* sorted */
            size_t v = edges[a];
            for (b = a; b > 0 && edges[b - 1] > v; b--) edges[b] = edges[b - 1];
            edges[b] = v;
        }
        for (i = 0; i < ne; i++) {
            size_t e = edges[i], len = out->n - base;
            if (i && edges[i - 1] == e) continue;
            if (e > 0 && e < len) {
                at_t *p = &out->v[base + e - 1], *q = &out->v[base + e];
                if (!last_space(p->t, p->n) && !first_space(q->t, q->n)) at_cat(out, p, " ", 1);
            }
        }
    }
    free(edges);
}

/* _extract_text_and_hyperlink_recursively */
static void extract(hx *x, const hnode *item, int ignore_list, int find_parent, int keep_nl, atl *out)
{
    if (x->oom || out->oom) return;
    if (find_parent) {
        int tags[16];
        size_t nt = parent_fmt_tags(item, tags), k;
        const hnode *p;
        for (p = item->parent; p; p = p->parent) {
            size_t hn;
            const char *h;
            if (!hd_is(p, "a")) continue;
            h = attr(p, "href", &hn);
            if (h && hn) {
                const char *old;
                for (k = 0; k < nt; k++) push_fmt(x, tags[k]);
                old = use_link(x, p);
                extract(x, item, ignore_list, 0, 0, out); /* docling drops keep_newlines here */
                x->href = old;
                x->nf -= nt;
                return;
            }
        }
    }
    if (item->type == HN_PRE) return;
    if (item->type == HN_TEXT) {
        const hnode *p = item->parent;
        ux_buf t;
        if (p && p->type == HN_TAG && (suppressed(p) || checkbox_container(p))) return;
        ux_buf_init(&t);
        if (keep_nl) ux_buf_put(&t, item->text, item->tn);
        else put_collapsed(&t, item->text, item->tn);
        if (t.n) {
            atl_add(out, t.p, t.n, cur_fmt(x), x->href, cur_code(x), 0);
        } else if (keep_nl) {
            atl_add(out, "\n", 1, cur_fmt(x), x->href, cur_code(x), 0);
        }
        if (t.oom) x->oom = 1;
        ux_buf_free(&t);
        return;
    }
    if (item->type == HN_TAG) {
        size_t n;
        const char *tex;
        if (suppressed(item) || checkbox_like(item) || checkbox_label(item)) return;
        if (ignore_list && !strcmp(item->name, "figcaption") && hd_is(item->parent, "figure")) {
            static const char *const img[] = {"img", NULL};
            if (hd_find(item->parent, img)) return;
        }
        if (!strcmp(item->name, "span") && (tex = attr(item, "data-math-tex", &n)) != NULL) {
            strip(&tex, &n);
            if (n) {
                atl_add(out, tex, n, cur_fmt(x), x->href, 0, 1);
                return;
            }
        }
        if (ignore_list && in_set(item->name, LIST_TABLE_TAGS)) return;
    }
    extract_children(x, item, ignore_list, keep_nl, out);
}

/* --------------------------------------------------------------- walking */

static void walk_range(hx *x, const hnode *element, hnode *first, const hnode *stop, int skip_figcaption, refs *out);
static void handle_block(hx *x, hnode *t, refs *out);
static void handle_list(hx *x, hnode *t, refs *out);

static void walk(hx *x, const hnode *t, refs *out) { walk_range(x, t, t->first, NULL, 0, out); }

/* walk and forget the items made */
static void walk_quiet(hx *x, const hnode *t)
{
    refs r = {0};
    walk(x, t, &r);
    free(r.v);
}

static void block_quiet(hx *x, hnode *t)
{
    refs r = {0};
    handle_block(x, t, &r);
    free(r.v);
}

/* _use_inline_group: a group for more than one run, or when forced */
static hdn *open_inline(hx *x, size_t nruns, int force)
{
    hdn *g;
    if (!force && nruns <= 1) return NULL;
    g = add_group(x, UX_GROUP_INLINE, "group", par(x, x->level), x->layer);
    if (!g) return NULL;
    set_par(x, x->level + 1, g);
    x->level++;
    return g;
}

static void close_inline(hx *x, hdn *g)
{
    if (!g) return;
    set_par(x, x->level, NULL);
    x->level--;
}

static ux_kind run_kind(const at_t *a) { return a->code ? UX_CODE : a->formula ? UX_FORMULA : UX_PARAGRAPH; }

/* the runs of one paragraph: text, code and formula items */
static void emit_runs(hx *x, const atl *part, int force, refs *out)
{
    hdn *g = open_inline(x, part->n, force);
    size_t i;
    for (i = 0; i < part->n && !x->oom; i++) {
        const at_t *a = &part->v[i];
        hdn *h;
        if (!a->n) continue;
        h = add_clean(x, run_kind(a), 0, par(x, x->level), a->t, a->n, a->t, a->n, a->fmt, a->href);
        if (!g) refs_add(x, out, h);
    }
    if (g) {
        close_inline(x, g);
        refs_add(x, out, g);
    }
}

/* the paragraphs of runs: split at double line breaks, white space normalized */
static void emit_paragraphs(hx *x, const atl *simp, int force_code, refs *out)
{
    atll parts = {0};
    size_t i;
    if (atl_split(simp, &parts)) x->oom = 1;
    for (i = 0; i < parts.n && !x->oom; i++) {
        atl norm = {0};
        atl_normalize(&parts.v[i], &norm);
        if (norm.oom) x->oom = 1;
        emit_runs(x, &norm, force_code && norm.n == 1 && norm.v[0].code, out);
        atl_free(&norm);
    }
    atll_free(&parts);
}

/* _flush_buffer */
static void flush(hx *x, const hnode *element, atl *buf, refs *out)
{
    atl simp = {0};
    size_t i, total = 0;
    if (!buf->n) return;
    if (buf->oom) x->oom = 1;
    atl_simplify(buf, &simp);
    atl_free(buf);
    for (i = 0; i < simp.n; i++) total += simp.v[i].n;
    if (total) {
        int pp = element->type == HN_TAG && (!strcmp(element->name, "p") || !strcmp(element->name, "pre"));
        emit_paragraphs(x, &simp, !pp, out);
    }
    if (simp.oom) x->oom = 1;
    atl_free(&simp);
}

/* normalize_checkbox_text into o; 0 when it is empty */
static int checkbox_norm(ux_buf *o, const char *s, size_t n)
{
    ux_buf c;
    const char *p;
    size_t pn, start = o->n;
    ux_buf_init(&c);
    put_collapsed(&c, s, n);
    p = c.p ? c.p : "";
    pn = c.n;
    strip(&p, &pn);
    if (pn) {
        char low[8];
        size_t k;
        int mark = 0;
        if (pn < sizeof low) {
            for (k = 0; k < pn; k++) low[k] = (char)tolower((unsigned char)p[k]);
            low[pn] = '\0';
            mark = !strcmp(low, "x") || !strcmp(low, "\xE2\x9C\x93") || !strcmp(low, "\xE2\x9C\x94") ||
                   !strcmp(low, "\xE2\x98\x91");
        }
        if (!mark) put_clean(o, p, pn);
    }
    ux_buf_free(&c);
    return o->n > start;
}

/* _extract_text_excluding_tag_obj_ids with one tag left out */
static void text_excluding(ux_buf *o, const hnode *t, const hnode *skip)
{
    static const char *const sp[] = {"p", "li", "div", "label", "span", "td", "th", NULL};
    const hnode *k;
    if (t->type == HN_TEXT || t->type == HN_PRE) {
        size_t i;
        for (i = 0; i < t->tn;) {
            if (i + SENT_N <= t->tn && !memcmp(t->text + i, SENT, SENT_N)) {
                ux_buf_putc(o, '\n');
                i += SENT_N;
            } else {
                ux_buf_putc(o, t->text[i++]);
            }
        }
        return;
    }
    if (t == skip) return;
    for (k = t->first; k; k = k->next) text_excluding(o, k, skip);
    if (t->type == HN_TAG && in_set(t->name, sp)) ux_buf_putc(o, ' ');
}

/* the labels docling finds for a checkbox, joined; into o */
static void checkbox_text(hx *x, const hnode *cb, ux_buf *o)
{
    const hnode *parent = cb->parent && cb->parent->type == HN_TAG ? cb->parent : NULL;
    if (hd_is(cb, "input")) {
        const hnode *labels[64], *k;
        size_t nl = 0, i, idn, an;
        const char *id = attr(cb, "id", &idn), *al;
#define ADD_LABEL(t_) do { size_t q_; for (q_ = 0; q_ < nl && labels[q_] != (t_); q_++) {} \
        if (q_ == nl && nl < 64) labels[nl++] = (t_); } while (0)
        if (id && idn) {
            for (k = x->dom.root; k; k = hd_walk(x->dom.root, k)) {
                size_t fn;
                const char *f;
                if (!hd_is(k, "label")) continue;
                f = attr(k, "for", &fn);
                if (f && fn == idn && !memcmp(f, id, idn)) ADD_LABEL(k);
            }
            if (parent)
                for (k = parent->first; k; k = k->next) {
                    size_t fn;
                    const char *f;
                    if (!hd_is(k, "label")) continue;
                    f = attr(k, "for", &fn);
                    if (f && fn == idn && !memcmp(f, id, idn)) ADD_LABEL(k);
                }
        }
        {
            static const char *const lab[] = {"label", NULL};
            const hnode *w = hd_find_parent(cb, lab);
            if (w) ADD_LABEL(w);
        }
        if ((al = attr(cb, "aria-labelledby", &an)) != NULL) {
            size_t s = 0;
            while (s < an) { /* the ids, split at white space */
                size_t e;
                while (s < an && isspace((unsigned char)al[s])) s++;
                e = s;
                while (e < an && !isspace((unsigned char)al[e])) e++;
                if (e > s)
                    for (k = x->dom.root; k; k = hd_walk(x->dom.root, k)) {
                        size_t vn;
                        const char *v = k->type == HN_TAG ? attr(k, "id", &vn) : NULL;
                        if (v && vn == e - s && !memcmp(v, al + s, vn)) {
                            ADD_LABEL(k);
                            break;
                        }
                    }
                s = e;
            }
        }
#undef ADD_LABEL
        for (i = 0; i < nl; i++) {
            ux_buf raw, one;
            ux_buf_init(&raw);
            ux_buf_init(&one);
            get_text(&raw, labels[i]);
            if (checkbox_norm(&one, raw.p ? raw.p : "", raw.n)) {
                if (o->n) ux_buf_putc(o, ' ');
                ux_buf_put(o, one.p, one.n);
            }
            ux_buf_free(&raw);
            ux_buf_free(&one);
        }
        if (o->n) return;
    }
    if (parent) {
        const hnode *k;
        if (has_class(parent, "checkbox-container")) {
            for (k = parent->first; k; k = k->next) {
                ux_buf raw, one;
                if (k->type != HN_TAG || k == cb || !has_class(k, "checkbox-label")) continue;
                ux_buf_init(&raw);
                ux_buf_init(&one);
                get_text(&raw, k);
                if (checkbox_norm(&one, raw.p ? raw.p : "", raw.n)) {
                    if (o->n) ux_buf_putc(o, ' ');
                    ux_buf_put(o, one.p, one.n);
                }
                ux_buf_free(&raw);
                ux_buf_free(&one);
            }
            if (o->n) return;
        }
        if (has_class(parent, "checkbox-item") || has_class(parent, "checkbox-option") || has_class(parent, "option")) {
            ux_buf raw;
            ux_buf_init(&raw);
            text_excluding(&raw, parent, cb);
            checkbox_norm(o, raw.p ? raw.p : "", raw.n);
            ux_buf_free(&raw);
            if (o->n) return;
        }
    }
    if (!hd_is(cb, "input")) {
        ux_buf raw;
        ux_buf_init(&raw);
        get_text(&raw, cb);
        checkbox_norm(o, raw.p ? raw.p : "", raw.n);
        ux_buf_free(&raw);
    }
}

static int checked(const hnode *t)
{
    if (input_checkbox(t)) return hd_has_attr(t, "checked") || attr_in(t, "aria-checked", TRUTHY);
    if (has_class(t, "checked") || attr_in(t, "aria-checked", TRUTHY) || attr_in(t, "data-checked", TRUTHY)) return 1;
    {
        ux_buf raw, c;
        size_t i;
        int r = 0;
        ux_buf_init(&raw);
        ux_buf_init(&c);
        get_text(&raw, t);
        for (i = 0; i < raw.n;) { /* white space removed, lower case */
            uint32_t cp;
            size_t l = next_cp(raw.p + i, raw.n - i, &cp);
            if (!py_space(cp)) {
                if (l == 1) ux_buf_putc(&c, (char)tolower((unsigned char)raw.p[i]));
                else ux_buf_put(&c, raw.p + i, l);
            }
            i += l;
        }
        if (c.n) {
            const char *s = c.p;
            r = !strcmp(s, "x") || !strcmp(s, "\xE2\x9C\x93") || !strcmp(s, "\xE2\x9C\x94") || !strcmp(s, "\xE2\x98\x91");
        }
        ux_buf_free(&raw);
        ux_buf_free(&c);
        return r;
    }
}

static hdn *emit_custom_checkbox(hx *x, const hnode *t)
{
    ux_buf txt;
    hdn *h;
    if (suppressed(t)) return NULL;
    ux_buf_init(&txt);
    checkbox_text(x, t, &txt);
    h = add_text(x, UX_PARAGRAPH, checked(t) ? 3 : 2, par(x, x->level), txt.p ? txt.p : "", txt.n, NULL, 0,
                 cur_fmt(x), x->href, x->layer);
    if (txt.oom) x->oom = 1;
    ux_buf_free(&txt);
    return h;
}

/* an attribute's value stripped, into o; 0 when empty */
static int attr_stripped(ux_buf *o, const hnode *t, const char *name)
{
    size_t n;
    const char *v = attr(t, name, &n);
    if (!v) return 0;
    strip(&v, &n);
    ux_buf_put(o, v, n);
    return n > 0;
}

static hdn *emit_input(hx *x, const hnode *t)
{
    ux_buf txt;
    hdn *h;
    int level = 0;
    static const char *const hid[] = {"hidden", NULL};
    size_t tn;
    const char *ty = attr(t, "type", &tn);
    if (suppressed(t)) return NULL;
    if (ty) { /* lower-cased, not stripped */
        char low[8];
        size_t k;
        if (tn < sizeof low) {
            for (k = 0; k < tn; k++) low[k] = (char)tolower((unsigned char)ty[k]);
            low[tn] = '\0';
            if (in_set(low, hid)) return NULL;
        }
    }
    ux_buf_init(&txt);
    if (input_checkbox(t)) {
        level = checked(t) ? 3 : 2;
        checkbox_text(x, t, &txt);
        if (!txt.n && hd_is(t->parent, "li")) {
            if (!hd_find(t->parent, BLOCK_TAGS)) {
                ux_buf raw;
                ux_buf_init(&raw);
                text_excluding(&raw, t->parent, t);
                checkbox_norm(&txt, raw.p ? raw.p : "", raw.n);
                ux_buf_free(&raw);
            }
        }
    } else {
        ux_buf raw;
        ux_buf_init(&raw);
        if (!attr_stripped(&raw, t, "value")) {
            ux_buf_reset(&raw);
            if (!attr_stripped(&raw, t, "placeholder")) {
                ux_buf_reset(&raw);
                attr_stripped(&raw, t, "name");
            }
        }
        put_clean(&txt, raw.p ? raw.p : "", raw.n);
        ux_buf_free(&raw);
    }
    h = add_text(x, UX_PARAGRAPH, level, par(x, x->level), txt.p ? txt.p : "", txt.n, NULL, 0, cur_fmt(x), x->href,
                 x->layer);
    if (txt.oom) x->oom = 1;
    ux_buf_free(&txt);
    return h;
}

/* a caption item (of a picture: under it) from runs */
static hdn *emit_caption_runs(hx *x, const atl *runs, hdn *parent)
{
    atl norm = {0};
    at_one one;
    hdn *h = NULL;
    atl_normalize(runs, &norm);
    atl_single(&norm, &one);
    if (one.text.n) h = add_clean(x, UX_PARAGRAPH, 5, parent, one.text.p, one.text.n, one.text.p, one.text.n, one.fmt, one.href);
    if (norm.oom || one.text.oom) x->oom = 1;
    atl_free(&norm);
    ux_buf_free(&one.text);
    return h;
}

/* _emit_caption: a figcaption or a table caption */
static hdn *emit_caption(hx *x, const hnode *cap)
{
    atl l = {0};
    hdn *h;
    extract(x, cap, 0, 1, 0, &l);
    h = emit_caption_runs(x, &l, par(x, x->level));
    atl_free(&l);
    return h;
}

static hdn *emit_image(hx *x, const hnode *img)
{
    static const char *const fig[] = {"figure", NULL};
    hnode *figure = hd_find_parent(img, fig);
    hdn *parent = par(x, x->level), *pic;
    atl cap = {0};
    const hnode *p;
    size_t an;
    const char *alt = attr(img, "alt", &an);
    for (p = img->parent; p; p = p->parent) { /* a link around it: the alt text is the caption */
        size_t hn;
        const char *h;
        if (!hd_is(p, "a")) continue;
        h = attr(p, "href", &hn);
        if (h && hn) {
            atl_add(&cap, alt ? alt : "", alt ? an : 0, 0, link_target(x, h, hn, 0), 0, 0);
            break;
        }
    }
    if (figure && !(figure->flags & CAPTIONED)) {
        const hnode *ct = find_child(figure, "figcaption");
        if (ct) {
            atl_free(&cap);
            extract(x, ct, 0, 1, 0, &cap);
            figure->flags |= CAPTIONED;
        }
    }
    if (!cap.n && alt && an) atl_add(&cap, alt, an, 0, NULL, 0, 0);
    pic = new_item(x, UX_PICTURE, 0, parent, x->layer);
    if (pic) emit_caption_runs(x, &cap, pic);
    if (cap.oom) x->oom = 1;
    atl_free(&cap);
    return pic;
}

static hdn *emit_flat_text(hx *x, const hnode *t)
{
    ux_buf raw, col;
    const char *s;
    size_t n;
    hdn *h = NULL;
    ux_buf_init(&raw);
    ux_buf_init(&col);
    get_text(&raw, t);
    put_collapsed(&col, raw.p ? raw.p : "", raw.n);
    s = col.p ? col.p : "";
    n = col.n;
    strip(&s, &n);
    if (n) {
        ux_buf c;
        ux_buf_init(&c);
        put_clean(&c, s, n);
        if (c.n) h = add_text(x, UX_PARAGRAPH, 0, par(x, x->level), c.p, c.n, raw.p, raw.n, 0, NULL, x->layer);
        ux_buf_free(&c);
    }
    ux_buf_free(&raw);
    ux_buf_free(&col);
    return h;
}

static void walk_range(hx *x, const hnode *element, hnode *first, const hnode *stop, int skip_figcaption, refs *out)
{
    atl buf = {0};
    hnode *node, *nx;
    for (node = first; node && node != stop && !x->oom; node = nx) {
        nx = node->next;
        if (node->type == HN_TAG) {
            const char *name = node->name;
            int fi;
            if (skip_figcaption && !strcmp(name, "figcaption")) {
                flush(x, element, &buf, out);
                continue;
            }
            if (suppressed(node)) {
                if (!strcmp(name, "br")) flush(x, element, &buf, out);
                continue;
            }
            if (has_class(node, "form_region")) { /* docling's field regions are not made */
                flush(x, element, &buf, out);
                if (!strcmp(name, "table")) handle_block(x, node, out);
                else walk(x, node, out);
                continue;
            }
            if (has_class(node, "info-text") && !form_semantic(node)) {
                flush(x, element, &buf, out);
                refs_add(x, out, emit_flat_text(x, node));
                continue;
            }
            if (custom_checkbox(node)) {
                flush(x, element, &buf, out);
                refs_add(x, out, emit_custom_checkbox(x, node));
                continue;
            }
            fi = fmt_index(name);
            if (!strcmp(name, "img")) {
                flush(x, element, &buf, out);
                refs_add(x, out, emit_image(x, node));
            } else if (!strcmp(name, "input")) {
                flush(x, element, &buf, out);
                refs_add(x, out, emit_input(x, node));
            } else if (fi >= 0) {
                if (has_block_desc(node)) {
                    flush(x, element, &buf, out);
                    push_fmt(x, fi);
                    walk(x, node, out);
                    x->nf--;
                } else {
                    push_fmt(x, fi);
                    extract(x, node, 0, 1, 0, &buf);
                    x->nf--;
                }
            } else if (!strcmp(name, "a")) {
                const char *old;
                if (has_block_desc(node)) {
                    flush(x, element, &buf, out);
                    old = use_link(x, node);
                    walk(x, node, out);
                } else {
                    old = use_link(x, node);
                    extract(x, node, 0, 1, 0, &buf);
                }
                x->href = old;
            } else if (in_set(name, BLOCK_TAGS)) {
                flush(x, element, &buf, out);
                handle_block(x, node, out);
            } else if (has_block_desc(node)) {
                flush(x, element, &buf, out);
                walk(x, node, out);
            } else if (buffer_inline(node)) {
                extract(x, node, 0, 1, 0, &buf);
            } else {
                flush(x, element, &buf, out);
                walk(x, node, out);
            }
        } else if (node->type == HN_TEXT) {
            size_t i;
            int empty = 1, nl = 0;
            for (i = 0; i < node->tn; i++) {
                if (node->text[i] == '\n') nl = 1;
                else if (node->text[i] != '\r') empty = 0;
            }
            if (empty) {
                if (nl && (hd_is(node->parent, "td") || hd_is(node->parent, "th"))) flush(x, element, &buf, out);
                continue;
            }
            extract(x, node, 0, 1, 0, &buf);
        }
    }
    flush(x, element, &buf, out);
}

/* ------------------------------------------------------------- headings */

static void handle_heading(hx *x, hnode *t, refs *out)
{
    atl l = {0}, norm = {0};
    at_one one;
    ux_buf c;
    hdn *h;
    int lv = t->name[1] - '0';
    const hnode *k;
    x->layer = UX_LAYER_BODY;
    extract(x, t, 0, 1, 0, &l);
    atl_normalize(&l, &norm);
    atl_single(&norm, &one);
    ux_buf_init(&c);
    put_clean(&c, one.text.p ? one.text.p : "", one.text.n);
    if (lv == 1) {
        size_t i;
        for (i = 0; i < x->npar; i++) x->par[i] = NULL;
        x->level = 0;
        h = add_text(x, UX_HEADING, 1, NULL, c.p ? c.p : "", c.n, NULL, 0, one.fmt, one.href, x->layer);
        set_par(x, 1, h);
        refs_add(x, out, h);
    } else {
        int L = lv - 1, i;
        if (L > x->level) {
            for (i = x->level; i < L; i++) {
                char nm[32];
                snprintf(nm, sizeof nm, "header-%d", i + 1);
                set_par(x, i + 1, add_group(x, UX_GROUP_SECTION, nm, par(x, i), x->layer));
            }
            x->level = L;
        } else if (L < x->level) {
            size_t k2;
            for (k2 = (size_t)L + 2; k2 < x->npar; k2++) x->par[k2] = NULL;
            x->level = L;
        }
        h = add_text(x, UX_HEADING, x->level + 1, par(x, x->level), c.p ? c.p : "", c.n,
                     one.text.p ? one.text.p : "", one.text.n, one.fmt, one.href, x->layer);
        set_par(x, x->level + 1, h);
        refs_add(x, out, h);
    }
    x->level++;
    for (k = hd_walk(t, t); k; k = hd_walk(t, k))
        if (hd_is(k, "img")) refs_add(x, out, emit_image(x, k));
    if (l.oom || norm.oom || c.oom || one.text.oom) x->oom = 1;
    atl_free(&l);
    atl_free(&norm);
    ux_buf_free(&c);
    ux_buf_free(&one.text);
}

/* ---------------------------------------------------------------- lists */

static long ol_start(const char *v, size_t n)
{
    size_t i = 0, s;
    unsigned long long val = 0;
    while (i < n && (v[i] == ' ' || v[i] == '\t' || v[i] == '\n' || v[i] == '\f' || v[i] == '\r')) i++;
    if (i < n && v[i] == '+') i++;
    s = i;
    while (i < n && v[i] >= '0' && v[i] <= '9') i++;
    if (i == s) return -1;
    while (s < i - 1 && v[s] == '0') s++;
    if (i - s > 10) return -1;
    for (; s < i; s++) val = val * 10 + (unsigned)(v[s] - '0');
    return val <= 2147483647ULL ? (long)val : -1;
}

/* _inline_css_property: the value of the first declaration of prop, stripped */
static int css_prop(const hnode *t, const char *prop, const char **vp, size_t *vn)
{
    size_t n, i = 0, pl = strlen(prop);
    const char *s = attr(t, "style", &n);
    if (!s) return 0;
    while (i <= n) {
        size_t e = i, c;
        const char *k, *v;
        size_t kn, vl;
        while (e < n && s[e] != ';') e++;
        for (c = i; c < e && s[c] != ':'; c++) {}
        if (c < e) {
            k = s + i;
            kn = c - i;
            strip(&k, &kn);
            if (kn == pl && !strncasecmp(k, prop, pl)) {
                v = s + c + 1;
                vl = e - c - 1;
                strip(&v, &vl);
                *vp = v;
                *vn = vl;
                return 1;
            }
        }
        i = e + 1;
    }
    return 0;
}

/* _get_list_style_marker: a quoted list-style-type */
static void style_marker(const hnode *li, ux_buf *o)
{
    const char *v;
    size_t n;
    if (!css_prop(li, "list-style-type", &v, &n)) return;
    if (n >= 2 && (v[0] == '\'' || v[0] == '"') && v[n - 1] == v[0]) {
        const char *m = v + 1;
        size_t mn = n - 2;
        strip(&m, &mn);
        ux_buf_put(o, m, mn);
    }
}

static int text_outside_sublists(const hnode *t)
{
    const hnode *k;
    for (k = t->first; k; k = k->next) {
        if (k->type == HN_TAG) {
            if (in_set(k->name, LIST_TAGS)) continue;
            if (text_outside_sublists(k)) return 1;
        } else if (!blank(k->text ? k->text : "", k->tn)) {
            return 1;
        }
    }
    return 0;
}

static int invisible_wrapper(const hnode *ul)
{
    const hnode *k;
    int found = 0;
    for (k = ul->first; k; k = k->next) {
        const char *v;
        size_t n;
        if (!hd_is(k, "li")) continue;
        found = 1;
        if (!css_prop(k, "list-style-type", &v, &n) || n != 4 || strncasecmp(v, "none", 4)) return 0;
        if (text_outside_sublists(k)) return 0;
    }
    return found;
}

static hdn *add_list_item(hx *x, hdn *parent, int ordered, const char *marker, size_t mn, const char *t, size_t n,
                          const char *orig, size_t on, unsigned fmt, const char *href)
{
    hdn *h = add_text(x, UX_LIST_ITEM, 0, parent, t, n, orig, on, fmt, href, x->layer);
    if (h) {
        h->b->ordered = ordered;
        h->b->marker = ux_doc_str(x->d, marker, mn);
        if (!h->b->marker.p) x->oom = 1;
    }
    return h;
}

/* _add_list_item_with_content */
static hdn *add_li_content(hx *x, const hnode *t, hdn *parent, int ordered, const char *marker, size_t mn, int bold)
{
    atl parts = {0}, simp = {0}, m = {0};
    ux_buf all, r;
    const char *s;
    size_t n, i;
    hdn *li = NULL;
    unsigned extra = bold ? (UX_F_BOLD | UX_F_FMT) : 0;
    extract(x, t, 1, 1, 0, &parts);
    atl_simplify(&parts, &simp);
    atl_normalize(&simp, &m);
    ux_buf_init(&all);
    ux_buf_init(&r);
    for (i = 0; i < m.n; i++) ux_buf_put(&all, m.v[i].t, m.v[i].n);
    put_resolved(&r, all.p ? all.p : "", all.n);
    s = r.p ? r.p : "";
    n = r.n;
    strip(&s, &n);
    if (!n) goto done;
    if (m.n > 1 || m.v[0].formula) {
        hdn *g;
        ux_buf *tp;
        size_t first = (size_t)-1, last = 0;
        li = add_list_item(x, parent, ordered, marker, mn, "", 0, NULL, 0, 0, NULL);
        set_par(x, x->level + 1, li);
        x->level++;
        g = open_inline(x, m.n, 0);
        tp = (ux_buf *)calloc(m.n, sizeof *tp);
        if (!tp) {
            x->oom = 1;
        } else {
            for (i = 0; i < m.n; i++) {
                ux_buf_init(&tp[i]);
                put_resolved(&tp[i], m.v[i].t, m.v[i].n);
                if (!blank(tp[i].p ? tp[i].p : "", tp[i].n)) {
                    if (first == (size_t)-1) first = i;
                    last = i;
                }
            }
            for (i = 0; first != (size_t)-1 && i < m.n && !x->oom; i++) {
                const char *p = tp[i].p ? tp[i].p : "";
                size_t pn = tp[i].n;
                const at_t *a = &m.v[i];
                if (i == first) lstrip(&p, &pn);
                if (i == last) rstrip(p, &pn);
                if (!pn || i < first || i > last) continue;
                add_clean(x, run_kind(a), 0, par(x, x->level), p, pn, p, pn, a->fmt | extra, a->href);
            }
            for (i = 0; i < m.n; i++) ux_buf_free(&tp[i]);
            free(tp);
        }
        close_inline(x, g);
        set_par(x, x->level, NULL);
        x->level--;
    } else {
        const at_t *a = &m.v[0];
        ux_buf col, res, c;
        const char *p;
        size_t pn;
        ux_buf_init(&col);
        ux_buf_init(&res);
        ux_buf_init(&c);
        put_collapsed(&col, a->t, a->n);
        put_resolved(&res, col.p ? col.p : "", col.n);
        p = res.p ? res.p : "";
        pn = res.n;
        strip(&p, &pn);
        put_clean(&c, p, pn);
        li = add_list_item(x, parent, ordered, marker, mn, c.p ? c.p : "", c.n, p, pn, a->fmt | extra, a->href);
        ux_buf_free(&col);
        ux_buf_free(&res);
        ux_buf_free(&c);
    }
done:
    if (parts.oom || simp.oom || m.oom || all.oom || r.oom) x->oom = 1;
    atl_free(&parts);
    atl_free(&simp);
    atl_free(&m);
    ux_buf_free(&all);
    ux_buf_free(&r);
    return li;
}

static int li_open(hx *x, hdn *item)
{
    if (!item) return 0;
    set_par(x, x->level + 1, item);
    x->level++;
    return 1;
}

static void li_close(hx *x, int opened)
{
    if (!opened) return;
    set_par(x, x->level + 1, NULL); /* as docling: the item stays a parent */
    x->level--;
}

/* _process_nested_element */
static void nested_content(hx *x, hnode *e, const hnode *li)
{
    hnode *k, *nx;
    if (e->type != HN_TAG || x->oom) return;
    if (!strcmp(e->name, "img")) {
        emit_image(x, e);
    } else if (in_set(e->name, LIST_TAGS)) {
        if (!list_ancestor(e, li)) {
            block_quiet(x, e);
            set_par(x, x->level + 1, NULL);
        }
    } else if (!strcmp(e->name, "table")) {
        block_quiet(x, e);
        set_par(x, x->level + 1, NULL);
    } else {
        for (k = e->first; k; k = nx) {
            nx = k->next;
            nested_content(x, k, li);
        }
    }
}

static void li_nested(hx *x, hnode *li)
{
    hnode *k, *nx;
    for (k = li->first; k; k = nx) {
        nx = k->next;
        nested_content(x, k, li);
    }
}

static int open_list(hx *x, const char *name, hdn **group, refs *out)
{
    *group = add_group(x, UX_GROUP_LIST, name, par(x, x->level), x->layer);
    refs_add(x, out, *group);
    set_par(x, x->level + 1, *group);
    x->level++;
    return 1;
}

typedef struct {
    hnode **v;
    size_t  n, cap;
} hlist;

static void hl_add(hx *x, hlist *l, hnode *t)
{
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 16;
        hnode **nv = (hnode **)realloc(l->v, nc * sizeof *nv);
        if (!nv) { x->oom = 1; return; }
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n++] = t;
}

/* the tags named one of names under t, in document order */
static void find_all(hx *x, const hnode *t, const char *const *names, hlist *l)
{
    const hnode *k;
    for (k = hd_walk(t, t); k; k = hd_walk(t, k))
        if (tag_in(k, names)) hl_add(x, l, (hnode *)k);
}

/* _description_list_children: dt and dd, through div */
static void dl_children(hx *x, hnode *dl, hlist *l)
{
    hnode *k;
    for (k = dl->first; k; k = k->next) {
        if (hd_is(k, "div")) dl_children(x, k, l);
        else if (hd_is(k, "dt") || hd_is(k, "dd")) hl_add(x, l, k);
    }
}

static hnode *nearest_li(const hnode *t)
{
    static const char *const li[] = {"li", NULL};
    return hd_find_parent(t, li);
}

static void handle_dl(hx *x, hnode *t, hdn *group)
{
    hlist kids = {0};
    hdn *dt = NULL, *dd_group = NULL;
    size_t i;
    dl_children(x, t, &kids);
    for (i = 0; i < kids.n && !x->oom; i++) {
        hnode *c = kids.v[i];
        if (!strcmp(c->name, "dt")) {
            hnode *k;
            int o;
            dd_group = NULL;
            dt = add_li_content(x, c, group, 0, "", 0, 1);
            if (dt) set_par(x, x->level + 1, dt);
            o = li_open(x, dt);
            for (k = c->first; k; k = k->next)
                if (hd_is(k, "dl")) {
                    refs r = {0};
                    handle_list(x, k, &r);
                    free(r.v);
                }
            li_close(x, o);
        } else {
            int o;
            if (find_child(c, "dl") && dt) {
                dd_group = NULL;
                o = li_open(x, dt);
                li_nested(x, c);
                li_close(x, o);
            } else {
                hdn *ddp, *item;
                if (!dd_group && dt) dd_group = add_group(x, UX_GROUP_LIST, "descriptions", dt, x->layer);
                ddp = dd_group ? dd_group : group;
                item = add_li_content(x, c, ddp, 0, "", 0, 0);
                o = li_open(x, item ? item : ddp);
                li_nested(x, c);
                li_close(x, o);
            }
        }
    }
    free(kids.v);
}

static void handle_list(hx *x, hnode *t, refs *out)
{
    int ordered = !strcmp(t->name, "ol"), desc = !strcmp(t->name, "dl"), open = 0;
    long start = -1, counter = 0;
    char name[64];
    hnode *first_li = NULL, *li, *nx;
    hdn *group = NULL, *prev = NULL;
    if (desc) {
        snprintf(name, sizeof name, "description list");
    } else if (ordered) {
        size_t n;
        const char *v = attr(t, "start", &n);
        if (v) start = ol_start(v, n);
        if (start >= 0) snprintf(name, sizeof name, "ordered list start %ld", start);
        else snprintf(name, sizeof name, "ordered list");
    } else {
        snprintf(name, sizeof name, "list");
    }
    if (!desc) {
        for (first_li = t->first; first_li && !hd_is(first_li, "li"); first_li = first_li->next) {}
        walk_range(x, t, t->first, first_li, 0, out);
    }
    if (!ordered && !desc && invisible_wrapper(t)) {
        hnode *k, *s;
        for (k = t->first; k; k = k->next) {
            if (!hd_is(k, "li")) continue;
            for (s = k->first; s; s = s->next)
                if (tag_in(s, LIST_TAGS)) block_quiet(x, s);
        }
        return;
    }
    open = open_list(x, name, &group, out);
    if (desc) {
        handle_dl(x, t, group);
        set_par(x, x->level + 1, NULL);
        x->level--;
        return;
    }
    for (li = first_li; li && !x->oom; li = nx) {
        ux_buf marker;
        hlist inputs = {0}, customs = {0};
        hdn *item = NULL;
        int task = 0;
        const hnode *k;
        nx = li->next;
        if (li->type == HN_PRE) continue;
        if (li->type == HN_TEXT && blank(li->text, li->tn)) continue;
        if (!hd_is(li, "li")) {
            if ((hd_is(li, "ul") || hd_is(li, "ol")) && prev) {
                refs r = {0};
                int o = li_open(x, prev);
                walk_range(x, t, li, li->next, 0, &r);
                li_close(x, o);
                free(r.v);
            } else {
                hdn *pp;
                size_t n0;
                if (open) {
                    set_par(x, x->level + 1, NULL);
                    x->level--;
                }
                pp = par(x, x->level) ? par(x, x->level) : &x->body;
                n0 = pp->nk;
                walk_range(x, t, li, li->next, 0, out);
                if (open && pp->nk == n0) {
                    set_par(x, x->level + 1, group);
                    x->level++;
                } else {
                    open = 0;
                    group = NULL;
                    prev = NULL;
                }
            }
            continue;
        }
        if (!open) {
            char nm[64];
            if (ordered && start < 0) start = 1;
            if (ordered) snprintf(nm, sizeof nm, "ordered list start %ld", start + counter);
            else snprintf(nm, sizeof nm, "%s", name);
            open = open_list(x, nm, &group, out);
        }
        ux_buf_init(&marker);
        style_marker(li, &marker);
        if (!marker.n && ordered && start >= 0) ux_buf_printf(&marker, "%ld.", start + counter);
        for (k = hd_walk(li, li); k; k = hd_walk(li, k)) {
            if (k->type != HN_TAG) continue;
            if (!strcmp(k->name, "input") && nearest_li(k) == li) hl_add(x, &inputs, (hnode *)k);
            if (custom_checkbox(k) && nearest_li(k) == li) hl_add(x, &customs, (hnode *)k);
        }
        if (inputs.n && !customs.n) { /* _is_task_list_item */
            size_t i;
            task = 1;
            for (i = 0; i < inputs.n; i++)
                if (!input_checkbox(inputs.v[i])) task = 0;
            if (task && hd_find(li, BLOCK_TAGS)) task = 0;
        }
        if (!task) {
            item = add_li_content(x, li, group, ordered, marker.p ? marker.p : "", marker.n, 0);
            if (!item) {
                static const char *const ti[] = {"table", "img", NULL};
                for (k = hd_walk(li, li); k; k = hd_walk(li, k))
                    if (tag_in(k, ti) && !list_ancestor(k, li)) {
                        item = add_list_item(x, group, ordered, marker.p ? marker.p : "", marker.n, "", 0, NULL, 0, 0, NULL);
                        break;
                    }
            }
        }
        if (item) {
            counter++;
            prev = item;
        }
        if (item || inputs.n || customs.n) {
            size_t i;
            if (task) {
                for (i = 0; i < inputs.n; i++) emit_input(x, inputs.v[i]);
            } else {
                int o = li_open(x, item);
                for (i = 0; i < inputs.n; i++) emit_input(x, inputs.v[i]);
                for (i = 0; i < customs.n; i++) emit_custom_checkbox(x, customs.v[i]);
                li_nested(x, li);
                li_close(x, o);
            }
        } else {
            hlist subs = {0};
            size_t i;
            find_all(x, li, LIST_TAGS, &subs);
            for (i = 0; i < subs.n; i++)
                if (!list_ancestor(subs.v[i], li)) block_quiet(x, subs.v[i]);
            free(subs.v);
        }
        free(inputs.v);
        free(customs.v);
        ux_buf_free(&marker);
    }
    if (open) {
        set_par(x, x->level + 1, NULL);
        x->level--;
    }
}

/* --------------------------------------------------------------- tables */

static int class_ci(const hnode *t, const char *cls)
{
    size_t n, i = 0, l = strlen(cls);
    const char *v = attr(t, "class", &n);
    if (!v) return 0;
    while (i < n) {
        size_t s;
        while (i < n && isspace((unsigned char)v[i])) i++;
        s = i;
        while (i < n && !isspace((unsigned char)v[i])) i++;
        if (i - s == l && !strncasecmp(v + s, cls, l)) return 1;
    }
    return 0;
}

/* _get_cell_spans */
static size_t span_num(const hnode *cell, const char *name, size_t limit)
{
    size_t n, i = 0, s;
    const char *v = attr(cell, name, &n);
    unsigned long long val = 0;
    if (!v || !n || !(v[0] >= '0' && v[0] <= '9')) return 1;
    while (i < n && v[i] >= '0' && v[i] <= '9') i++;
    s = 0;
    while (s < i && v[s] == '0') s++;
    if (i - s > 5) val = 65534;
    else
        for (; s < i; s++) val = val * 10 + (unsigned)(v[s] - '0');
    if (val < 1) val = 1;
    return val > limit ? limit : (size_t)val;
}

static void cell_spans(const hnode *cell, size_t *cs, size_t *rs)
{
    *cs = span_num(cell, "colspan", 1000);
    *rs = span_num(cell, "rowspan", 65534);
}

/* _unwrap_table_sections: tfoot last, then thead/tbody/tfoot unwrapped */
static void unwrap_sections(hx *x, hnode *t)
{
    hlist l = {0};
    hnode *k;
    size_t i;
    for (k = t->first; k; k = k->next)
        if (hd_is(k, "tfoot")) hl_add(x, &l, k);
    for (i = 0; i < l.n; i++) hd_append(t, l.v[i]);
    l.n = 0;
    for (k = t->first; k; k = k->next)
        if (tag_in(k, TABLE_SECTIONS)) hl_add(x, &l, k);
    for (i = 0; i < l.n; i++) hd_unwrap(l.v[i]);
    free(l.v);
}

static int is_cell(const hnode *k) { return hd_is(k, "td") || hd_is(k, "th"); }

/* get_html_table_row_col with docling's table_width */
static void table_size(hx *x, hnode *t, size_t *rows, size_t *cols)
{
    hnode *row, *c;
    size_t declared = 0, nrows = 0, ri;
    long last_start = -1;
    size_t *cov;
    *rows = *cols = 0;
    unwrap_sections(x, t);
    for (row = t->first; row; row = row->next) { /* declared_table_width */
        size_t col = 0;
        int header = 1;
        if (!hd_is(row, "tr")) continue;
        for (c = row->first; c; c = c->next) {
            size_t cs, rs;
            if (!is_cell(c)) continue;
            cell_spans(c, &cs, &rs);
            if ((long)col > last_start) last_start = (long)col;
            col += cs;
            if (hd_is(c, "td") || rs == 1) header = 0;
        }
        if (col > declared) declared = col;
        if (!header) nrows++;
    }
    if ((long)declared > last_start + 1) declared = (size_t)(last_start + 1);
    cov = (size_t *)calloc(declared + 1, sizeof *cov);
    if (!cov) { x->oom = 1; return; }
    last_start = -1;
    for (row = t->first, ri = 0; row; row = row->next) {
        size_t col = 0;
        if (!hd_is(row, "tr")) continue;
        for (c = row->first; c; c = c->next) {
            size_t cs, rs, k, e;
            if (!is_cell(c)) continue;
            cell_spans(c, &cs, &rs);
            while (col < declared && cov[col] > ri) col++;
            if ((long)col > last_start) last_start = (long)col;
            e = col + cs < declared ? col + cs : declared;
            for (k = col; k < e; k++)
                if (cov[k] < ri + rs) cov[k] = ri + rs;
            col += cs;
        }
        ri++;
    }
    free(cov);
    *rows = nrows;
    *cols = (size_t)(last_start + 1) > declared ? (size_t)(last_start + 1) : declared;
}

/* the text docling keeps for a table cell */
static void cell_text(ux_buf *o, const hnode *cell)
{
    ux_buf raw;
    const char *s;
    size_t n;
    ux_buf_init(&raw);
    get_text(&raw, cell);
    s = raw.p ? raw.p : "";
    n = raw.n;
    strip(&s, &n);
    put_clean(o, s, n);
    ux_buf_free(&raw);
}

/* _is_rich_table_cell */
static int rich_cell(hx *x, const hnode *cell)
{
    const hnode *k;
    int any = 0, input = 0, image = 0, custom = 0, br = 0, direct = 0, r = 1;
    for (k = hd_walk(cell, cell); k; k = hd_walk(cell, k)) {
        if (k->type != HN_TAG) continue;
        any = 1;
        if (!strcmp(k->name, "input")) input = 1;
        if (!strcmp(k->name, "img")) image = 1;
        if (!strcmp(k->name, "br")) br = 1;
        if (custom_checkbox(k)) custom = 1;
        if (form_semantic(k)) return 1;
    }
    for (k = cell->first; k; k = k->next)
        if (hd_is(k, "p") || hd_is(k, "div") || hd_is(k, "li")) direct++;
    if (br || direct > 1) return 1;
    if (!any) {
        int strings = 0;
        for (k = cell->first; k; k = k->next)
            if (k->type == HN_TEXT || k->type == HN_PRE) strings++;
        return strings > 1;
    }
    {
        atl l = {0}, norm = {0};
        extract(x, cell, 0, 1, 0, &l);
        atl_normalize(&l, &norm);
        if (norm.n == 1) {
            const at_t *a = &norm.v[0];
            r = a->fmt || a->href || a->code || a->formula || input || image || custom;
        }
        atl_free(&l);
        atl_free(&norm);
    }
    return r;
}

/* inline-formula elements holding "$$...$$" become that text */
static void inline_formulas(hx *x, hnode *cell)
{
    static const char *const f[] = {"inline-formula", NULL};
    hlist l = {0};
    size_t i;
    find_all(x, cell, f, &l);
    for (i = 0; i < l.n; i++) {
        ux_buf t;
        const hnode *k;
        size_t a, b, cnt = 0;
        ux_buf_init(&t);
        for (k = hd_walk(l.v[i], l.v[i]); k; k = hd_walk(l.v[i], k))
            if (k->type == HN_TEXT) ux_buf_put(&t, k->text, k->tn);
        for (a = 0; t.p && a + 1 < t.n; a++)
            if (t.p[a] == '$' && t.p[a + 1] == '$') { cnt++; a++; }
        if (cnt == 2) {
            hnode *s;
            for (a = 0; t.p[a] != '$' || t.p[a + 1] != '$'; a++) {}
            for (b = a + 2; t.p[b] != '$' || t.p[b + 1] != '$'; b++) {}
            ux_buf_reset(&t);
            {
                ux_buf m;
                ux_buf_init(&m);
                for (k = hd_walk(l.v[i], l.v[i]); k; k = hd_walk(l.v[i], k))
                    if (k->type == HN_TEXT) ux_buf_put(&m, k->text, k->tn);
                ux_buf_puts(&t, "$$");
                ux_buf_put(&t, m.p + a + 2, b - a - 2);
                ux_buf_puts(&t, "$$");
                ux_buf_free(&m);
            }
            s = hd_new_text(&x->dom, t.p, t.n);
            if (s) hd_replace(l.v[i], s);
        }
        ux_buf_free(&t);
    }
    free(l.v);
}

static int under(const ux_block *b, const ux_block *g)
{
    const ux_block *p;
    for (p = b->parent; p; p = p->parent)
        if (p == g) return 1;
    return 0;
}

/* group_cell_elements: the items made for the cell move into a group, the
 * chain of their blocks; the others stay where they were made */
static ux_block *cell_chain(hx *x, ux_block *mark, refs *provs)
{
    ux_block *gb = ux_doc_new_block(x->d, UX_GROUP), *cut, *b, *nb, *keep = NULL, *kt = NULL;
    hdn grp;
    size_t i;
    if (!gb) { x->oom = 1; return NULL; }
    memset(&grp, 0, sizeof grp);
    grp.b = gb;
    for (i = 0; i < provs->n; i++) {
        hdn *h = provs->v[i];
        if (h->parent) kid_remove(h->parent, h);
        kid_add(x, &grp, h);
        h->b->parent = gb;
    }
    cut = ux_doc_cut(x->d, mark);
    for (b = cut; b; b = b->next) b->ordered |= under(b, gb) ? 0x100 : 0;
    for (b = cut; b; b = nb) {
        nb = b->next;
        b->next = NULL;
        if (b->ordered & 0x100) {
            b->ordered &= ~0x100;
            if (kt) kt->next = b;
            else keep = b;
            kt = b;
        } else {
            ux_doc_push(x->d, b);
        }
    }
    for (i = 0; i < grp.nk; i++) grp.kids[i]->b->parent = NULL;
    return keep;
}

static void parse_table(hx *x, hnode *t, ux_block *tb, size_t rows, size_t cols)
{
    hnode *row, *c, *nr;
    size_t start_row_span = 0;
    long row_idx = -1;
    if (rows && cols) {
        size_t i, slots;
        if (cols > ((size_t)-1) / rows / 64 || !ux_doc_table_alloc(tb, x->d, rows, cols)) { x->oom = 1; return; }
        slots = rows * cols;
        tb->cell_flags = (unsigned char *)ux_arena_alloc(&x->d->arena, slots);
        tb->absent = (unsigned char *)ux_arena_alloc(&x->d->arena, slots);
        if (!tb->cell_flags || !tb->absent) { x->oom = 1; return; }
        for (i = 0; i < slots; i++) tb->absent[i] = 1;
    }
    for (row = t->first; row && !x->oom; row = nr) {
        int col_header = 1, row_header = 1, section;
        size_t col_idx = 0;
        nr = row->next;
        if (!hd_is(row, "tr")) continue;
        section = class_ci(row, "row_section");
        for (c = row->first; c; c = c->next) {
            size_t cs, rs;
            if (!is_cell(c)) continue;
            cell_spans(c, &cs, &rs);
            if (hd_is(c, "td")) col_header = row_header = 0;
            else if (rs == 1) row_header = 0;
        }
        if (!row_header) {
            row_idx++;
            start_row_span = 0;
        } else {
            start_row_span++;
        }
        for (c = row->first; c && !x->oom; c = c->next) {
            ux_block *chain = NULL;
            ux_buf text;
            size_t cs, rs, r0, r, k;
            int is_col, is_row, rich;
            char name[96];
            if (!is_cell(c)) continue;
            inline_formulas(x, c);
            rich = rich_cell(x, c);
            if (rich) {
                ux_block *mark = x->d->tail;
                hdn **saved = NULL;
                size_t nsaved = x->npar;
                int level = x->level;
                refs provs = {0};
                if (nsaved) {
                    saved = (hdn **)malloc(nsaved * sizeof *saved);
                    if (!saved) { x->oom = 1; break; }
                    memcpy(saved, x->par, nsaved * sizeof *saved);
                }
                walk(x, c, &provs);
                for (k = 0; k < x->npar; k++) x->par[k] = k < nsaved ? saved[k] : NULL;
                x->level = level;
                free(saved);
                snprintf(name, sizeof name, "rich_cell_group_%d_%zu_%zu", x->ntables, col_idx,
                         (size_t)((long)start_row_span + row_idx));
                if (provs.n) chain = cell_chain(x, mark, &provs);
                else rich = 0;
                free(provs.v);
            }
            ux_buf_init(&text);
            cell_text(&text, c);
            cell_spans(c, &cs, &rs);
            if (row_header) rs--;
            r0 = (size_t)((long)start_row_span + row_idx);
            while (col_idx < cols && r0 < rows && !tb->absent[r0 * cols + col_idx]) col_idx++;
            if (rs > (rows > r0 ? rows - r0 : 1)) rs = rows > r0 ? rows - r0 : 1;
            if (cs > (cols > col_idx ? cols - col_idx : 1)) cs = cols > col_idx ? cols - col_idx : 1;
            if (hd_is(c, "th") && attr_in(c, "scope", (const char *const[]){"col", "colgroup", NULL})) {
                is_col = 1;
                is_row = 0;
            } else if (hd_is(c, "th") && attr_in(c, "scope", (const char *const[]){"row", "rowgroup", NULL})) {
                is_col = 0;
                is_row = 1;
            } else {
                is_col = col_header && !row_header;
                is_row = row_header || (!col_header && hd_is(c, "th"));
            }
            if (r0 < rows && col_idx < cols && rs && cs) {
                ux_str s = ux_doc_str(x->d, text.p ? text.p : "", text.n);
                unsigned char fl = (unsigned char)((is_col ? UX_CELL_COL_HEADER : 0) | (is_row ? UX_CELL_ROW_HEADER : 0) |
                                                   (section || class_ci(c, "row_section") ? UX_CELL_ROW_SECTION : 0));
                if (!s.p) x->oom = 1;
                if (rich && chain && !tb->rich && !ux_doc_table_rich(tb, x->d)) x->oom = 1;
                if (rich && chain && !tb->rich_names) {
                    tb->rich_names = (ux_str *)ux_arena_alloc(&x->d->arena, rows * cols * sizeof(ux_str));
                    if (!tb->rich_names) x->oom = 1;
                }
                for (r = r0; r < r0 + rs && !x->oom; r++)
                    for (k = col_idx; k < col_idx + cs; k++) {
                        size_t at = r * cols + k;
                        tb->cells[at] = s;
                        tb->cell_flags[at] = fl;
                        tb->absent[at] = 0;
                        if (tb->rich) tb->rich[at] = rich ? chain : NULL;
                        if (tb->rich_names) {
                            if (rich && chain) tb->rich_names[at] = ux_doc_str(x->d, name, strlen(name));
                            else tb->rich_names[at].p = NULL;
                        }
                    }
                if (!(rich && chain) && (rs > 1 || cs > 1)) {
                    ux_range *nm = (ux_range *)ux_arena_realloc(&x->d->arena, tb->merges, tb->n_merges * sizeof *nm,
                                                                (tb->n_merges + 1) * sizeof *nm);
                    if (!nm) x->oom = 1;
                    else {
                        nm[tb->n_merges].r0 = r0;
                        nm[tb->n_merges].c0 = col_idx;
                        nm[tb->n_merges].r1 = r0 + rs - 1;
                        nm[tb->n_merges].c1 = col_idx + cs - 1;
                        tb->merges = nm;
                        tb->n_merges++;
                    }
                }
            }
            if (text.oom) x->oom = 1;
            ux_buf_free(&text);
        }
    }
}

static void handle_table(hx *x, hnode *t, refs *out)
{
    size_t rows, cols;
    hnode *cap;
    hdn *ci = NULL, *tb;
    table_size(x, t, &rows, &cols);
    if ((cap = find_child(t, "caption")) != NULL) ci = emit_caption(x, cap);
    tb = new_item(x, UX_TABLE, 0, par(x, x->level), x->layer);
    if (!tb) return;
    x->ntables++;
    if (ci) tb->b->caption = ci->b;
    refs_add(x, out, tb);
    parse_table(x, t, tb->b, rows, cols);
}

/* ---------------------------------------------------------- code blocks */

/* docling's normalize_code_language: a label, or NULL */
static const char *norm_lang(const char *s, size_t n)
{
    char low[40];
    size_t k;
    strip(&s, &n);
    if (!n || n >= sizeof low) return NULL;
    for (k = 0; k < n; k++) low[k] = (char)tolower((unsigned char)s[k]);
    low[n] = '\0';
    if (!strncmp(low, "language-", 9)) return ux_code_language(low + 9, n - 9);
    if (!strncmp(low, "lang-", 5)) return ux_code_language(low + 5, n - 5);
    return ux_code_language(low, n);
}

static int str_cmp(const void *a, const void *b)
{
    const ux_str *x = (const ux_str *)a, *y = (const ux_str *)b;
    size_t n = x->n < y->n ? x->n : y->n;
    int c = memcmp(x->p, y->p, n);
    return c ? c : (x->n < y->n ? -1 : x->n > y->n);
}

/* _code_language_hint: the classes of the pre and its code elements */
static const char *lang_hint(hx *x, const hnode *pre)
{
    ux_str tok[256];
    size_t nt = 0, i, j;
    const hnode *k = pre;
    const char *r = NULL;
    (void)x;
    for (; k; k = k == pre ? hd_walk(pre, pre) : hd_walk(pre, k)) {
        size_t n, a = 0;
        const char *v;
        if (k != pre && !hd_is(k, "code")) continue;
        v = attr(k, "class", &n);
        while (v && a < n && nt < 256) {
            size_t s;
            while (a < n && isspace((unsigned char)v[a])) a++;
            s = a;
            while (a < n && !isspace((unsigned char)v[a])) a++;
            if (a > s) {
                for (j = 0; j < nt; j++)
                    if (tok[j].n == a - s && !memcmp(tok[j].p, v + s, a - s)) break;
                if (j == nt) {
                    tok[nt].p = v + s;
                    tok[nt].n = a - s;
                    nt++;
                }
            }
        }
    }
    qsort(tok, nt, sizeof *tok, str_cmp);
    for (j = 0; j < 2 && !r; j++) /* the prefixed tokens first */
        for (i = 0; i < nt && !r; i++) {
            int pre_ = tok[i].n >= 5 && (!strncasecmp(tok[i].p, "lang-", 5) ||
                                         (tok[i].n >= 9 && !strncasecmp(tok[i].p, "language-", 9)));
            if ((j == 0) != pre_) continue;
            r = norm_lang(tok[i].p, tok[i].n);
        }
    return r;
}

static void handle_pre(hx *x, hnode *t, refs *out)
{
    atl l = {0}, s = {0};
    size_t i;
    hdn *g;
    const char *hint;
    extract(x, t, 0, 1, 1, &l);
    for (i = 0; i < l.n; i++) l.v[i].code = 0;
    atl_simplify(&l, &s);
    if (s.n) {
        at_t *h = &s.v[0], *e;
        size_t k = 0;
        while (k < h->n && h->t[k] == '\n') k++;
        memmove(h->t, h->t + k, h->n - k + 1);
        h->n -= k;
        e = &s.v[s.n - 1];
        rstrip(e->t, &e->n);
        e->t[e->n] = '\0';
    }
    hint = lang_hint(x, t);
    g = open_inline(x, s.n, 0);
    for (i = 0; i < s.n && !x->oom; i++) {
        const at_t *a = &s.v[i];
        ux_buf orig;
        size_t k;
        ux_buf_init(&orig);
        for (k = 0; k < a->n;) {
            if (k + SENT_N <= a->n && !memcmp(a->t + k, SENT, SENT_N)) {
                ux_buf_putc(&orig, '\n');
                k += SENT_N;
            } else {
                ux_buf_putc(&orig, a->t[k++]);
            }
        }
        if (orig.n) {
            if (has_sent(a->t, a->n) && blank(orig.p, orig.n)) {
                if (i > 0 && i + 1 < s.n) add_text(x, UX_PARAGRAPH, 0, par(x, x->level), "\n", 1, NULL, 0, 0, NULL, x->layer);
            } else {
                hdn *h = add_clean(x, UX_CODE, 0, par(x, x->level), orig.p, orig.n, orig.p, orig.n, a->fmt, a->href);
                if (h) {
                    const char *lang = hint ? hint : ux_detect_code_language(h->b->text.p, h->b->text.n);
                    if (lang) h->b->lang = ux_doc_str(x->d, lang, strlen(lang));
                    if (!g) refs_add(x, out, h);
                }
            }
        }
        if (orig.oom) x->oom = 1;
        ux_buf_free(&orig);
    }
    if (g) {
        close_inline(x, g);
        refs_add(x, out, g);
    }
    if (l.oom || s.oom) x->oom = 1;
    atl_free(&l);
    atl_free(&s);
}

/* ---------------------------------------------------------------- blocks */

/* _use_footer / _use_details: a section group (the parent above stays set, as in docling) */
static hdn *open_section(hx *x, const char *name)
{
    hdn *g = add_group(x, UX_GROUP_SECTION, name, par(x, x->level), x->layer);
    set_par(x, x->level + 1, g);
    x->level++;
    return g;
}

static void close_section(hx *x)
{
    set_par(x, x->level + 1, NULL);
    x->level--;
}

static void handle_block(hx *x, hnode *t, refs *out)
{
    const char *name = t->name;
    if (x->oom) return;
    if (!strcmp(name, "figure")) {
        refs r = {0};
        size_t i;
        int image = 0;
        walk_range(x, t, t->first, NULL, 1, &r);
        for (i = 0; i < r.n; i++)
            if (r.v[i]->b->kind == UX_PICTURE) image = 1;
        if (!image && !(t->flags & CAPTIONED)) {
            hnode *cap = find_child(t, "figcaption");
            if (cap) {
                hdn *ci = emit_caption(x, cap);
                if (ci && r.n && r.v[0]->b->kind == UX_TABLE && !r.v[0]->b->caption) r.v[0]->b->caption = ci->b;
            }
        }
        refs_cat(x, out, &r);
    } else if (in_set(name, HEADINGS)) {
        handle_heading(x, t, out);
    } else if (in_set(name, LIST_TAGS)) {
        handle_list(x, t, out);
    } else if (!strcmp(name, "p") || !strcmp(name, "address") || !strcmp(name, "summary")) {
        atl l = {0}, s = {0};
        const hnode *k;
        extract(x, t, 0, 1, 0, &l);
        atl_simplify(&l, &s);
        emit_paragraphs(x, &s, 0, out);
        if (l.oom || s.oom) x->oom = 1;
        atl_free(&l);
        atl_free(&s);
        for (k = hd_walk(t, t); k; k = hd_walk(t, k))
            if (hd_is(k, "img")) emit_image(x, k);
        for (k = hd_walk(t, t); k; k = hd_walk(t, k))
            if (hd_is(k, "input")) refs_add(x, out, emit_input(x, k));
        for (k = hd_walk(t, t); k; k = hd_walk(t, k))
            if (k->type == HN_TAG && custom_checkbox(k)) refs_add(x, out, emit_custom_checkbox(x, k));
    } else if (!strcmp(name, "table")) {
        handle_table(x, t, out);
    } else if (!strcmp(name, "stamp") || !strcmp(name, "signature")) {
        hdn *pic = new_item(x, UX_PICTURE, 0, par(x, x->level), x->layer);
        ux_buf raw;
        const char *s;
        size_t n;
        if (!pic) return;
        pic->b->cls = name[0] == 's' && name[1] == 't' ? "stamp" : "signature";
        ux_buf_init(&raw);
        get_text(&raw, t);
        s = raw.p ? raw.p : "";
        n = raw.n;
        strip(&s, &n);
        {
            ux_buf c;
            ux_buf_init(&c);
            put_clean(&c, s, n);
            add_text(x, UX_PARAGRAPH, 0, pic, c.p ? c.p : "", c.n, s, n, 0, NULL, UX_LAYER_BODY);
            ux_buf_free(&c);
        }
        ux_buf_free(&raw);
    } else if (!strcmp(name, "pre")) {
        handle_pre(x, t, out);
    } else if (!strcmp(name, "footer")) {
        int saved = x->layer;
        x->layer = UX_LAYER_FURNITURE;
        open_section(x, "footer");
        walk_quiet(x, t);
        close_section(x);
        x->layer = saved;
    } else if (!strcmp(name, "details")) {
        hdn *g = open_section(x, "details");
        walk_quiet(x, t);
        close_section(x);
        refs_add(x, out, g);
    }
}

/* ------------------------------------------------------- docling's mending */

/* _close_implied_end_tags */
static void close_implied(hx *x)
{
    static const char *const names[] = {"li", "dt", "dd", "td", "th", "tr", NULL};
    static const char *const li_c[] = {"li", NULL}, *const li_s[] = {"ul", "ol", "menu", NULL};
    static const char *const d_c[] = {"dt", "dd", NULL}, *const d_s[] = {"dl", NULL};
    static const char *const c_c[] = {"td", "th", NULL}, *const c_s[] = {"tr", "table", NULL};
    static const char *const r_c[] = {"tr", "td", "th", NULL}, *const r_s[] = {"table", "thead", "tbody", "tfoot", NULL};
    hlist l = {0}, sib = {0};
    size_t i;
    find_all(x, x->dom.root, names, &l);
    for (i = 0; i < l.n && !x->oom; i++) {
        hnode *t = l.v[i];
        const char *const *closes, *const *stops;
        switch (t->name[0] == 'l' ? 0 : t->name[0] == 'd' ? 1 : t->name[1] == 'r' ? 3 : 2) {
        case 0: closes = li_c; stops = li_s; break;
        case 1: closes = d_c; stops = d_s; break;
        case 2: closes = c_c; stops = c_s; break;
        default: closes = r_c; stops = r_s; break;
        }
        for (;;) {
            hnode *open, *parent;
            for (open = t->parent; open; open = open->parent)
                if (tag_in(open, closes) || tag_in(open, stops)) break;
            if (!open || tag_in(open, stops)) break;
            parent = t->parent;
            while (parent && parent != open->parent) {
                hnode *k;
                size_t j;
                sib.n = 0;
                for (k = t; k; k = k->next) hl_add(x, &sib, k);
                for (j = sib.n; j > 0; j--) hd_insert_after(parent, sib.v[j - 1]);
                parent = t->parent;
            }
        }
    }
    free(l.v);
    free(sib.v);
}

static int text_nonblank(const hnode *t)
{
    const hnode *k;
    for (k = hd_walk(t, t); k; k = hd_walk(t, k))
        if (k->type == HN_TEXT && !blank(k->text, k->tn)) return 1;
    return 0;
}

/* _fix_invalid_paragraph_structure: block elements are taken out of <p> */
static void fix_paragraphs(hx *x)
{
    static const char *const p[] = {"p", NULL};
    hlist ps = {0}, nodes = {0};
    size_t i;
    find_all(x, x->dom.root, p, &ps);
    for (i = 0; i < ps.n && !x->oom; i++) {
        hnode *t = ps.v[i], *parent = t->parent, *k, *cur = NULL;
        const hnode *d;
        size_t j, idx;
        int has = 0;
        for (d = hd_walk(t, t); d && !has; d = hd_walk(t, d))
            if (tag_in(d, PARA_BREAKERS)) has = 1;
        if (!has || !parent) continue;
        nodes.n = 0;
        while ((k = t->first) != NULL) {
            hd_extract(k);
            if (k->type != HN_TAG) {
                if (k->type == HN_ROOT) continue;
                if (!blank(k->text, k->tn)) {
                    hnode *s = hd_new_text(&x->dom, k->text, k->tn);
                    if (!cur) {
                        cur = hd_new_tag(&x->dom, "p");
                        if (cur) hl_add(x, &nodes, cur);
                    }
                    if (cur && s) hd_append(cur, s);
                }
                continue;
            }
            if (in_set(k->name, PARA_BREAKERS)) {
                if (cur && !text_nonblank(cur)) {
                    for (j = 0; j < nodes.n; j++)
                        if (nodes.v[j] == cur) {
                            memmove(nodes.v + j, nodes.v + j + 1, (nodes.n - j - 1) * sizeof *nodes.v);
                            nodes.n--;
                            break;
                        }
                }
                cur = NULL;
                hl_add(x, &nodes, k);
            } else {
                if (!cur) {
                    cur = hd_new_tag(&x->dom, "p");
                    if (cur) hl_add(x, &nodes, cur);
                }
                if (cur) hd_append(cur, k);
            }
        }
        if (cur && !text_nonblank(cur)) {
            for (j = 0; j < nodes.n; j++)
                if (nodes.v[j] == cur) {
                    memmove(nodes.v + j, nodes.v + j + 1, (nodes.n - j - 1) * sizeof *nodes.v);
                    nodes.n--;
                    break;
                }
        }
        idx = hd_index(t);
        hd_extract(t);
        for (j = nodes.n; j > 0; j--) hd_insert_at(parent, idx, nodes.v[j - 1]);
    }
    free(ps.v);
    free(nodes.v);
}

static const struct {
    const char *lang, *o1, *c1, *o2, *c2;
} QMARKS[] = {
    {"cs", "\xE2\x80\x9E", "\xE2\x80\x9C", "\xE2\x80\x9A", "\xE2\x80\x98"},
    {"de", "\xE2\x80\x9E", "\xE2\x80\x9C", "\xE2\x80\x9A", "\xE2\x80\x98"},
    {"el", "\xC2\xAB", "\xC2\xBB", "\xE2\x80\x9C", "\xE2\x80\x9D"},
    {"en", "\xE2\x80\x9C", "\xE2\x80\x9D", "\xE2\x80\x98", "\xE2\x80\x99"},
    {"es", "\xC2\xAB", "\xC2\xBB", "\xE2\x80\x9C", "\xE2\x80\x9D"},
    {"fr", "\xC2\xAB", "\xC2\xBB", "\xC2\xAB", "\xC2\xBB"},
    {"it", "\xC2\xAB", "\xC2\xBB", "\xE2\x80\x9C", "\xE2\x80\x9D"},
    {"ja", "\xE3\x80\x8C", "\xE3\x80\x8D", "\xE3\x80\x8E", "\xE3\x80\x8F"},
    {"nl", "\xE2\x80\x98", "\xE2\x80\x99", "\xE2\x80\x9C", "\xE2\x80\x9D"},
    {"pl", "\xE2\x80\x9E", "\xE2\x80\x9D", "\xC2\xAB", "\xC2\xBB"},
    {"pt", "\xE2\x80\x9C", "\xE2\x80\x9D", "\xE2\x80\x98", "\xE2\x80\x99"},
    {"ru", "\xC2\xAB", "\xC2\xBB", "\xE2\x80\x9E", "\xE2\x80\x9C"},
    {"sv", "\xE2\x80\x9D", "\xE2\x80\x9D", "\xE2\x80\x99", "\xE2\x80\x99"},
    {"uk", "\xC2\xAB", "\xC2\xBB", "\xE2\x80\x9E", "\xE2\x80\x9C"},
    {"zh", "\xE2\x80\x9C", "\xE2\x80\x9D", "\xE2\x80\x98", "\xE2\x80\x99"},
};

static void quote_marks(hx *x, hnode *q)
{
    const hnode *e;
    size_t k, en = 3, which = 3;
    int depth = 0;
    const char *o, *c;
    hnode *so, *sc;
    for (e = q->parent; e; e = e->parent)
        if (hd_is(e, "q")) depth = 1;
    for (e = q; e && e->type == HN_TAG; e = e->parent) {
        size_t n;
        const char *v = attr(e, "lang", &n);
        if (!v) v = attr(e, "xml:lang", &n);
        if (v) {
            char low[8];
            size_t m;
            strip(&v, &n);
            for (m = 0; m < n && v[m] != '-' && m < sizeof low - 1; m++) low[m] = (char)tolower((unsigned char)v[m]);
            low[m] = '\0';
            if (m < n && v[m] != '-') low[0] = '\0';
            for (k = 0; k < sizeof QMARKS / sizeof *QMARKS; k++)
                if (!strcmp(QMARKS[k].lang, low)) which = k;
            break;
        }
    }
    (void)en;
    o = depth ? QMARKS[which].o2 : QMARKS[which].o1;
    c = depth ? QMARKS[which].c2 : QMARKS[which].c1;
    so = hd_new_text(&x->dom, o, strlen(o));
    sc = hd_new_text(&x->dom, c, strlen(c));
    if (!so || !sc) { x->oom = 1; return; }
    hd_insert_at(q, 0, so);
    hd_append(q, sc);
}

/* _is_header_in_cell_or_item */
static int header_in_cell(const hnode *h)
{
    static const char *const td[] = {"table", "dl", NULL}, *const li[] = {"li", NULL},
                             *const lists[] = {"ul", "ol", "menu", NULL};
    const hnode *item, *pl;
    if (hd_find_parent(h, td)) return 1;
    if (!(item = hd_find_parent(h, li))) return 0;
    pl = hd_find_parent(item, lists);
    return pl && (hd_is(pl, "ul") || hd_is(pl, "ol"));
}

static void convert(hx *x, int fragment)
{
    static const char *const title_t[] = {"title", NULL}, *const body_t[] = {"body", NULL},
                             *const drop[] = {"script", "noscript", "style", "template", NULL},
                             *const br_t[] = {"br", NULL}, *const q_t[] = {"q", NULL};
    hnode *root = x->dom.root, *k, *title;
    hlist l = {0};
    size_t i;
    if (!fragment && (title = hd_find(root, title_t)) != NULL) { /* the <title>, as furniture */
        ux_buf raw, c;
        ux_buf_init(&raw);
        ux_buf_init(&c);
        for (k = hd_walk(title, title); k; k = hd_walk(title, k)) {
            const char *s;
            size_t n;
            if (k->type != HN_TEXT) continue;
            s = k->text;
            n = k->tn;
            strip(&s, &n);
            if (!n) continue;
            if (raw.n) ux_buf_putc(&raw, ' ');
            ux_buf_put(&raw, s, n);
        }
        put_clean(&c, raw.p ? raw.p : "", raw.n);
        add_text(x, UX_HEADING, 1, NULL, c.p ? c.p : "", c.n, raw.p ? raw.p : "", raw.n, 0, NULL, UX_LAYER_FURNITURE);
        ux_buf_free(&raw);
        ux_buf_free(&c);
    }
    find_all(x, root, drop, &l);
    for (i = 0; i < l.n; i++) {
        static const char *const modes[] = {"open", "closed", NULL};
        if (hd_is(l.v[i], "template") && attr_in(l.v[i], "shadowrootmode", modes)) continue;
        hd_extract(l.v[i]);
    }
    l.n = 0;
    for (k = root; k; k = hd_walk(root, k))
        if (k->type == HN_TAG && hd_has_attr(k, "hidden")) hl_add(x, &l, k);
    for (i = 0; i < l.n; i++) hd_extract(l.v[i]);
    close_implied(x);
    fix_paragraphs(x);
    x->content = hd_find(root, body_t);
    if (!x->content) x->content = root;
    for (k = x->content; k; k = hd_walk(x->content, k)) { /* the sentinel is docling's own */
        if ((k->type == HN_TEXT || k->type == HN_PRE) && has_sent(k->text, k->tn)) {
            size_t a, b = 0;
            char *s = (char *)k->text;
            for (a = 0; a < k->tn;) {
                if (a + SENT_N <= k->tn && !memcmp(s + a, SENT, SENT_N)) a += SENT_N;
                else s[b++] = s[a++];
            }
            s[b] = '\0';
            k->tn = b;
            k->type = HN_TEXT;
        }
    }
    l.n = 0;
    find_all(x, x->content, br_t, &l);
    for (i = 0; i < l.n; i++) {
        hnode *s = hd_new_text(&x->dom, SENT, SENT_N);
        if (s) hd_replace(l.v[i], s);
        else x->oom = 1;
    }
    l.n = 0;
    find_all(x, x->content, q_t, &l);
    for (i = 0; i < l.n && !x->oom; i++) quote_marks(x, l.v[i]);
    l.n = 0;
    x->layer = UX_LAYER_BODY;
    if (!fragment) { /* furniture up to the first heading */
        find_all(x, x->content, HEADINGS, &l);
        for (i = 0; i < l.n; i++) {
            const hnode *e;
            int sup = 0;
            if (header_in_cell(l.v[i])) continue;
            for (e = l.v[i]; e && e != x->content && !sup; e = e->parent) sup = suppressed(e);
            if (!sup) {
                x->layer = UX_LAYER_FURNITURE;
                break;
            }
        }
    }
    free(l.v);
    walk_quiet(x, x->content);
}

/* ------------------------------------------------------------- charset */

/* the charset a page declares (bs4's find_declared_encoding): an XML
 * declaration's encoding, or a <meta> charset, near the start */
static int declared_charset(const uint8_t *d, size_t n, const char **name, size_t *nl)
{
    size_t lim = n / 20 > 2048 ? n / 20 : 2048, i;
    if (lim > n) lim = n;
    if (lim >= 5 && !memcmp(d, "<?xml", 5)) {
        size_t e = 5;
        while (e + 1 < lim && !(d[e] == '?' && d[e + 1] == '>')) e++;
        for (i = 5; i + 9 < e; i++)
            if (!memcmp(d + i, "encoding=", 9) && (d[i + 9] == '"' || d[i + 9] == '\'')) {
                size_t s = i + 10, t = s;
                while (t < e && d[t] != d[i + 9]) t++;
                *name = (const char *)d + s;
                *nl = t - s;
                return t > s;
            }
    }
    for (i = 0; i + 5 < lim; i++) {
        size_t j = i + 1, e;
        if (d[i] != '<') continue;
        while (j < lim && isspace(d[j])) j++;
        if (j + 4 > lim || strncasecmp((const char *)d + j, "meta", 4)) continue;
        for (e = j + 4; e < n && d[e] != '>'; e++) {}
        for (j += 4; j + 7 <= e; j++) {
            size_t s, t;
            if (strncasecmp((const char *)d + j, "charset", 7)) continue;
            s = j + 7;
            while (s < e && isspace(d[s])) s++;
            if (s >= e || d[s] != '=') continue;
            s++;
            while (s < e && isspace(d[s])) s++;
            if (s < e && (d[s] == '"' || d[s] == '\'')) s++;
            for (t = s; t < e && d[t] != ' ' && d[t] != '/' && d[t] != ';' && d[t] != '\'' && d[t] != '"'; t++) {}
            if (t > s) {
                *name = (const char *)d + s;
                *nl = t - s;
                return 1;
            }
        }
    }
    return 0;
}

int ux_parse_html(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ux_buf src;
    hx x;
    size_t bom = 0;
    ux_charset cs = UX_CS_UNKNOWN;
    int depth = o->max_depth > 0 ? o->max_depth * 4 : 256;
    ux_buf_init(&src);
    if (ux_sniff_bom(data, len, &bom) == UX_CS_UNKNOWN && o->charset == UX_CS_UNKNOWN) {
        const char *nm;
        size_t nl;
        if (declared_charset(data, len, &nm, &nl)) {
            int cp = ux_cp_from_name(nm, nl);
            if (cp == 65001) {
                cs = UX_CS_UTF8;
            } else if (cp && cp != 1200 && cp != 1201 && ux_cp_supported(cp)) {
                size_t i, j;
                ux_cp_decode(&src, data, len, cp);
                if (src.oom) { ux_buf_free(&src); return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "html: out of memory"); }
                for (i = j = 0; i < src.n; i++) { /* CRLF and CR to LF */
                    char c = src.p[i];
                    if (c == '\r') {
                        if (i + 1 < src.n && src.p[i + 1] == '\n') continue;
                        c = '\n';
                    }
                    src.p[j++] = c;
                }
                src.n = j;
                if (src.p) src.p[j] = '\0';
                doc->charset = ux_doc_str(doc, nm, nl).p;
                cs = (ux_charset)-1;
            }
        }
    }
    if (cs != (ux_charset)-1) {
        int rc = ux_text_input(data, len, o, cs, doc, &src, err);
        if (rc) return rc;
    }
    memset(&x, 0, sizeof x);
    x.d = doc;
    doc->tree = 1;
    if (hd_parse(&x.dom, src.p ? src.p : "", src.n, 0, depth)) x.oom = 1;
    if (!x.oom) convert(&x, o->html_fragment);
    if (x.dom.oom) x.oom = 1;
    hd_free(&x.dom);
    ux_buf_free(&src);
    free(x.par);
    free(x.ftags);
    if (x.oom) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "html: out of memory");
    return 0;
}
