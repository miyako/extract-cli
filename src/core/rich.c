/* rich.c - text with formatted runs, and blocks built from it */
#include <stdlib.h>
#include <string.h>

#include "extract/doc.h"

void ux_rich_init(ux_rich *r) { memset(r, 0, sizeof *r); }

void ux_rich_free(ux_rich *r)
{
    free(r->text);
    free(r->runs);
    free(r->hrefs);
    memset(r, 0, sizeof *r);
}

void ux_rich_reset(ux_rich *r)
{
    r->n = r->n_runs = r->n_hrefs = 0;
}

static int grow(void **p, size_t *cap, size_t need, size_t elem)
{
    size_t nc;
    void *np;
    if (need <= *cap) return 1;
    nc = *cap ? *cap : 64;
    while (nc < need) {
        if (nc > ((size_t)-1) / 2 / elem) return 0;
        nc *= 2;
    }
    np = realloc(*p, nc * elem);
    if (!np) return 0;
    *p = np;
    *cap = nc;
    return 1;
}

static int same_link(const ux_rich *r, const struct ux_rich_run *a, const char *href, size_t hn)
{
    return a->href_len == hn && (hn == 0 || memcmp(r->hrefs + a->href_off, href, hn) == 0);
}

void ux_rich_put(ux_rich *r, const char *s, size_t n, unsigned fmt, const char *href, size_t hn)
{
    struct ux_rich_run *last;
    if (!n || r->oom) return;
    if (!href) hn = 0;
    if (!grow((void **)&r->text, &r->cap, r->n + n + 1, 1)) { r->oom = 1; return; }
    last = r->n_runs ? &r->runs[r->n_runs - 1] : NULL;
    if (last && last->fmt == fmt && same_link(r, last, href, hn)) {
        last->len += n;
    } else {
        struct ux_rich_run *k;
        if (!grow((void **)&r->runs, &r->cap_runs, r->n_runs + 1, sizeof *r->runs)) { r->oom = 1; return; }
        last = r->n_runs ? &r->runs[r->n_runs - 1] : NULL; /* the array may have moved */
        k = &r->runs[r->n_runs++];
        k->start = r->n;
        k->len = n;
        k->fmt = fmt;
        k->href_off = 0;
        k->href_len = 0;
        if (hn) {
            /* reuse the previous run's link text when it is the same */
            if (last && same_link(r, last, href, hn)) {
                k->href_off = last->href_off;
            } else {
                if (!grow((void **)&r->hrefs, &r->cap_hrefs, r->n_hrefs + hn, 1)) { r->oom = 1; r->n_runs--; return; }
                memcpy(r->hrefs + r->n_hrefs, href, hn);
                k->href_off = r->n_hrefs;
                r->n_hrefs += hn;
            }
            k->href_len = hn;
        }
    }
    memcpy(r->text + r->n, s, n);
    r->n += n;
    r->text[r->n] = '\0';
}

void ux_rich_append(ux_rich *r, const ux_rich *src)
{
    size_t k;
    for (k = 0; k < src->n_runs; k++) {
        const struct ux_rich_run *x = &src->runs[k];
        ux_rich_put(r, src->text + x->start, x->len, x->fmt, x->href_len ? src->hrefs + x->href_off : NULL,
                    x->href_len);
    }
}

static int ux_str_eq(const ux_str *a, const ux_str *b)
{
    return a->n == b->n && (!a->n || !memcmp(a->p, b->p, a->n));
}

static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

/* output under construction */
typedef struct {
    char   *text;
    size_t  n;
    size_t *run_of; /* source run of every output byte */
} rich_out;

static void out_byte(rich_out *o, char c, size_t run)
{
    o->text[o->n] = c;
    o->run_of[o->n] = run;
    o->n++;
}

static ux_block *rich_build(ux_doc *d, ux_kind kind, int level, const ux_rich *r, int ws, ux_block *into)
{
    rich_out o;
    size_t k, i, nspans = 0, any = 0, pending_run = 0;
    int collapse = (ws & UX_RICH_COLLAPSE) != 0, trim = collapse || (ws & UX_RICH_TRIM);
    int pending = 0;
    ux_block *b;
    ux_span *spans = NULL;
    if (r->oom) return NULL;
    o.n = 0;
    o.text = (char *)malloc(r->n + 1);
    o.run_of = (size_t *)malloc((r->n + 1) * sizeof(size_t));
    if (!o.text || !o.run_of) {
        free(o.text);
        free(o.run_of);
        return NULL;
    }
    for (k = 0; k < r->n_runs; k++) {
        const struct ux_rich_run *x = &r->runs[k];
        for (i = x->start; i < x->start + x->len; i++) {
            char c = r->text[i];
            if ((ws & UX_RICH_FLAT) && (c == '\t' || c == '\n' || c == '\r')) c = ' ';
            if (collapse && c == '\n' && (ws & UX_RICH_KEEP_NL)) { /* a kept line break */
                pending = 0;
                if (o.n) out_byte(&o, c, k);
                continue;
            }
            if (collapse && is_ws(c) && (ws & UX_RICH_KEEP_NL) && o.n && o.text[o.n - 1] == '\n')
                continue; /* white space after a line break */
            if (collapse && is_ws(c)) {
                /* the space between two runs belongs to the left one, so it
                 * stays outside its formatting, unless that one is code */
                if (!pending) pending_run = o.n && !(r->runs[o.run_of[o.n - 1]].fmt & UX_F_CODE) ? o.run_of[o.n - 1] : (size_t)-1;
                pending = 1;
                continue;
            }
            if (collapse && pending) {
                if (o.n) out_byte(&o, ' ', pending_run == (size_t)-1 ? k : pending_run);
                pending = 0;
            }
            if (trim && !o.n && is_ws(c)) continue; /* leading white space */
            out_byte(&o, c, k);
        }
    }
    if (trim)
        while (o.n && is_ws(o.text[o.n - 1])) o.n--;
    if (!o.n) {
        free(o.text);
        free(o.run_of);
        return NULL;
    }
    /* spans: consecutive bytes of runs with the same formatting and link */
    for (i = 0; i < o.n; i++)
        if (i == 0 || o.run_of[i] != o.run_of[i - 1]) {
            const struct ux_rich_run *x = &r->runs[o.run_of[i]];
            if (x->fmt || x->href_len) any = 1;
            nspans++;
        }
    if (into) {
        b = into;
        b->text = ux_doc_str(d, o.text, o.n);
        b->spans = NULL;
        b->n_spans = 0;
        if (!b->text.p) b = NULL;
    } else {
        b = ux_doc_add_text(d, kind, level, o.text, o.n);
    }
    if (b && any) {
        spans = (ux_span *)ux_arena_alloc(&d->arena, nspans * sizeof *spans);
        if (spans) {
            size_t m = 0;
            for (i = 0; i < o.n; i++) {
                const struct ux_rich_run *x = &r->runs[o.run_of[i]];
                if (m && i > 0 && o.run_of[i] == o.run_of[i - 1]) {
                    spans[m - 1].len++;
                    continue;
                }
                /* source runs stay apart even with the same formatting, as in
                 * docling: <b>a</b> <b>b</b> is two bold texts */
                spans[m].start = i;
                spans[m].len = 1;
                spans[m].fmt = x->fmt;
                spans[m].href.p = "";
                spans[m].href.n = 0;
                if (x->href_len) {
                    ux_buf u;
                    ux_buf_init(&u);
                    ux_url_normalize(&u, r->hrefs + x->href_off, x->href_len);
                    spans[m].href = ux_doc_str(d, u.p ? u.p : "", u.n);
                    ux_buf_free(&u);
                }
                m++;
            }
            if (ws & UX_RICH_UNIFORM) { /* one formatting for the whole text, or none */
                size_t j, first = m;
                int same = 1;
                for (j = 0; j < m; j++) {
                    size_t q;
                    int blank = 1;
                    for (q = spans[j].start; q < spans[j].start + spans[j].len; q++)
                        if (!is_ws(o.text[q])) { blank = 0; break; }
                    if (blank) continue;
                    if (first == m) first = j;
                    else if (spans[j].fmt != spans[first].fmt || !ux_str_eq(&spans[j].href, &spans[first].href))
                        same = 0;
                }
                if (!same || first == m || (!spans[first].fmt && !spans[first].href.n)) {
                    m = 0;
                } else {
                    spans[0] = spans[first];
                    spans[0].start = 0;
                    spans[0].len = o.n;
                    m = 1;
                }
            }
            b->spans = m ? spans : NULL;
            b->n_spans = m;
        }
    }
    free(o.text);
    free(o.run_of);
    return b;
}

ux_block *ux_doc_add_rich(ux_doc *d, ux_kind kind, int level, const ux_rich *r, int ws)
{
    return rich_build(d, kind, level, r, ws, NULL);
}

int ux_block_set_rich(ux_doc *d, ux_block *b, const ux_rich *r, int ws)
{
    return rich_build(d, b->kind, b->level, r, ws, b) ? 0 : -1;
}
