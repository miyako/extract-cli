/* hdom.c - an HTML element tree as Beautiful Soup's html.parser builder
 * makes it: Python's html.parser tokenizer (convert_charrefs=False), bs4's
 * tree building, and the tree operations docling uses. */
#include <stdlib.h>
#include <string.h>

#include "hdom.h"
#include "extract/buf.h"
#include "extract/utf.h"
#include "hentities.h"

#define MAX_STACK 4096

/* ------------------------------------------------------------- nodes */

static hnode *new_node(hdom *d, int type)
{
    hnode *x;
    if (d->max_nodes && d->n_nodes >= d->max_nodes) { d->truncated = 1; return NULL; }
    x = (hnode *)ux_arena_alloc(&d->a, sizeof *x);
    if (!x) { d->oom = 1; return NULL; }
    x->type = type;
    x->id = d->next_id++;
    d->n_nodes++;
    return x;
}

hnode *hd_new_tag(hdom *d, const char *name)
{
    hnode *x = new_node(d, HN_TAG);
    if (!x) return NULL;
    x->nl = strlen(name);
    x->name = ux_arena_strndup(&d->a, name, x->nl);
    if (!x->name) { d->oom = 1; return NULL; }
    return x;
}

hnode *hd_new_text(hdom *d, const char *s, size_t n)
{
    hnode *x = new_node(d, HN_TEXT);
    if (!x) return NULL;
    x->text = ux_arena_strndup(&d->a, s, n);
    if (!x->text) { d->oom = 1; return NULL; }
    x->tn = n;
    return x;
}

void hd_extract(hnode *x)
{
    hnode *p = x->parent;
    if (!p) return;
    if (x->prev) x->prev->next = x->next;
    else p->first = x->next;
    if (x->next) x->next->prev = x->prev;
    else p->last = x->prev;
    x->parent = x->prev = x->next = NULL;
}

void hd_append(hnode *parent, hnode *x)
{
    hd_extract(x);
    x->parent = parent;
    x->prev = parent->last;
    if (parent->last) parent->last->next = x;
    else parent->first = x;
    parent->last = x;
}

void hd_insert_after(hnode *ref, hnode *x)
{
    hnode *p = ref->parent;
    if (!p || x == ref) return;
    hd_extract(x);
    x->parent = p;
    x->prev = ref;
    x->next = ref->next;
    if (ref->next) ref->next->prev = x;
    else p->last = x;
    ref->next = x;
}

void hd_insert_before(hnode *ref, hnode *x)
{
    hnode *p = ref->parent;
    if (!p || x == ref) return;
    hd_extract(x);
    x->parent = p;
    x->next = ref;
    x->prev = ref->prev;
    if (ref->prev) ref->prev->next = x;
    else p->first = x;
    ref->prev = x;
}

size_t hd_index(const hnode *x)
{
    size_t i = 0;
    for (x = x->prev; x; x = x->prev) i++;
    return i;
}

void hd_insert_at(hnode *parent, size_t i, hnode *x)
{
    hnode *at;
    if (x->parent == parent && hd_index(x) < i) i--;
    hd_extract(x);
    for (at = parent->first; at && i; at = at->next) i--;
    if (at) hd_insert_before(at, x);
    else hd_append(parent, x);
}

void hd_unwrap(hnode *x)
{
    while (x->first) hd_insert_before(x, x->first);
    hd_extract(x);
}

void hd_replace(hnode *x, hnode *with)
{
    if (!x->parent || x == with) return;
    hd_insert_before(x, with);
    hd_extract(x);
}

int hd_is(const hnode *x, const char *name)
{
    return x && x->type == HN_TAG && !strcmp(x->name, name);
}

const char *hd_attr(const hnode *x, const char *name, size_t *n)
{
    size_t k;
    if (!x || x->type != HN_TAG) return NULL;
    for (k = 0; k < x->na; k++)
        if (!strcmp(x->attrs[k].name, name)) {
            if (n) *n = x->attrs[k].vl;
            return x->attrs[k].val;
        }
    return NULL;
}

int hd_has_attr(const hnode *x, const char *name) { return hd_attr(x, name, NULL) != NULL; }

static int ascii_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

int hd_has_class(const hnode *x, const char *cls)
{
    size_t n, i = 0, l = strlen(cls);
    const char *v = hd_attr(x, "class", &n);
    if (!v) return 0;
    while (i < n) { /* bs4 splits at \S+ (any Unicode white space; ASCII here) */
        size_t s;
        while (i < n && (ascii_space(v[i]) || v[i] == '\v')) i++;
        s = i;
        while (i < n && !(ascii_space(v[i]) || v[i] == '\v')) i++;
        if (i - s == l && !memcmp(v + s, cls, l)) return 1;
    }
    return 0;
}

hnode *hd_walk(const hnode *root, const hnode *x)
{
    if (x->first) return x->first;
    while (x && x != root) {
        if (x->next) return x->next;
        x = x->parent;
    }
    return NULL;
}

static int named(const hnode *x, const char *const *names)
{
    if (!x || x->type != HN_TAG) return 0;
    if (!names) return 1;
    for (; *names; names++)
        if (!strcmp(x->name, *names)) return 1;
    return 0;
}

hnode *hd_find_parent(const hnode *x, const char *const *names)
{
    for (x = x->parent; x; x = x->parent)
        if (named(x, names)) return (hnode *)x;
    return NULL;
}

hnode *hd_find(const hnode *x, const char *const *names)
{
    const hnode *k;
    for (k = hd_walk(x, x); k; k = hd_walk(x, k))
        if (named(k, names)) return (hnode *)k;
    return NULL;
}

/* ------------------------------------------------------------- the builder */

typedef struct {
    hdom   *d;
    const char *s;
    size_t  n;
    ux_buf  data;           /* current_data */
    int     have_data;
    hnode  *stack[MAX_STACK];
    int     depth;          /* stack[0] is the root */
    int     dropped;        /* open tags past MAX_STACK: their content goes to the deepest kept */
    int     preserve;       /* open pre/textarea */
    char  **closed_empty;   /* already_closed_empty_element */
    size_t  n_closed, c_closed;
    char    cdata[32];      /* the element in CDATA/RCDATA mode, "" for none */
    int     escapable;
} hb;

static const char *const VOID[] = {"area", "base", "basefont", "bgsound", "br", "col", "command", "embed", "frame", "hr",
                                   "image", "img", "input", "isindex", "keygen", "link", "menuitem", "meta", "nextid",
                                   "param", "source", "spacer", "track", "wbr", NULL};

static int in_list(const char *name, const char *const *l)
{
    for (; *l; l++)
        if (!strcmp(name, *l)) return 1;
    return 0;
}

static void add_child(hb *b, hnode *x)
{
    hnode *p = b->stack[b->depth];
    x->parent = p;
    x->prev = p->last;
    if (p->last) p->last->next = x;
    else p->first = x;
    p->last = x;
}

/* endData */
static void end_data(hb *b, int type)
{
    hnode *x;
    const char *t;
    size_t tn, i;
    if (!b->have_data) return;
    t = b->data.p ? b->data.p : "";
    tn = b->data.n;
    if (!b->preserve) {
        int strippable = 1, nl = 0;
        for (i = 0; i < tn; i++) {
            if (!ascii_space(t[i])) { strippable = 0; break; }
            if (t[i] == '\n') nl = 1;
        }
        if (strippable) {
            t = nl ? "\n" : " ";
            tn = 1;
        }
    }
    b->have_data = 0;
    x = new_node(b->d, type);
    if (x) {
        x->text = ux_arena_strndup(&b->d->a, t, tn);
        x->tn = tn;
        if (!x->text) b->d->oom = 1;
        else add_child(b, x);
    }
    ux_buf_reset(&b->data);
}

static void handle_data(hb *b, const char *s, size_t n)
{
    ux_buf_put(&b->data, s, n);
    b->have_data = 1;
}

static void pop_tag(hb *b)
{
    if (b->dropped) { b->dropped--; return; }
    if (b->depth <= 0) return;
    if (!strcmp(b->stack[b->depth]->name, "pre") || !strcmp(b->stack[b->depth]->name, "textarea"))
        if (b->preserve) b->preserve--;
    b->depth--;
}

/* _popToTag */
static void soup_endtag(hb *b, const char *name)
{
    int i, open = 0;
    end_data(b, HN_TEXT);
    for (i = b->depth; i > 0; i--)
        if (!strcmp(b->stack[i]->name, name)) { open = 1; break; }
    if (!open) return;
    b->dropped = 0;
    while (b->depth > 0) {
        int hit = !strcmp(b->stack[b->depth]->name, name);
        pop_tag(b);
        if (hit) break;
    }
}

static hnode *soup_starttag(hb *b, const char *name, hattr *attrs, size_t na)
{
    hnode *x;
    end_data(b, HN_TEXT);
    x = new_node(b->d, HN_TAG);
    if (!x) return NULL;
    x->nl = strlen(name);
    x->name = ux_arena_strndup(&b->d->a, name, x->nl);
    if (!x->name) { b->d->oom = 1; return NULL; }
    x->attrs = attrs;
    x->na = na;
    add_child(b, x);
    if (b->depth + 1 >= MAX_STACK || (b->d->max_depth && b->depth >= b->d->max_depth)) {
        b->dropped++;
        return x;
    }
    b->stack[++b->depth] = x;
    if (!strcmp(name, "pre") || !strcmp(name, "textarea")) b->preserve++;
    return x;
}

static void p_endtag(hb *b, const char *name, int check_closed)
{
    if (check_closed) {
        size_t k;
        for (k = 0; k < b->n_closed; k++)
            if (!strcmp(b->closed_empty[k], name)) {
                memmove(b->closed_empty + k, b->closed_empty + k + 1, (b->n_closed - k - 1) * sizeof *b->closed_empty);
                b->n_closed--;
                return;
            }
    }
    soup_endtag(b, name);
}

static void p_starttag(hb *b, const char *name, hattr *attrs, size_t na, int handle_empty)
{
    hnode *x = soup_starttag(b, name, attrs, na);
    if (x && handle_empty && in_list(name, VOID)) {
        p_endtag(b, name, 0);
        if (b->n_closed == b->c_closed) {
            size_t nc = b->c_closed ? b->c_closed * 2 : 16;
            char **nv = (char **)realloc(b->closed_empty, nc * sizeof *nv);
            if (!nv) { b->d->oom = 1; return; }
            b->closed_empty = nv;
            b->c_closed = nc;
        }
        b->closed_empty[b->n_closed++] = (char *)x->name;
    }
}

static void p_special(hb *b, const char *s, size_t n, int skip_doctype)
{
    end_data(b, HN_TEXT);
    if (skip_doctype) { /* decl[len("DOCTYPE "):] */
        if (n >= 8) { s += 8; n -= 8; }
        else n = 0;
    }
    handle_data(b, s, n);
    end_data(b, HN_PRE);
}

/* ------------------------------------------------------------- references */

static void put_cp(ux_buf *o, unsigned long cp) { ux_utf8_put(o, (uint32_t)cp); }

static const char *cp1252_hi[32] = {
    "\xe2\x82\xac", NULL, "\xe2\x80\x9a", "\xc6\x92", "\xe2\x80\x9e", "\xe2\x80\xa6", "\xe2\x80\xa0", "\xe2\x80\xa1",
    "\xcb\x86", "\xe2\x80\xb0", "\xc5\xa0", "\xe2\x80\xb9", "\xc5\x92", NULL, "\xc5\xbd", NULL,
    NULL, "\xe2\x80\x98", "\xe2\x80\x99", "\xe2\x80\x9c", "\xe2\x80\x9d", "\xe2\x80\xa2", "\xe2\x80\x93", "\xe2\x80\x94",
    "\xcb\x9c", "\xe2\x84\xa2", "\xc5\xa1", "\xe2\x80\xba", "\xc5\x93", NULL, "\xc5\xbe", "\xc5\xb8"};

/* UnicodeDammit.numeric_character_reference */
static void numeric_ref(ux_buf *o, unsigned long v, int big)
{
    if (big || v == 0 || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) { put_cp(o, 0xFFFD); return; }
    if (v >= 0x80 && v <= 0x9F && cp1252_hi[v - 0x80]) { ux_buf_puts(o, cp1252_hi[v - 0x80]); return; }
    put_cp(o, v);
}

static int hexv(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* digits (base 10 or 16) to a value; big when past 0x10FFFF */
static unsigned long digits_val(const char *s, size_t n, int base, int *big)
{
    unsigned long v = 0;
    size_t i;
    *big = 0;
    for (i = 0; i < n; i++) {
        v = v * (unsigned long)base + (unsigned long)hexv(s[i]);
        if (v > 0x10FFFF) { *big = 1; v = 0x110000; }
    }
    return v;
}

/* handle_charref(name) of BeautifulSoupHTMLParser */
static void charref(hb *b, const char *name, size_t n)
{
    ux_buf o;
    int base = 10, big;
    size_t i = 0, k;
    ux_buf_init(&o);
    if (n && (name[0] == 'x' || name[0] == 'X')) { base = 16; i = 1; }
    for (k = i; k < n && (base == 16 ? hexv(name[k]) >= 0 : (name[k] >= '0' && name[k] <= '9')); k++) {}
    if (k == n && k > i) { /* int(name, base) */
        { unsigned long v = digits_val(name + i, n - i, base, &big); numeric_ref(&o, v, big); }
        handle_data(b, o.p, o.n);
    } else { /* ^([0-9]+)(.*) (lowercase hex digits) and no DOTALL */
        size_t m = i, e;
        while (m < n && (base == 16 ? ((name[m] >= '0' && name[m] <= '9') || (name[m] >= 'a' && name[m] <= 'f'))
                                     : (name[m] >= '0' && name[m] <= '9')))
            m++;
        if (m > i) {
            { unsigned long v = digits_val(name + i, m - i, base, &big); numeric_ref(&o, v, big); }
            for (e = m; e < n && name[e] != '\n'; e++) {}
            handle_data(b, o.p, o.n);
            handle_data(b, name + m, e - m);
        } else {
            handle_data(b, name + i, n - i); /* the name without its x */
        }
    }
    ux_buf_free(&o);
}

static const char *entity(const char *name, size_t n, int html5)
{
    size_t lo = 0, hi = html5 ? sizeof HENT_HTML5 / sizeof HENT_HTML5[0] : sizeof HENT_BS4 / sizeof HENT_BS4[0];
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const char *k = html5 ? HENT_HTML5[mid].name : HENT_BS4[mid].name;
        int c = strncmp(k, name, n);
        if (!c && k[n]) c = 1;
        if (c < 0) lo = mid + 1;
        else if (c > 0) hi = mid;
        else return html5 ? HENT_HTML5[mid].value : HENT_BS4[mid].value;
    }
    return NULL;
}

static void entityref(hb *b, const char *name, size_t n)
{
    const char *v = entity(name, n, 0);
    if (v) handle_data(b, v, strlen(v));
    else {
        handle_data(b, "&", 1);
        handle_data(b, name, n);
    }
}

static int invalid_cp(unsigned long v)
{
    size_t lo = 0, hi = sizeof HENT_INVALID_CP / sizeof HENT_INVALID_CP[0];
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (v < HENT_INVALID_CP[mid]) hi = mid;
        else if (v > HENT_INVALID_CP[mid]) lo = mid + 1;
        else return 1;
    }
    return 0;
}

/* html.unescape's _replace_charref for a numeric reference */
static void unescape_num(ux_buf *o, unsigned long v, int big)
{
    if (!big && (v == 0 || v == 0x0D || (v >= 0x80 && v <= 0x9F))) {
        if (v == 0) put_cp(o, 0xFFFD);
        else if (v == 0x0D) ux_buf_putc(o, '\r');
        else if (cp1252_hi[v - 0x80]) ux_buf_puts(o, cp1252_hi[v - 0x80]);
        else put_cp(o, v);
        return;
    }
    if (big || (v >= 0xD800 && v <= 0xDFFF) || v > 0x10FFFF) { put_cp(o, 0xFFFD); return; }
    if (invalid_cp(v)) return;
    put_cp(o, v);
}

static int alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int digit(char c) { return c >= '0' && c <= '9'; }

/* _unescape_attrvalue */
static void unescape_attr(const char *s, size_t n, ux_buf *o)
{
    size_t i = 0;
    while (i < n) {
        size_t j, ne;
        if (s[i] != '&') { ux_buf_putc(o, s[i++]); continue; }
        j = i + 1;
        if (j < n && s[j] == '#') {
            int base = 10, big;
            size_t ds;
            j++;
            if (j < n && (s[j] == 'x' || s[j] == 'X') && j + 1 < n && hexv(s[j + 1]) >= 0) { base = 16; j++; }
            ds = j;
            while (j < n && (base == 16 ? hexv(s[j]) >= 0 : digit(s[j]))) j++;
            if (j == ds) { ux_buf_putc(o, s[i++]); continue; }
            { unsigned long v = digits_val(s + ds, j - ds, base, &big); unescape_num(o, v, big); }
            if (j < n && s[j] == ';') j++; /* "=" stays */
            i = j;
            continue;
        }
        if (j >= n || !alpha(s[j])) { ux_buf_putc(o, s[i++]); continue; }
        while (j < n && (alpha(s[j]) || digit(s[j]))) j++;
        ne = j;
        if (j < n && (s[j] == ';' || s[j] == '=')) j++;
        /* ref[1:] in html5 unless it ends with "=" */
        if (!(j > ne && s[ne] == '=')) {
            const char *v = entity(s + i + 1, j - i - 1, 1);
            if (v) {
                ux_buf_puts(o, v);
                i = j;
                continue;
            }
        }
        ux_buf_put(o, s + i, j - i);
        i = j;
    }
}

/* ------------------------------------------------------------- the tokenizer */

static int tnrf(char c) { return c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == ' '; }

static void lower(char *s)
{
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'Z') *s = (char)(*s + 32);
}

/* the value indicator of an attribute, from p (just after its name): its end,
 * or p when there is none; *vs, *ve: the value (with its quotes) */
static size_t value_ind(const char *s, size_t n, size_t p, size_t *vs, size_t *ve)
{
    size_t q = p, w0;
    while (q < n && tnrf(s[q])) q++;
    if (q >= n || s[q] != '=') return p;
    q++;
    w0 = q;
    while (q < n && tnrf(s[q])) q++;
    if (q < n && (s[q] == '\'' || s[q] == '"')) {
        const char *e = memchr(s + q + 1, s[q], n - q - 1);
        if (e) {
            *vs = q;
            *ve = (size_t)(e - s) + 1;
            return *ve;
        }
        if (q == w0) return p; /* the group fails */
        *vs = *ve = q - 1;      /* one space less: an empty bare value */
        return q - 1;
    }
    *vs = q;
    while (q < n && s[q] != '>' && !tnrf(s[q])) q++;
    *ve = q;
    return q;
}

/* locatetagend from p (the tag name) */
static size_t locate_tag_end(const char *s, size_t n, size_t p)
{
    size_t vs, ve;
    if (p >= n || !alpha(s[p])) return p;
    p++;
    while (p < n && !tnrf(s[p]) && s[p] != '/' && s[p] != '>') p++;
    while (p < n && (tnrf(s[p]) || s[p] == '/')) p++;
    while (p < n && p > 0 && (s[p - 1] == '\'' || s[p - 1] == '"' || tnrf(s[p - 1]) || s[p - 1] == '/') && !tnrf(s[p]) &&
           s[p] != '/' && s[p] != '>') {
        p++;
        while (p < n && !tnrf(s[p]) && s[p] != '/' && s[p] != '=' && s[p] != '>') p++;
        p = value_ind(s, n, p, &vs, &ve);
        while (p < n && (tnrf(s[p]) || s[p] == '/')) p++;
    }
    if (p < n && s[p] == '>') p++;
    return p;
}

/* tagfind_tolerant from p: the name's end in *ne, the match end returned */
static size_t tagfind(const char *s, size_t n, size_t p, size_t *ne)
{
    p++;
    while (p < n && !tnrf(s[p]) && s[p] != '/' && s[p] != '>') p++;
    *ne = p;
    while (p < n && (tnrf(s[p]) || (s[p] == '/' && !(p + 1 < n && s[p + 1] == '>')))) p++;
    return p;
}

static int py_space_cp(uint32_t u)
{
    return (u >= 9 && u <= 13) || (u >= 0x1C && u <= 0x20) || u == 0x85 || u == 0xA0 || u == 0x1680 ||
           (u >= 0x2000 && u <= 0x200A) || u == 0x2028 || u == 0x2029 || u == 0x202F || u == 0x205F || u == 0x3000;
}

/* s[a:b].strip() in ("> ", "/>") */
static int tag_close_ok(const char *s, size_t a, size_t b, int *self_closing)
{
    while (a < b) {
        uint32_t cp;
        size_t l = ux_utf8_next((const uint8_t *)s + a, b - a, &cp);
        if (!l || !py_space_cp(cp)) break;
        a += l;
    }
    while (b > a) {
        size_t k = b - 1;
        uint32_t cp;
        while (k > a && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
        if (!ux_utf8_next((const uint8_t *)s + k, b - k, &cp) || !py_space_cp(cp)) break;
        b = k;
    }
    if (b - a == 1 && s[a] == '>') { *self_closing = 0; return 1; }
    if (b - a == 2 && s[a] == '/' && s[a + 1] == '>') { *self_closing = 1; return 1; }
    return 0;
}

static void set_cdata(hb *b, const char *tag, int escapable)
{
    size_t l = strlen(tag);
    if (l >= sizeof b->cdata) l = sizeof b->cdata - 1;
    memcpy(b->cdata, tag, l);
    b->cdata[l] = '\0';
    b->escapable = escapable;
}

static long parse_starttag(hb *b, size_t i)
{
    const char *s = b->s;
    size_t n = b->n, endpos = locate_tag_end(s, n, i + 1), k, ne;
    char *tag;
    hattr *attrs = NULL;
    size_t na = 0, ca = 0;
    int self_closing;
    if (s[endpos - 1] != '>') return -1;
    k = tagfind(s, n, i + 1, &ne);
    tag = ux_arena_strndup(&b->d->a, s + i + 1, ne - i - 1);
    if (!tag) { b->d->oom = 1; return (long)endpos; }
    lower(tag);
    while (k < endpos) { /* attrfind_tolerant */
        size_t ns, nend, vs = 0, ve = 0, after;
        char *an;
        ux_buf v;
        int has_val;
        if (!(k > 0 && (s[k - 1] == '\'' || s[k - 1] == '"' || tnrf(s[k - 1]) || s[k - 1] == '/') && !tnrf(s[k]) &&
              s[k] != '/' && s[k] != '>'))
            break;
        ns = k;
        k++;
        while (k < n && !tnrf(s[k]) && s[k] != '/' && s[k] != '=' && s[k] != '>') k++;
        nend = k;
        after = value_ind(s, n, k, &vs, &ve);
        has_val = after != k;
        k = after;
        while (k < n && (tnrf(s[k]) || (s[k] == '/' && !(k + 1 < n && s[k + 1] == '>')))) k++;
        an = ux_arena_strndup(&b->d->a, s + ns, nend - ns);
        if (!an) { b->d->oom = 1; break; }
        lower(an);
        ux_buf_init(&v);
        if (has_val) {
            const char *val = s + vs;
            size_t vl = ve - vs;
            if (vl >= 2 && (val[0] == '\'' || val[0] == '"') && val[vl - 1] == val[0]) { val++; vl -= 2; }
            else if (vl == 1 && (val[0] == '\'' || val[0] == '"')) { /* "'"[:1] == "'" == "'"[-1:] */
                vl = 0;
            }
            if (vl) unescape_attr(val, vl, &v);
        }
        { /* bs4: a later duplicate replaces the value in place */
            size_t q;
            for (q = 0; q < na; q++)
                if (!strcmp(attrs[q].name, an)) break;
            if (q == na) {
                if (na == ca) {
                    size_t nc = ca ? ca * 2 : 4;
                    hattr *nv = (hattr *)ux_arena_realloc(&b->d->a, attrs, ca * sizeof *nv, nc * sizeof *nv);
                    if (!nv) { b->d->oom = 1; ux_buf_free(&v); break; }
                    attrs = nv;
                    ca = nc;
                }
                na++;
                attrs[q].name = an;
                attrs[q].nl = strlen(an);
            }
            attrs[q].val = ux_arena_strndup(&b->d->a, v.p ? v.p : "", v.n);
            attrs[q].vl = v.n;
            if (!attrs[q].val) b->d->oom = 1;
        }
        ux_buf_free(&v);
    }
    if (!tag_close_ok(s, k, endpos, &self_closing)) {
        handle_data(b, s + i, endpos - i);
        return (long)endpos;
    }
    if (self_closing) {
        p_starttag(b, tag, attrs, na, 0);
        p_endtag(b, tag, 0);
    } else {
        p_starttag(b, tag, attrs, na, 1);
        if (!strcmp(tag, "script") || !strcmp(tag, "style") || !strcmp(tag, "xmp") || !strcmp(tag, "iframe") ||
            !strcmp(tag, "noembed") || !strcmp(tag, "noframes") || !strcmp(tag, "plaintext"))
            set_cdata(b, tag, 0);
        else if (!strcmp(tag, "textarea") || !strcmp(tag, "title"))
            set_cdata(b, tag, 1);
    }
    return (long)endpos;
}

static const char *find_byte(const char *s, size_t n, size_t from, char c)
{
    return from < n ? (const char *)memchr(s + from, c, n - from) : NULL;
}

static long parse_bogus_comment(hb *b, size_t i)
{
    const char *gt = find_byte(b->s, b->n, i + 2, '>');
    if (!gt) return -1;
    p_special(b, b->s + i + 2, (size_t)(gt - b->s) - i - 2, 0);
    return gt - b->s + 1;
}

static long parse_endtag(hb *b, size_t i)
{
    const char *s = b->s;
    size_t n = b->n, j, ne;
    char *tag;
    if (!find_byte(s, n, i + 2, '>')) return -1;
    if (!(i + 2 < n && alpha(s[i + 2]))) {
        if (i + 2 < n && s[i + 2] == '>') return (long)(i + 3);
        return parse_bogus_comment(b, i);
    }
    j = locate_tag_end(s, n, i + 2);
    if (s[j - 1] != '>') return -1;
    tagfind(s, n, i + 2, &ne);
    tag = ux_arena_strndup(&b->d->a, s + i + 2, ne - i - 2);
    if (!tag) { b->d->oom = 1; return (long)j; }
    lower(tag);
    p_endtag(b, tag, 1);
    b->cdata[0] = '\0';
    b->escapable = 1;
    return (long)j;
}

static long parse_comment(hb *b, size_t i)
{
    const char *s = b->s;
    size_t n = b->n, p = i + 4, j;
    /* commentabruptclose: -?> right away */
    if (p < n && s[p] == '>') { p_special(b, s + p, 0, 0); return (long)(p + 1); }
    if (p + 1 < n && s[p] == '-' && s[p + 1] == '>') { p_special(b, s + p, 0, 0); return (long)(p + 2); }
    for (j = p; j + 2 < n; j++) { /* --!?> */
        if (s[j] == '-' && s[j + 1] == '-') {
            if (s[j + 2] == '>') { p_special(b, s + p, j - p, 0); return (long)(j + 3); }
            if (s[j + 2] == '!' && j + 3 < n && s[j + 3] == '>') { p_special(b, s + p, j - p, 0); return (long)(j + 4); }
        }
    }
    return -1;
}

static int ci_prefix(const char *s, size_t n, const char *lit)
{
    size_t l = strlen(lit), k;
    if (n < l) return 0;
    for (k = 0; k < l; k++) {
        char c = s[k];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c != lit[k]) return 0;
    }
    return 1;
}

static long parse_html_declaration(hb *b, size_t i)
{
    const char *s = b->s;
    size_t n = b->n;
    if (n - i >= 4 && !memcmp(s + i, "<!--", 4)) return parse_comment(b, i);
    if (n - i >= 9 && !memcmp(s + i, "<![CDATA[", 9)) {
        size_t j;
        for (j = i + 9; j + 3 <= n; j++)
            if (!memcmp(s + j, "]]>", 3)) {
                p_special(b, s + i + 9, j - i - 9, 0); /* unknown_decl: CDATA[ is dropped */
                return (long)(j + 3);
            }
        return -1;
    }
    if (ci_prefix(s + i, n - i, "<!doctype")) {
        const char *gt = find_byte(s, n, i + 9, '>');
        if (!gt) return -1;
        p_special(b, s + i + 2, (size_t)(gt - s) - i - 2, 1);
        return gt - s + 1;
    }
    return parse_bogus_comment(b, i);
}

static long parse_pi(hb *b, size_t i)
{
    const char *gt = find_byte(b->s, b->n, i + 2, '>');
    if (!gt) return -1;
    p_special(b, b->s + i + 2, (size_t)(gt - b->s) - i - 2, 0);
    return gt - b->s + 1;
}

/* the next interesting position from i, n when none (and *none set) */
static size_t interesting(hb *b, size_t i, int *none)
{
    const char *s = b->s;
    size_t n = b->n, l, j;
    *none = 0;
    if (!b->cdata[0]) {
        for (j = i; j < n; j++)
            if (s[j] == '<' || s[j] == '&') return j;
        *none = 1;
        return n;
    }
    l = strlen(b->cdata);
    for (j = i; j < n; j++) {
        if (b->escapable && s[j] == '&') return j;
        if (s[j] == '<' && j + 2 + l < n && s[j + 1] == '/' && ci_prefix(s + j + 2, n - j - 2, b->cdata)) {
            char c = s[j + 2 + l];
            if (tnrf(c) || c == '/' || c == '>') return j;
        }
    }
    *none = 1;
    return n;
}

/* goahead(end); returns the position reached */
static size_t goahead(hb *b, size_t i, int end)
{
    const char *s = b->s;
    size_t n = b->n;
    while (i < n && !b->d->oom && !b->d->truncated) {
        int none;
        size_t j = interesting(b, i, &none);
        long k;
        if (none && b->cdata[0]) break;
        if (i < j) handle_data(b, s + i, j - i);
        i = j;
        if (i == n) break;
        if (s[i] == '<') {
            if (i + 1 < n && alpha(s[i + 1])) k = parse_starttag(b, i);
            else if (i + 1 < n && s[i + 1] == '/') k = parse_endtag(b, i);
            else if (n - i >= 4 && !memcmp(s + i, "<!--", 4)) k = parse_comment(b, i);
            else if (i + 1 < n && s[i + 1] == '?') k = parse_pi(b, i);
            else if (i + 1 < n && s[i + 1] == '!') k = parse_html_declaration(b, i);
            else if (i + 1 < n || end) {
                handle_data(b, "<", 1);
                k = (long)(i + 1);
            } else break;
            if (k < 0) {
                if (!end) break;
                if (i + 1 < n && alpha(s[i + 1])) {
                    /* an unfinished start tag: dropped with the rest */
                } else if (i + 1 < n && s[i + 1] == '/') {
                    if (i + 2 == n) handle_data(b, "</", 2);
                    else if (alpha(s[i + 2])) {
                    } else p_special(b, s + i + 2, n - i - 2, 0);
                } else if (n - i >= 4 && !memcmp(s + i, "<!--", 4)) {
                    size_t e = n;
                    if (n - (i + 4) >= 3 && !memcmp(s + n - 3, "--!", 3)) e -= 3;
                    else if (n - (i + 4) >= 2 && !memcmp(s + n - 2, "--", 2)) e -= 2;
                    else if (n - (i + 4) >= 1 && s[n - 1] == '-') e -= 1;
                    p_special(b, s + i + 4, e - i - 4, 0);
                } else if (n - i >= 9 && !memcmp(s + i, "<![CDATA[", 9)) {
                    p_special(b, s + i + 9, n - i - 9, 0);
                } else if (ci_prefix(s + i, n - i, "<!doctype")) {
                    p_special(b, s + i + 2, n - i - 2, 1);
                } else if (s[i + 1] == '!' || s[i + 1] == '?') {
                    p_special(b, s + i + 2, n - i - 2, 0);
                }
                k = (long)n;
            }
            i = (size_t)k;
        } else if (i + 1 < n && s[i + 1] == '#') { /* &# */
            size_t p = i + 2, ds;
            int hex = 0;
            if (p < n && (s[p] == 'x' || s[p] == 'X') && p + 1 < n && hexv(s[p + 1]) >= 0) { hex = 1; p++; }
            ds = p;
            while (p < n && (hex ? hexv(s[p]) >= 0 : digit(s[p]))) p++;
            if (p > ds && p < n && hexv(s[p]) < 0) { /* charref matched with its terminator */
                charref(b, s + i + 2, p - i - 2);
                i = s[p] == ';' ? p + 1 : p;
                continue;
            }
            if (i + 2 < n && (digit(s[i + 2]) || ((s[i + 2] == 'x' || s[i + 2] == 'X') && i + 3 < n && hexv(s[i + 3]) >= 0))) {
                /* incomplete_charref */
                if (end) {
                    charref(b, s + i + 2, n - i - 2);
                    i = n;
                }
                break;
            } else if (i + 3 < n) {
                handle_data(b, "&#", 2);
                i += 2;
            } else break;
        } else { /* & */
            size_t p = i + 1;
            if (p < n && alpha(s[p])) {
                p++;
                while (p < n && (alpha(s[p]) || digit(s[p]) || s[p] == '-' || s[p] == '.')) p++;
                if (p == n) { /* no terminator: the regex backs off to the last "-" or "." */
                    size_t q;
                    for (q = n - 1; q > i + 1 && s[q] != '-' && s[q] != '.'; q--) {}
                    if (q > i + 1) p = q;
                }
                if (p < n) { /* entityref matched with its terminator */
                    entityref(b, s + i + 1, p - i - 1);
                    i = s[p] == ';' ? p + 1 : p;
                    continue;
                }
                if (end) { /* incomplete: the rest is the name */
                    entityref(b, s + i + 1, n - i - 1);
                    i = n;
                }
                break;
            } else if (i + 1 < n) {
                handle_data(b, "&", 1);
                i += 1;
            } else break;
        }
    }
    if (end && i < n) {
        handle_data(b, s + i, n - i);
        i = n;
    }
    return i;
}

int hd_parse(hdom *d, const char *s, size_t n, size_t max_nodes, int max_depth)
{
    hb b;
    size_t i;
    memset(d, 0, sizeof *d);
    ux_arena_init(&d->a, 0);
    d->max_nodes = max_nodes;
    d->max_depth = max_depth;
    d->root = new_node(d, HN_ROOT);
    if (!d->root) return -1;
    d->root->name = "[document]";
    d->root->nl = 10;
    memset(&b, 0, sizeof b);
    b.d = d;
    b.s = s;
    b.n = n;
    b.escapable = 1;
    ux_buf_init(&b.data);
    b.stack[0] = d->root;
    i = goahead(&b, 0, 0); /* feed() */
    goahead(&b, i, 1);     /* close() */
    end_data(&b, HN_TEXT);
    ux_buf_free(&b.data);
    free(b.closed_empty);
    return d->oom ? -1 : 0;
}

void hd_free(hdom *d)
{
    ux_arena_free(&d->a);
    memset(d, 0, sizeof *d);
}
