/* docx.c - Word documents as docling's MsWordDocumentBackend reads them.
 *
 * The document is walked as docling walks it (python-docx over lxml), and
 * the hierarchy docling builds is kept as it is (doc->tree): headings hold
 * what follows them, lists are numbered from numbering.xml with Word's
 * markers, nested lists hang from their items, a table cell with more than
 * plain text is a group of its items, text boxes are sections, headers and
 * footers are furniture, footnotes and comments come last.
 *
 * Not done here: equations (OMML) are left out of the text, and an image is
 * never decoded (a spacer image is only found by its size).
 */
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "office.h"
#include "omml.h"
#include "ooxml_pkg.h"
#include "xdom.h"
#include "extract/utf.h"

#define NONE INT_MIN /* Python's None for an int */
#define MAX_SLOTS 64 /* docling's parents: -1 .. 62 */
#define MAX_STYLE_DEPTH 10
#define MAX_HEADING 9
#define MAX_START_OVERRIDE 32767

/* ----------------------------------------------------------- namespaces */

enum { NS_NONE, NS_W, NS_A, NS_M, NS_V, NS_WPS, NS_W10, NS_MC, NS_R, NS_WP, NS_W14, NS_C, NS_OTHER };

static const struct { const char *uri; int ns; } ns_uris[] = {
    {"http://schemas.openxmlformats.org/wordprocessingml/2006/main", NS_W},
    {"http://purl.oclc.org/ooxml/wordprocessingml/main", NS_W},
    {"http://schemas.openxmlformats.org/drawingml/2006/main", NS_A},
    {"http://purl.oclc.org/ooxml/drawingml/main", NS_A},
    {"http://schemas.openxmlformats.org/officeDocument/2006/math", NS_M},
    {"http://purl.oclc.org/ooxml/officeDocument/math", NS_M},
    {"urn:schemas-microsoft-com:vml", NS_V},
    {"http://schemas.microsoft.com/office/word/2010/wordprocessingShape", NS_WPS},
    {"urn:schemas-microsoft-com:office:word", NS_W10},
    {"http://schemas.openxmlformats.org/markup-compatibility/2006", NS_MC},
    {"http://schemas.openxmlformats.org/officeDocument/2006/relationships", NS_R},
    {"http://purl.oclc.org/ooxml/officeDocument/relationships", NS_R},
    {"http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing", NS_WP},
    {"http://purl.oclc.org/ooxml/drawingml/wordprocessingDrawing", NS_WP},
    {"http://schemas.microsoft.com/office/word/2010/wordml", NS_W14},
    {"http://schemas.openxmlformats.org/drawingml/2006/chart", NS_C},
    {"http://purl.oclc.org/ooxml/drawingml/chart", NS_C},
};

static int ns_code(const char *uri)
{
    size_t k;
    for (k = 0; k < sizeof ns_uris / sizeof ns_uris[0]; k++)
        if (!strcmp(uri, ns_uris[k].uri)) return ns_uris[k].ns;
    return NS_OTHER;
}

/* a parsed part: its tree and the namespace of each element */
typedef struct {
    xdom           x;
    unsigned char *ns;
    unsigned char *done; /* docling's processed_textbox_elements */
    int            ok;
} dx_dom;

/* the namespace bound to prefix p (pn bytes) at element i */
static int ns_lookup(const xdom *d, const int *scope, int i, const char *p, size_t pn, ux_buf *tmp)
{
    char q[80];
    if (pn >= sizeof q - 7) return NS_OTHER;
    if (pn) {
        memcpy(q, "xmlns:", 6);
        memcpy(q + 6, p, pn);
        q[6 + pn] = '\0';
    } else {
        strcpy(q, "xmlns");
    }
    for (i = scope[i]; i > 0; i = scope[d->n[i].parent])
        if (xd_qattr(d, i, q, tmp)) return tmp->p ? ns_code(tmp->p) : NS_OTHER;
    if (pn == 3 && !memcmp(p, "xml", 3)) return NS_OTHER;
    return pn ? NS_OTHER : NS_NONE;
}

static int dom_load(ox_pkg *p, dx_dom *dm, const char *path)
{
    ux_buf b, tmp;
    int *scope;
    size_t i;
    memset(dm, 0, sizeof *dm);
    ux_buf_init(&b);
    if (!path || !ux_zip_find(&p->zip, path)) return 0;
    if (ox_read_part(p, path, &b)) { ux_buf_free(&b); return 0; }
    /* the tree points into the text: it lives as long as the document */
    {
        char *keep = (char *)ux_arena_alloc(&p->doc->arena, b.n + 1);
        if (!keep) { ux_buf_free(&b); return UX_E_NOMEM; }
        memcpy(keep, b.p ? b.p : "", b.n);
        if (xd_parse(&dm->x, keep, b.n, 4000000)) { ux_buf_free(&b); return UX_E_NOMEM; }
    }
    ux_buf_free(&b);
    dm->ns = (unsigned char *)calloc(dm->x.count ? dm->x.count : 1, 1);
    dm->done = (unsigned char *)calloc(dm->x.count ? dm->x.count : 1, 1);
    scope = (int *)malloc((dm->x.count ? dm->x.count : 1) * sizeof *scope);
    if (!dm->ns || !dm->done || !scope) { free(scope); return UX_E_NOMEM; }
    ux_buf_init(&tmp);
    scope[0] = 0;
    for (i = 1; i < dm->x.count; i++) { /* the nearest element declaring namespaces */
        const xd_node *nd = &dm->x.n[i];
        int has = 0;
        size_t k;
        for (k = 0; k + 5 <= nd->al && !has; k++)
            if (!memcmp(nd->attrs + k, "xmlns", 5)) has = 1;
        scope[i] = has ? (int)i : scope[nd->parent];
    }
    for (i = 1; i < dm->x.count; i++) {
        const char *pf;
        size_t pn = xd_prefix(&dm->x, (int)i, &pf);
        dm->ns[i] = (unsigned char)ns_lookup(&dm->x, scope, (int)i, pf, pn, &tmp);
    }
    ux_buf_free(&tmp);
    free(scope);
    dm->ok = dm->x.count > 1;
    return 0;
}

static void dom_free(dx_dom *dm)
{
    xd_free(&dm->x);
    free(dm->ns);
    free(dm->done);
    memset(dm, 0, sizeof *dm);
}

static int is_el(const dx_dom *dm, int i, int ns, const char *local)
{
    return i > 0 && dm->ns[i] == ns && xd_is(&dm->x, i, local);
}

static int child_el(const dx_dom *dm, int i, int ns, const char *local)
{
    int k;
    if (i < 0) return -1;
    for (k = dm->x.n[i].child; k >= 0; k = dm->x.n[k].next)
        if (is_el(dm, k, ns, local)) return k;
    return -1;
}

/* child steps in the w namespace: "pPr/numPr/numId" */
static int wpath(const dx_dom *dm, int i, const char *path)
{
    char step[32];
    while (i >= 0 && *path) {
        size_t l = strcspn(path, "/");
        if (l >= sizeof step) return -1;
        memcpy(step, path, l);
        step[l] = '\0';
        i = child_el(dm, i, NS_W, step);
        path += l;
        if (*path == '/') path++;
    }
    return i;
}

static int desc_el(const dx_dom *dm, int root, int ns, const char *local)
{
    int k;
    if (root < 0) return -1;
    for (k = xd_walk(&dm->x, root, root); k >= 0; k = xd_walk(&dm->x, root, k))
        if (is_el(dm, k, ns, local)) return k;
    return -1;
}

/* an ancestor of i (not i) strictly below root with this name */
static int anc_below(const dx_dom *dm, int i, int root, int ns, const char *local)
{
    for (i = dm->x.n[i].parent; i > 0 && i != root; i = dm->x.n[i].parent)
        if (is_el(dm, i, ns, local)) return 1;
    return 0;
}

/* an ancestor of i (not i) with this name, up to the document */
static int anc_el(const dx_dom *dm, int i, int ns, const char *local)
{
    for (i = dm->x.n[i].parent; i > 0; i = dm->x.n[i].parent)
        if (is_el(dm, i, ns, local)) return i;
    return -1;
}

/* ------------------------------------------------------------- utilities */

static int py_space(uint32_t u)
{
    return (u >= 9 && u <= 13) || (u >= 0x1C && u <= 0x20) || u == 0x85 || u == 0xA0 || u == 0x1680 ||
           (u >= 0x2000 && u <= 0x200A) || u == 0x2028 || u == 0x2029 || u == 0x202F || u == 0x205F || u == 0x3000;
}

/* Python's str.strip(): the bytes to keep */
static void py_strip(const char *s, size_t n, size_t *start, size_t *len, int left, int right)
{
    size_t a = 0, b = n;
    while (left && a < b) {
        uint32_t cp;
        size_t k = ux_utf8_next((const uint8_t *)s + a, b - a, &cp);
        if (!k || !py_space(cp)) break;
        a += k;
    }
    while (right && b > a) {
        size_t k = b - 1;
        uint32_t cp;
        while (k > a && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
        if (!ux_utf8_next((const uint8_t *)s + k, b - k, &cp) || !py_space(cp)) break;
        b = k;
    }
    *start = a;
    *len = b - a;
}

static int py_blank(const char *s, size_t n)
{
    size_t a, l;
    py_strip(s, n, &a, &l, 1, 1);
    return l == 0;
}

/* Python's int(s) for the values Word writes */
static int py_int(const char *s, long *v)
{
    long r = 0;
    int neg = 0, digits = 0;
    if (!s) return 0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s == '+' || *s == '-') neg = *s++ == '-';
    for (; (*s >= '0' && *s <= '9') || (*s == '_' && digits); s++) {
        if (*s == '_') continue;
        if (r > 100000000L) return 0;
        r = r * 10 + (*s - '0');
        digits++;
    }
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (!digits || *s) return 0;
    *v = neg ? -r : r;
    return 1;
}

/* s starts with the lowercase w (n bytes), case ignored */
static int ci_prefix(const char *s, const char *w, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (tolower((unsigned char)s[i]) != w[i]) return 0;
    return 1;
}

static int icontains(const char *h, const char *nd)
{
    size_t n = strlen(nd), i, k;
    if (!h) return 0;
    for (i = 0; h[i]; i++) {
        for (k = 0; k < n && h[i + k] && tolower((unsigned char)h[i + k]) == nd[k]; k++) {}
        if (k == n) return 1;
    }
    return 0;
}

/* ---------------------------------------------------------- the document */

/* docling's node: an item or group of the document being built */
enum { DN_BODY, DN_GROUP, DN_LIST, DN_INLINE, DN_CELL, DN_PICAREA,
       DN_TEXT, DN_TITLE, DN_HEADING, DN_LISTITEM, DN_CODE, DN_FORMULA, DN_TABLE, DN_PICTURE };
#define DN_IS_TEXT(k) ((k) >= DN_TEXT && (k) <= DN_FORMULA)
#define DN_IS_ITEM(k) ((k) >= DN_TEXT)

typedef struct dn dn;
struct dn {
    ux_block *b;
    dn       *parent;
    dn      **kids;
    size_t    nk, ck;
    int       kind;
    int       gone; /* deleted */
};

typedef struct {
    dn   **v;
    size_t n, cap;
} dnl;

static int dnl_add(dnl *l, dn *x)
{
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 8;
        dn **nv = (dn **)realloc(l->v, nc * sizeof *nv);
        if (!nv) return -1;
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n++] = x;
    return 0;
}

static int dnl_cat(dnl *l, const dnl *o)
{
    size_t k;
    for (k = 0; k < o->n; k++)
        if (dnl_add(l, o->v[k])) return -1;
    return 0;
}

typedef struct {
    const char *id, *name; /* name as python-docx gives it (BabelFish) */
    int  type;             /* 1 paragraph, 2 character, 3 table, 4 numbering */
    int  el, base, dflt;
    int  bold, hidden;     /* rPr: -1 not set */
    const char *font;      /* rPr/rFonts@ascii */
} dx_sty;

typedef struct { long numid, ilvl, val; } dx_cnt;

typedef struct {
    int  slot, start_ilevel;
    long outer_numid, outer_ilevel; /* outer_ilevel may be NONE */
    long outer_left_indent;
} dx_nested;

typedef struct {
    dn   *para_items_first; /* unused */
} dx_unused;

typedef struct {
    int    el;          /* the paragraph (in the body dom) */
    dx_dom *dom;
    char **ids;
    size_t n_ids;
    dnl    items;
} dx_crec;

/* list state, saved around a table cell */
typedef struct {
    long   prev_numid, prev_indent; /* history: NONE for None */
    int    has_history;
    long   level_at_new_list;       /* NONE */
    long   level_start_ilevel;
    dx_nested *nested;
    size_t n_nested, cap_nested;
    long   last_list_left_indent;
    dn    *parents[MAX_SLOTS + 1];  /* [k + 1] is docling's parents[k] */
    dn    *last_list_group, *last_list_group_parent;
    long   last_list_group_numid;   /* NONE */
} dx_lstate;

typedef struct {
    ox_pkg   *p;
    ux_doc   *d;
    /* styles */
    dx_dom    sd;
    dx_sty   *sty;
    size_t    nsty;
    int       def_para, def_char;
    /* numbering */
    dx_dom    nd;
    int      *nums, *abss;
    size_t    nnums, nabss;
    /* the part being read */
    dx_dom   *x;
    const ox_rel *rels;
    size_t    nrels;
    const ox_rel *main_rels;
    size_t    n_main_rels;
    const char *main_path;
    /* the document being built */
    dn        body;
    dx_lstate ls;
    long      level;
    int       layer, layer_around_hidden; /* -1: none */
    dx_cnt   *cnt;
    size_t    ncnt, ccnt;
    dx_cnt   *hcnt;            /* heading_counters */
    size_t    nhcnt, chcnt;
    long     *started;
    size_t    nstarted, cstarted;
    long      last_numid;
    long      numbered_headers[MAX_HEADING + 2]; /* -1 absent */
    dn       *last_text;       /* doc.texts[-1] */
    int       prev_sibling_is_code, force_new_code_block, pending_code_blank_lines;
    int       uses_hidden;
    dnl       deferred;        /* empty paragraphs to delete */
    dx_crec  *crec;            /* comment links, by paragraph */
    size_t    ncrec, ccrec;
    int       n_tables;
    int       depth;
    int       oom;
} dx_ctx;

#define PARENT(c, k) ((c)->ls.parents[(k) + 1])

static dn *dn_new(dx_ctx *c, ux_block *b, dn *parent, int kind)
{
    dn *x = (dn *)ux_arena_alloc(&c->d->arena, sizeof *x);
    dn *pp = parent ? parent : &c->body;
    if (!x) { c->oom = 1; return NULL; }
    x->b = b;
    x->kind = kind;
    x->parent = pp;
    if (pp->nk == pp->ck) {
        size_t nc = pp->ck ? pp->ck * 2 : 4;
        dn **nk = (dn **)ux_arena_realloc(&c->d->arena, pp->kids, pp->ck * sizeof *nk, nc * sizeof *nk);
        if (!nk) { c->oom = 1; return NULL; }
        pp->kids = nk;
        pp->ck = nc;
    }
    pp->kids[pp->nk++] = x;
    if (b) b->parent = pp->b;
    if (DN_IS_TEXT(kind)) c->last_text = x;
    return x;
}

static void dn_unlink(dn *x)
{
    dn *p = x->parent;
    size_t k;
    if (!p) return;
    for (k = 0; k < p->nk; k++)
        if (p->kids[k] == x) {
            memmove(p->kids + k, p->kids + k + 1, (p->nk - k - 1) * sizeof *p->kids);
            p->nk--;
            break;
        }
}

static void dn_move(dx_ctx *c, dn *x, dn *to)
{
    dn_unlink(x);
    x->parent = to;
    if (to->nk == to->ck) {
        size_t nc = to->ck ? to->ck * 2 : 4;
        dn **nk = (dn **)ux_arena_realloc(&c->d->arena, to->kids, to->ck * sizeof *nk, nc * sizeof *nk);
        if (!nk) { c->oom = 1; return; }
        to->kids = nk;
        to->ck = nc;
    }
    to->kids[to->nk++] = x;
    x->b->parent = to->b;
}

static dn *dn_last(dn *x)
{
    dn *p = x ? x : NULL;
    return p && p->nk ? p->kids[p->nk - 1] : NULL;
}

static dn *container(dx_ctx *c, dn *parent) { return parent ? parent : &c->body; }

/* a block under parent (NULL: the body) */
static ux_block *new_block(dx_ctx *c, ux_kind kind, int level, dn *parent, int layer)
{
    ux_block *b = ux_doc_new_block(c->d, kind);
    if (!b) { c->oom = 1; return NULL; }
    b->level = level;
    b->layer = layer;
    b->parent = parent ? parent->b : NULL;
    ux_doc_push(c->d, b);
    return b;
}

static dn *add_group(dx_ctx *c, int label, const char *name, dn *parent, int layer)
{
    int kind = label == UX_GROUP_LIST ? DN_LIST : label == UX_GROUP_INLINE ? DN_INLINE :
               label == UX_GROUP_PICTURE ? DN_PICAREA : label == UX_GROUP_OTHER ? DN_CELL : DN_GROUP;
    ux_block *b = new_block(c, UX_GROUP, label, parent, layer);
    if (!b) return NULL;
    b->text = ux_doc_str(c->d, name, strlen(name));
    return dn_new(c, b, parent, kind);
}

/* a text item; fmt with UX_F_FMT when docling stores a formatting */
static dn *add_text(dx_ctx *c, ux_kind kind, int level, int dkind, dn *parent, const char *s, size_t n,
                    unsigned fmt, const char *href, int layer)
{
    ux_block *b = new_block(c, kind, level, parent, layer);
    if (!b) return NULL;
    b->text = ux_doc_str(c->d, s ? s : "", n);
    if (fmt || (href && *href)) {
        ux_span *sp = (ux_span *)ux_arena_alloc(&c->d->arena, sizeof *sp);
        if (!sp) { c->oom = 1; return NULL; }
        sp->start = 0;
        sp->len = n;
        sp->fmt = fmt;
        if (href && *href) {
            ux_buf u;
            ux_buf_init(&u);
            ux_url_normalize(&u, href, strlen(href));
            sp->href = ux_doc_str(c->d, u.p ? u.p : "", u.n);
            ux_buf_free(&u);
        }
        b->spans = sp;
        b->n_spans = 1;
    }
    return dn_new(c, b, parent, dkind);
}

/* ---------------------------------------------------------------- styles */

static const char *babel(const char *name)
{
    static const char *const ui[][2] = {
        {"caption", "Caption"}, {"footer", "Footer"}, {"header", "Header"}, {"heading 1", "Heading 1"},
        {"heading 2", "Heading 2"}, {"heading 3", "Heading 3"}, {"heading 4", "Heading 4"},
        {"heading 5", "Heading 5"}, {"heading 6", "Heading 6"}, {"heading 7", "Heading 7"},
        {"heading 8", "Heading 8"}, {"heading 9", "Heading 9"}};
    size_t k;
    for (k = 0; k < sizeof ui / sizeof ui[0]; k++)
        if (!strcmp(name, ui[k][0])) return ui[k][1];
    return name;
}

/* python-docx ST_OnOff: no val is on, else only "1", "true", "on" */
static int onoff(const dx_dom *dm, int el, ux_buf *v)
{
    if (!xd_attr(&dm->x, el, "val", v)) return 1;
    return v->p && (!strcmp(v->p, "1") || !strcmp(v->p, "true") || !strcmp(v->p, "on"));
}

/* a tri-state property child of rPr: -1 not set */
static int tri(const dx_dom *dm, int rpr, const char *name, ux_buf *v)
{
    int e = child_el(dm, rpr, NS_W, name);
    return e < 0 ? -1 : onoff(dm, e, v);
}

static char *attr_dup(dx_ctx *c, const dx_dom *dm, int el, const char *name, ux_buf *v)
{
    if (el < 0 || !xd_attr(&dm->x, el, name, v)) return NULL;
    return ux_arena_strndup(&c->d->arena, v->p ? v->p : "", v->n);
}

static int style_by_id(const dx_ctx *c, const char *id)
{
    size_t k;
    if (!id) return -1;
    for (k = 0; k < c->nsty; k++)
        if (c->sty[k].id && !strcmp(c->sty[k].id, id)) return (int)k;
    return -1;
}

static void read_styles(dx_ctx *c, const char *path)
{
    ux_buf v;
    int root, el;
    size_t cap = 0;
    if (dom_load(c->p, &c->sd, path) || !c->sd.ok) return;
    ux_buf_init(&v);
    root = c->sd.x.n[0].child;
    c->def_para = c->def_char = -1;
    for (el = root >= 0 ? c->sd.x.n[root].child : -1; el >= 0; el = c->sd.x.n[el].next) {
        dx_sty *s;
        int rpr, e;
        char *t;
        if (!is_el(&c->sd, el, NS_W, "style")) continue;
        if (c->nsty == cap) {
            size_t nc = cap ? cap * 2 : 64;
            dx_sty *ns = (dx_sty *)realloc(c->sty, nc * sizeof *ns);
            if (!ns) { c->oom = 1; break; }
            c->sty = ns;
            cap = nc;
        }
        s = &c->sty[c->nsty++];
        memset(s, 0, sizeof *s);
        s->el = el;
        s->base = -1;
        t = attr_dup(c, &c->sd, el, "type", &v);
        s->type = !t || !strcmp(t, "paragraph") ? 1 : !strcmp(t, "character") ? 2 : !strcmp(t, "table") ? 3 :
                  !strcmp(t, "numbering") ? 4 : 0;
        s->id = attr_dup(c, &c->sd, el, "styleId", &v);
        if ((e = child_el(&c->sd, el, NS_W, "name")) >= 0) {
            char *nm = attr_dup(c, &c->sd, e, "val", &v);
            s->name = nm ? babel(nm) : NULL;
        }
        s->dflt = xd_attr(&c->sd.x, el, "default", &v) && v.p &&
                  (!strcmp(v.p, "1") || !strcmp(v.p, "true") || !strcmp(v.p, "on"));
        rpr = child_el(&c->sd, el, NS_W, "rPr");
        s->bold = tri(&c->sd, rpr, "b", &v);
        s->hidden = tri(&c->sd, rpr, "vanish", &v);
        s->font = attr_dup(c, &c->sd, child_el(&c->sd, rpr, NS_W, "rFonts"), "ascii", &v);
        if (s->dflt && s->type == 1) c->def_para = (int)(c->nsty - 1); /* the last default */
        if (s->dflt && s->type == 2) c->def_char = (int)(c->nsty - 1);
    }
    {
        size_t k;
        for (k = 0; k < c->nsty; k++) {
            int e = child_el(&c->sd, c->sty[k].el, NS_W, "basedOn");
            char *b = attr_dup(c, &c->sd, e, "val", &v);
            c->sty[k].base = style_by_id(c, b);
        }
    }
    ux_buf_free(&v);
}

/* python-docx get_style(id, type): the default of the type when missing */
static int get_style(const dx_ctx *c, const char *id, int type)
{
    int k = style_by_id(c, id);
    if (!id || k < 0 || c->sty[k].type != type) return type == 1 ? c->def_para : type == 2 ? c->def_char : -1;
    return k;
}

/* the paragraph's style: pPr/pStyle, else the default paragraph style */
static int para_style(dx_ctx *c, int p, ux_buf *v)
{
    int e = wpath(c->x, p, "pPr/pStyle");
    if (!c->nsty) return -1;
    if (e >= 0 && xd_attr(&c->x->x, e, "val", v) && v->p) {
        char id[128];
        snprintf(id, sizeof id, "%s", v->p);
        return get_style(c, id, 1);
    }
    return get_style(c, NULL, 1);
}

/* the style and its basedOn ancestors, while they are paragraph or
 * character styles (python-docx CharacterStyle and its subclasses) */
static int style_chain(const dx_ctx *c, int s, int *out)
{
    int n = 0;
    while (s >= 0 && n < MAX_STYLE_DEPTH && (c->sty[s].type == 1 || c->sty[s].type == 2 || c->sty[s].type == 3)) {
        out[n++] = s;
        s = c->sty[s].base;
    }
    return n;
}

/* -------------------------------------------------------------- numbering */

static void read_numbering(dx_ctx *c, const char *path)
{
    int root, el;
    size_t cn = 0, ca = 0;
    if (dom_load(c->p, &c->nd, path) || !c->nd.ok) return;
    root = c->nd.x.n[0].child;
    /* .//w:num and .//w:abstractNum, in document order */
    for (el = xd_walk(&c->nd.x, root, root); el >= 0; el = xd_walk(&c->nd.x, root, el)) {
        int **arr;
        size_t *n, *cap;
        if (is_el(&c->nd, el, NS_W, "num")) { arr = &c->nums; n = &c->nnums; cap = &cn; }
        else if (is_el(&c->nd, el, NS_W, "abstractNum")) { arr = &c->abss; n = &c->nabss; cap = &ca; }
        else continue;
        if (*n == *cap) {
            size_t nc = *cap ? *cap * 2 : 32;
            int *na = (int *)realloc(*arr, nc * sizeof *na);
            if (!na) { c->oom = 1; return; }
            *arr = na;
            *cap = nc;
        }
        (*arr)[(*n)++] = el;
    }
}

static int attr_is(const dx_dom *dm, int el, const char *name, const char *val, ux_buf *v)
{
    return xd_attr(&dm->x, el, name, v) && v->p && !strcmp(v->p, val);
}

static int find_num(dx_ctx *c, const char *id, ux_buf *v)
{
    size_t k;
    for (k = 0; k < c->nnums; k++)
        if (attr_is(&c->nd, c->nums[k], "numId", id, v)) return c->nums[k];
    return -1;
}

/* the w:lvl of a numbering instance's level and its w:startOverride */
static int num_level(dx_ctx *c, long numid, long ilvl, int *start_override)
{
    char ids[24], lv[24];
    ux_buf v;
    int num, k, depth, res = -1;
    char *seen[MAX_STYLE_DEPTH];
    int nseen = 0;
    *start_override = -1;
    if (!c->nd.ok) return -1;
    ux_buf_init(&v);
    snprintf(ids, sizeof ids, "%ld", numid);
    snprintf(lv, sizeof lv, "%ld", ilvl);
    num = find_num(c, ids, &v);
    if (num < 0) goto out;
    for (k = c->nd.x.n[num].child; k >= 0; k = c->nd.x.n[k].next)
        if (is_el(&c->nd, k, NS_W, "lvlOverride") && attr_is(&c->nd, k, "ilvl", lv, &v)) {
            int ov = child_el(&c->nd, k, NS_W, "lvl");
            *start_override = child_el(&c->nd, k, NS_W, "startOverride");
            if (ov >= 0) { res = ov; goto out; }
            break;
        }
    for (depth = 0; depth < MAX_STYLE_DEPTH; depth++) {
        int ae = child_el(&c->nd, num, NS_W, "abstractNumId"), abs = -1, link, s, e;
        char aid[64];
        size_t j;
        if (ae < 0 || !xd_attr(&c->nd.x, ae, "val", &v) || !v.p) goto out;
        snprintf(aid, sizeof aid, "%s", v.p);
        for (j = 0; j < (size_t)nseen; j++)
            if (!strcmp(seen[j], aid)) goto out;
        seen[nseen++] = ux_arena_strndup(&c->d->arena, aid, strlen(aid));
        if (!seen[nseen - 1]) goto out;
        for (j = 0; j < c->nabss; j++)
            if (attr_is(&c->nd, c->abss[j], "abstractNumId", aid, &v)) { abs = c->abss[j]; break; }
        if (abs < 0) goto out;
        for (k = c->nd.x.n[abs].child; k >= 0; k = c->nd.x.n[k].next)
            if (is_el(&c->nd, k, NS_W, "lvl") && attr_is(&c->nd, k, "ilvl", lv, &v)) { res = k; goto out; }
        link = child_el(&c->nd, abs, NS_W, "numStyleLink");
        if (link < 0 || !c->sd.ok || !xd_attr(&c->nd.x, link, "val", &v) || !v.p || !v.n) goto out;
        s = -1;
        { /* .//w:style[@w:styleId=...] in styles.xml */
            int r = c->sd.x.n[0].child, q;
            char sid[128];
            snprintf(sid, sizeof sid, "%s", v.p);
            for (q = xd_walk(&c->sd.x, r, r); q >= 0; q = xd_walk(&c->sd.x, r, q))
                if (is_el(&c->sd, q, NS_W, "style") && attr_is(&c->sd, q, "styleId", sid, &v)) { s = q; break; }
        }
        e = wpath(&c->sd, s, "pPr/numPr/numId");
        if (e < 0 || !xd_attr(&c->sd.x, e, "val", &v) || !v.p || !v.n) goto out;
        {
            char nid[64];
            snprintf(nid, sizeof nid, "%s", v.p);
            num = find_num(c, nid, &v);
        }
        if (num < 0) goto out;
    }
out:
    ux_buf_free(&v);
    return res;
}

/* the value of .//w:<name>@w:val in a level, NULL if none */
static const char *lvl_val(dx_ctx *c, int lvl, const char *name, ux_buf *v)
{
    int e = desc_el(&c->nd, lvl, NS_W, name);
    if (e < 0 || !xd_attr(&c->nd.x, e, "val", v)) return NULL;
    return v->p ? v->p : "";
}

static int lvl_num_fmt(dx_ctx *c, long numid, long ilvl, char *out, size_t cap)
{
    int so, lvl = num_level(c, numid, ilvl, &so);
    ux_buf v;
    const char *f;
    ux_buf_init(&v);
    f = lvl >= 0 ? lvl_val(c, lvl, "numFmt", &v) : NULL;
    if (f) snprintf(out, cap, "%s", f);
    ux_buf_free(&v);
    return f != NULL;
}

static long start_value(dx_ctx *c, long numid, long ilvl)
{
    int so, lvl = num_level(c, numid, ilvl, &so);
    ux_buf v;
    long r = 1, x;
    if (lvl < 0) return 1;
    ux_buf_init(&v);
    if (so >= 0 && xd_attr(&c->nd.x, so, "val", &v) && py_int(v.p, &x) && x >= 0 && x <= MAX_START_OVERRIDE) {
        ux_buf_free(&v);
        return x;
    }
    {
        const char *s = lvl_val(c, lvl, "start", &v);
        if (s && py_int(s, &x)) r = x;
    }
    ux_buf_free(&v);
    return r;
}

static const char *const visible_fmts[] = {
    "decimal", "lowerRoman", "upperRoman", "lowerLetter", "upperLetter", "decimalZero", "chineseCounting",
    "chineseCountingThousand", "chineseLegalSimplified", "ideographDigital", "ideographTraditional",
    "ideographZodiac", "japaneseCounting", "decimalFullWidth", "decimalEnclosedCircle", NULL};

static int in_set(const char *s, const char *const *set)
{
    if (!s) return 0;
    for (; *set; set++)
        if (!strcmp(s, *set)) return 1;
    return 0;
}

static int non_decimal(const char *f) { return f && strcmp(f, "decimal") && in_set(f, visible_fmts); }

static int visible_numbering(dx_ctx *c, long numid, long ilvl)
{
    char f[64];
    return lvl_num_fmt(c, numid, ilvl, f, sizeof f) && in_set(f, visible_fmts);
}

/* ----------------------------------------------------------- list markers */

static void put_cps(ux_buf *o, const uint32_t *set, size_t idx) { ux_utf8_put(o, set[idx]); }

static const uint32_t CJK_DIGITS[] = {0x4E00, 0x4E8C, 0x4E09, 0x56DB, 0x4E94, 0x516D, 0x4E03, 0x516B, 0x4E5D};
static const uint32_t LEGAL_DIGITS[] = {0x58F9, 0x8D30, 0x53C1, 0x8086, 0x4F0D, 0x9646, 0x67D2, 0x634C, 0x7396};
static const uint32_t STEMS[] = {0x7532, 0x4E59, 0x4E19, 0x4E01, 0x620A, 0x5DF1, 0x5E9A, 0x8F9B, 0x58EC, 0x7678};
static const uint32_t BRANCHES[] = {0x5B50, 0x4E11, 0x5BC5, 0x536F, 0x8FB0, 0x5DF3,
                                    0x5348, 0x672A, 0x7533, 0x9149, 0x620C, 0x4EA5};

static void put_long(ux_buf *o, long v) { ux_buf_printf(o, "%ld", v); }

static void positional(ux_buf *o, long v, uint32_t zero, const uint32_t *digits /* 1..9 */, int fullwidth)
{
    char s[32];
    size_t k;
    if (v < 0) { put_long(o, v); return; }
    snprintf(s, sizeof s, "%ld", v);
    for (k = 0; s[k]; k++) {
        int dgt = s[k] - '0';
        if (fullwidth) ux_utf8_put(o, 0xFF10 + (uint32_t)dgt);
        else if (!dgt) ux_utf8_put(o, zero);
        else put_cps(o, digits, (size_t)dgt - 1);
    }
}

static void sequence(ux_buf *o, long v, const uint32_t *set, long n, uint32_t base)
{
    if (v >= 1 && v <= n) {
        if (set) put_cps(o, set, (size_t)v - 1);
        else ux_utf8_put(o, base + (uint32_t)v - 1);
    } else {
        put_long(o, v);
    }
}

static void cn_grouped(ux_buf *o, long v, const uint32_t *digits, const uint32_t units[4], uint32_t myriad, uint32_t zero)
{
    char s[32];
    int n, k, pending = 0, any = 0;
    snprintf(s, sizeof s, "%ld", v);
    n = (int)strlen(s);
    for (k = 0; k < n; k++) {
        int power = n - 1 - k, dgt = s[k] - '0';
        if (!dgt) {
            pending = any;
        } else {
            if (pending) { ux_utf8_put(o, zero); pending = 0; }
            put_cps(o, digits, (size_t)dgt - 1);
            if (units[power % 4]) ux_utf8_put(o, units[power % 4]);
            any = 1;
        }
        if (power == 4) { ux_utf8_put(o, myriad); any = 1; }
    }
}

static void jp_group(ux_buf *o, long v, int explicit_one_thousand)
{
    static const struct { long u; uint32_t ch; } units[] = {{1000, 0x5343}, {100, 0x767E}, {10, 0x5341}};
    int k;
    for (k = 0; k < 3; k++) {
        long dgt = v / units[k].u;
        v %= units[k].u;
        if (!dgt) continue;
        if (dgt > 1 || (k == 0 && explicit_one_thousand)) put_cps(o, CJK_DIGITS, (size_t)dgt - 1);
        ux_utf8_put(o, units[k].ch);
    }
    if (v > 0) put_cps(o, CJK_DIGITS, (size_t)v - 1);
}

static int cjk_marker(ux_buf *o, long v, const char *f)
{
    static const uint32_t U_CN[4] = {0, 0x5341, 0x767E, 0x5343}, U_LG[4] = {0, 0x62FE, 0x4F70, 0x4EDF};
    if (!f || v < 0) return 0;
    if (!strcmp(f, "chineseCounting")) {
        if (v >= 100 || v == 0) positional(o, v, 0x25CB, CJK_DIGITS, 0);
        else {
            long tens = v / 10, ones = v % 10;
            if (tens > 0) {
                if (tens != 1) put_cps(o, CJK_DIGITS, (size_t)tens - 1);
                ux_utf8_put(o, 0x5341);
            }
            if (ones > 0) put_cps(o, CJK_DIGITS, (size_t)ones - 1);
        }
    } else if (!strcmp(f, "chineseCountingThousand")) {
        if (v == 0) ux_utf8_put(o, 0x3007);
        else if (v >= 1000000) {}
        else if (v >= 10 && v <= 19) {
            ux_utf8_put(o, 0x5341);
            if (v > 10) put_cps(o, CJK_DIGITS, (size_t)v - 11);
        } else cn_grouped(o, v, CJK_DIGITS, U_CN, 0x4E07, 0x3007);
    } else if (!strcmp(f, "chineseLegalSimplified")) {
        if (v == 0) ux_utf8_put(o, 0x96F6);
        else if (v < 1000000) cn_grouped(o, v, LEGAL_DIGITS, U_LG, 0x842C, 0x96F6);
    } else if (!strcmp(f, "ideographDigital")) {
        positional(o, v, 0x3007, CJK_DIGITS, 0);
    } else if (!strcmp(f, "ideographTraditional")) {
        sequence(o, v, STEMS, 10, 0);
    } else if (!strcmp(f, "ideographZodiac")) {
        sequence(o, v, BRANCHES, 12, 0);
    } else if (!strcmp(f, "japaneseCounting")) {
        if (v == 0) ux_utf8_put(o, 0x3007);
        else if (v < 1000000) {
            long my = v / 10000, rest = v % 10000;
            if (my > 0) {
                if (my == 1) put_cps(o, CJK_DIGITS, 0);
                else jp_group(o, my, 0);
                ux_utf8_put(o, 0x4E07);
            }
            if (rest > 0) jp_group(o, rest, my > 0);
        }
    } else if (!strcmp(f, "decimalFullWidth")) {
        positional(o, v, 0, NULL, 1);
    } else if (!strcmp(f, "decimalEnclosedCircle")) {
        sequence(o, v, NULL, 20, 0x2460);
    } else {
        return 0;
    }
    return 1;
}

/* docling's _format_enum_counter */
static void format_counter(ux_buf *o, long v, const char *f)
{
    if (cjk_marker(o, v, f)) return;
    if (f && (!strcmp(f, "lowerLetter") || !strcmp(f, "upperLetter"))) {
        long k, reps;
        if (v <= 0) { put_long(o, v); return; }
        reps = (v - 1) / 26 + 1;
        if (reps > 1000) reps = 1000;
        for (k = 0; k < reps; k++) ux_buf_putc(o, (char)((f[0] == 'l' ? 'a' : 'A') + (v - 1) % 26));
        return;
    }
    if (f && (!strcmp(f, "lowerRoman") || !strcmp(f, "upperRoman"))) {
        static const struct { long v; const char *s; } rn[] = {
            {1000, "M"}, {900, "CM"}, {500, "D"}, {400, "CD"}, {100, "C"}, {90, "XC"}, {50, "L"},
            {40, "XL"}, {10, "X"}, {9, "IX"}, {5, "V"}, {4, "IV"}, {1, "I"}};
        size_t k, from = o->n;
        long r = v;
        if (v <= 0) { put_long(o, v); return; }
        for (k = 0; k < sizeof rn / sizeof rn[0]; k++)
            while (r >= rn[k].v) { ux_buf_puts(o, rn[k].s); r -= rn[k].v; }
        if (f[0] == 'l' && o->p)
            for (k = from; k < o->n; k++) o->p[k] = (char)tolower((unsigned char)o->p[k]);
        return;
    }
    if (f && !strcmp(f, "decimalZero")) { ux_buf_printf(o, "%02ld", v); return; }
    put_long(o, v);
}

static long *counter_ref(dx_ctx *c, dx_cnt **arr, size_t *n, size_t *cap, long numid, long ilvl, int add)
{
    size_t k;
    for (k = 0; k < *n; k++)
        if ((*arr)[k].numid == numid && (*arr)[k].ilvl == ilvl) return &(*arr)[k].val;
    if (!add) return NULL;
    if (*n == *cap) {
        size_t nc = *cap ? *cap * 2 : 16;
        dx_cnt *na = (dx_cnt *)realloc(*arr, nc * sizeof *na);
        if (!na) { c->oom = 1; return NULL; }
        *arr = na;
        *cap = nc;
    }
    (*arr)[*n].numid = numid;
    (*arr)[*n].ilvl = ilvl;
    (*arr)[*n].val = 0;
    return &(*arr)[(*n)++].val;
}

static long *cnt(dx_ctx *c, long numid, long ilvl, int add) { return counter_ref(c, &c->cnt, &c->ncnt, &c->ccnt, numid, ilvl, add); }

/* _get_list_counter: advance the level and clear the deeper ones */
static long list_counter(dx_ctx *c, long numid, long ilvl)
{
    long *v = cnt(c, numid, ilvl, 0), r;
    size_t k;
    if (!v) {
        long s = start_value(c, numid, ilvl);
        if (!(v = cnt(c, numid, ilvl, 1))) return 0;
        *v = s - 1;
    }
    r = ++*v;
    for (k = 0; k < c->ncnt; k++)
        if (c->cnt[k].numid == numid && c->cnt[k].ilvl > ilvl) c->cnt[k].val = 0;
    return r;
}

static int started(dx_ctx *c, long numid)
{
    size_t k;
    for (k = 0; k < c->nstarted; k++)
        if (c->started[k] == numid) return 1;
    return 0;
}

static void start_numid(dx_ctx *c, long numid)
{
    if (started(c, numid)) return;
    if (c->nstarted == c->cstarted) {
        size_t nc = c->cstarted ? c->cstarted * 2 : 16;
        long *ns = (long *)realloc(c->started, nc * sizeof *ns);
        if (!ns) { c->oom = 1; return; }
        c->started = ns;
        c->cstarted = nc;
    }
    c->started[c->nstarted++] = numid;
}

/* the counter of level k for a marker: its value, else its start value */
static long counter_or_start(dx_ctx *c, dx_cnt *arr, size_t n, long numid, long k)
{
    size_t j;
    for (j = 0; j < n; j++)
        if (arr[j].numid == numid && arr[j].ilvl == k) return arr[j].val;
    return start_value(c, numid, k);
}

static int lvl_text_of(dx_ctx *c, int lvl, int direct, ux_buf *out)
{
    int e = direct ? child_el(&c->nd, lvl, NS_W, "lvlText") : desc_el(&c->nd, lvl, NS_W, "lvlText");
    ux_buf_reset(out);
    if (e < 0 || !xd_attr(&c->nd.x, e, "val", out)) return 0;
    return 1;
}

/* the text without its %N placeholders (any digits), stripped of " .)(:[]" */
static int literal_text(const char *s, int single_digit, int *alpha)
{
    size_t k, n = strlen(s), a = 0, b;
    char *t = (char *)malloc(n + 1);
    int r;
    if (!t) return 0;
    if (alpha) *alpha = 0;
    for (k = 0, b = 0; k < n; k++) {
        if (s[k] == '%' && k + 1 < n && s[k + 1] >= (single_digit ? '1' : '0') && s[k + 1] <= '9') {
            k++;
            if (!single_digit)
                while (k + 1 < n && s[k + 1] >= '0' && s[k + 1] <= '9') k++;
            continue;
        }
        t[b++] = s[k];
        if (alpha && isalpha((unsigned char)s[k])) *alpha = 1;
    }
    while (a < b && strchr(" .)(:[]", t[a])) a++;
    while (b > a && strchr(" .)(:[]", t[b - 1])) b--;
    r = b > a;
    free(t);
    return r;
}

/* _build_enum_marker */
static void enum_marker(dx_ctx *c, long numid, long ilvl, ux_buf *o)
{
    int so, lvl = num_level(c, numid, ilvl, &so);
    ux_buf lt, v;
    char fmt[64];
    int has_fmt = 0;
    long k;
    ux_buf_init(&lt);
    ux_buf_init(&v);
    ux_buf_reset(o);
    if (lvl >= 0) {
        const char *f = lvl_val(c, lvl, "numFmt", &v);
        if (f) { snprintf(fmt, sizeof fmt, "%s", f); has_fmt = 1; }
        lvl_text_of(c, lvl, 0, &lt);
    }
    if (lt.p && lt.n && strchr(lt.p, '%')) {
        const char *s = lt.p;
        int has_ph = 0;
        size_t i;
        for (i = 0; s[i]; i++)
            if (s[i] == '%' && s[i + 1] >= '0' && s[i + 1] <= '9') has_ph = 1;
        if (has_ph && (literal_text(s, 0, NULL) || (has_fmt && non_decimal(fmt)))) {
            for (i = 0; s[i];) {
                if (s[i] == '%' && s[i + 1] >= '0' && s[i + 1] <= '9') {
                    long idx = 0;
                    char f2[64];
                    int hf;
                    i++;
                    while (s[i] >= '0' && s[i] <= '9') {
                        if (idx < 100000) idx = idx * 10 + (s[i] - '0');
                        i++;
                    }
                    idx -= 1;
                    if (idx == ilvl) { hf = has_fmt; if (hf) snprintf(f2, sizeof f2, "%s", fmt); }
                    else hf = lvl_num_fmt(c, numid, idx, f2, sizeof f2);
                    format_counter(o, counter_or_start(c, c->cnt, c->ncnt, numid, idx), hf ? f2 : NULL);
                } else {
                    ux_buf_putc(o, s[i++]);
                }
            }
            goto done;
        }
    }
    for (k = 0; k <= ilvl && k < 64; k++) {
        char f2[64];
        int hf = lvl_num_fmt(c, numid, k, f2, sizeof f2);
        format_counter(o, counter_or_start(c, c->cnt, c->ncnt, numid, k), hf ? f2 : NULL);
        ux_buf_putc(o, '.');
    }
done:
    ux_buf_free(&lt);
    ux_buf_free(&v);
}

/* _build_heading_marker: 0 for None */
static int heading_marker(dx_ctx *c, long numid, long ilvl, ux_buf *o)
{
    int so, lvl = num_level(c, numid, ilvl, &so), in_order = 1, all_decimal = 1, nref = 0;
    ux_buf lt;
    const char *s;
    size_t i;
    if (lvl < 0) return 0;
    ux_buf_init(&lt);
    lvl_text_of(c, lvl, 1, &lt);
    s = lt.p ? lt.p : "";
    for (i = 0; s[i]; i++)
        if (s[i] == '%' && s[i + 1] >= '1' && s[i + 1] <= '9') {
            char f[64];
            int l = s[i + 1] - '1';
            if (l != nref) in_order = 0;
            nref++;
            if (lvl_num_fmt(c, numid, l, f, sizeof f) && non_decimal(f)) all_decimal = 0;
        }
    if (nref != ilvl + 1) in_order = 0;
    if (!literal_text(s, 1, NULL) && in_order && all_decimal) { ux_buf_free(&lt); return 0; }
    ux_buf_reset(o);
    for (i = 0; s[i];) {
        if (s[i] == '%' && s[i + 1] >= '1' && s[i + 1] <= '9') {
            char f[64];
            int l = s[i + 1] - '1', hf = lvl_num_fmt(c, numid, l, f, sizeof f);
            if (!(hf && (!strcmp(f, "none") || !strcmp(f, "bullet"))))
                format_counter(o, counter_or_start(c, c->hcnt, c->nhcnt, numid, l), hf ? f : NULL);
            i += 2;
        } else {
            ux_buf_putc(o, s[i++]);
        }
    }
    {
        size_t a, l;
        py_strip(o->p ? o->p : "", o->n, &a, &l, 1, 1);
        memmove(o->p, o->p + a, l);
        o->n = l;
        if (o->p) o->p[l] = '\0';
    }
    ux_buf_free(&lt);
    return 1;
}

/* ------------------------------------------------------- runs and content */

static const uint16_t SYMBOL_TO_UNICODE[256] = {
0, 0, 0, 0, 0, 0, 0, 0,
0, 0, 0, 0, 0, 0, 0, 0,
0, 0, 0, 0, 0, 0, 0, 0,
0, 0, 0, 0, 0, 0, 0, 0,
0x0020, 0x0021, 0x2200, 0x0023, 0x2203, 0x0025, 0x0026, 0x220B,
0x0028, 0x0029, 0x2217, 0x002B, 0x002C, 0x2212, 0x002E, 0x002F,
0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,
0x2245, 0x0391, 0x0392, 0x03A7, 0x0394, 0x0395, 0x03A6, 0x0393,
0x0397, 0x0399, 0x03D1, 0x039A, 0x039B, 0x039C, 0x039D, 0x039F,
0x03A0, 0x0398, 0x03A1, 0x03A3, 0x03A4, 0x03A5, 0x03C2, 0x03A9,
0x039E, 0x03A8, 0x0396, 0x005B, 0x2234, 0x005D, 0x22A5, 0x005F,
0, 0x03B1, 0x03B2, 0x03C7, 0x03B4, 0x03B5, 0x03C6, 0x03B3,
0x03B7, 0x03B9, 0x03D5, 0x03BA, 0x03BB, 0x03BC, 0x03BD, 0x03BF,
0x03C0, 0x03B8, 0x03C1, 0x03C3, 0x03C4, 0x03C5, 0x03D6, 0x03C9,
0x03BE, 0x03C8, 0x03B6, 0x007B, 0x007C, 0x007D, 0x223C, 0,
0, 0, 0, 0, 0, 0, 0, 0,
0, 0, 0, 0, 0, 0, 0, 0,
0, 0, 0, 0, 0, 0, 0, 0,
0, 0, 0, 0, 0, 0, 0, 0,
0x20AC, 0x03D2, 0x2032, 0x2264, 0x2044, 0x221E, 0x0192, 0x2663,
0x2666, 0x2665, 0x2660, 0x2194, 0x2190, 0x2191, 0x2192, 0x2193,
0x00B0, 0x00B1, 0x2033, 0x2265, 0x00D7, 0x221D, 0x2202, 0x2022,
0x00F7, 0x2260, 0x2261, 0x2248, 0x2026, 0, 0, 0x21B5,
0x2135, 0x2111, 0x211C, 0x2118, 0x2297, 0x2295, 0x2205, 0x2229,
0x222A, 0x2283, 0x2287, 0x2284, 0x2282, 0x2286, 0x2208, 0x2209,
0x2220, 0x2207, 0x00AE, 0x00A9, 0x2122, 0x220F, 0x221A, 0x22C5,
0x00AC, 0x2227, 0x2228, 0x21D4, 0x21D0, 0x21D1, 0x21D2, 0x21D3,
0x25CA, 0x2329, 0x00AE, 0x00A9, 0x2122, 0x2211, 0, 0,
0, 0, 0, 0, 0, 0, 0, 0,
0, 0x232A, 0x222B, 0x2320, 0, 0x2321, 0, 0,
0, 0, 0, 0, 0, 0, 0, 0
};

static uint32_t map_symbol(uint32_t cp)
{
    uint32_t k = cp;
    if (k >= 0xF000 && k <= 0xF0FF) k -= 0xF000;
    if (k < 256 && SYMBOL_TO_UNICODE[k]) return SYMBOL_TO_UNICODE[k];
    return cp;
}

static int is_symbol_font(const char *f)
{
    size_t a, l;
    if (!f) return 0;
    py_strip(f, strlen(f), &a, &l, 1, 1);
    if (l != 6) return 0;
    for (l = 0; l < 6; l++)
        if (tolower((unsigned char)f[a + l]) != "symbol"[l]) return 0;
    return 1;
}

static int rpr_of(const dx_ctx *c, int r) { return child_el(c->x, r, NS_W, "rPr"); }

static const char *run_font(dx_ctx *c, int r, ux_buf *v)
{
    int f = child_el(c->x, rpr_of(c, r), NS_W, "rFonts");
    if (f < 0 || !xd_attr(&c->x->x, f, "ascii", v)) return NULL;
    return v->p ? v->p : "";
}

/* _get_run_text: Run.text and the w:sym characters, Symbol font mapped */
static void run_text(dx_ctx *c, int r, ux_buf *o)
{
    ux_buf v;
    int k, sym;
    ux_buf_init(&v);
    sym = is_symbol_font(run_font(c, r, &v));
    for (k = c->x->x.n[r].child; k >= 0; k = c->x->x.n[k].next) {
        if (c->x->ns[k] != NS_W) continue;
        if (xd_is(&c->x->x, k, "t")) {
            size_t n;
            const char *s = xd_text(&c->x->x, k, &n);
            if (!sym) ux_buf_put(o, s, n);
            else {
                size_t i = 0;
                while (i < n) {
                    uint32_t cp;
                    size_t l = ux_utf8_next((const uint8_t *)s + i, n - i, &cp);
                    if (!l) break;
                    ux_utf8_put(o, map_symbol(cp));
                    i += l;
                }
            }
        } else if (xd_is(&c->x->x, k, "br")) {
            if (!xd_attr(&c->x->x, k, "type", &v) || (v.p && !strcmp(v.p, "textWrapping"))) ux_buf_putc(o, '\n');
        } else if (xd_is(&c->x->x, k, "cr")) {
            ux_buf_putc(o, '\n');
        } else if (xd_is(&c->x->x, k, "noBreakHyphen")) {
            ux_buf_putc(o, '-');
        } else if (xd_is(&c->x->x, k, "tab") || xd_is(&c->x->x, k, "ptab")) {
            ux_buf_putc(o, '\t');
        } else if (xd_is(&c->x->x, k, "sym")) {
            char *end;
            unsigned long cp;
            if (!xd_attr(&c->x->x, k, "char", &v) || !v.p || !v.n) continue;
            cp = strtoul(v.p, &end, 16);
            if (*end || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) continue;
            if (xd_attr(&c->x->x, k, "font", &v) && is_symbol_font(v.p)) cp = map_symbol((uint32_t)cp);
            ux_utf8_put(o, (uint32_t)cp);
        }
    }
    ux_buf_free(&v);
}

/* python-docx Run.text (no w:sym) */
static void run_text_plain(dx_ctx *c, int r, ux_buf *o)
{
    int k;
    ux_buf v;
    ux_buf_init(&v);
    for (k = c->x->x.n[r].child; k >= 0; k = c->x->x.n[k].next) {
        if (c->x->ns[k] != NS_W) continue;
        if (xd_is(&c->x->x, k, "t")) {
            size_t n;
            const char *s = xd_text(&c->x->x, k, &n);
            ux_buf_put(o, s, n);
        } else if (xd_is(&c->x->x, k, "br")) {
            if (!xd_attr(&c->x->x, k, "type", &v) || (v.p && !strcmp(v.p, "textWrapping"))) ux_buf_putc(o, '\n');
        } else if (xd_is(&c->x->x, k, "cr")) ux_buf_putc(o, '\n');
        else if (xd_is(&c->x->x, k, "noBreakHyphen")) ux_buf_putc(o, '-');
        else if (xd_is(&c->x->x, k, "tab") || xd_is(&c->x->x, k, "ptab")) ux_buf_putc(o, '\t');
    }
    ux_buf_free(&v);
}

/* python-docx Paragraph.text: the w:r and w:hyperlink children */
static void para_text_plain(dx_ctx *c, int p, ux_buf *o)
{
    int k, r;
    for (k = c->x->x.n[p].child; k >= 0; k = c->x->x.n[k].next) {
        if (is_el(c->x, k, NS_W, "r")) run_text_plain(c, k, o);
        else if (is_el(c->x, k, NS_W, "hyperlink"))
            for (r = c->x->x.n[k].child; r >= 0; r = c->x->x.n[r].next)
                if (is_el(c->x, r, NS_W, "r")) run_text_plain(c, r, o);
    }
}

/* _is_hidden_run: the run, its character style chain, the paragraph's style chain */
static int hidden_run(dx_ctx *c, int r, const int *pchain, int npc)
{
    ux_buf v;
    int h, k, chain[MAX_STYLE_DEPTH], n, rs;
    ux_buf_init(&v);
    h = tri(c->x, rpr_of(c, r), "vanish", &v);
    if (h < 0) {
        char id[128];
        rs = child_el(c->x, rpr_of(c, r), NS_W, "rStyle");
        if (rs >= 0 && xd_attr(&c->x->x, rs, "val", &v) && v.p) {
            snprintf(id, sizeof id, "%s", v.p);
            n = style_chain(c, get_style(c, id, 2), chain);
        } else {
            n = style_chain(c, get_style(c, NULL, 2), chain);
        }
        for (k = 0; k < n && h < 0; k++) h = c->sty[chain[k]].hidden;
        for (k = 0; k < npc && h < 0; k++) h = c->sty[pchain[k]].hidden;
    }
    ux_buf_free(&v);
    return h > 0;
}

/* _is_hidden_paragraph */
static int hidden_para(dx_ctx *c, int p, const int *pchain, int npc)
{
    int k, any = 0;
    if (!c->uses_hidden || desc_el(c->x, p, NS_M, "oMath") >= 0) return 0;
    for (k = xd_walk(&c->x->x, p, p); k >= 0; k = xd_walk(&c->x->x, p, k)) {
        if (!is_el(c->x, k, NS_W, "r") || child_el(c->x, k, NS_W, "t") < 0) continue;
        if (!hidden_run(c, k, pchain, npc)) return 0;
        any = 1;
    }
    return any;
}

/* _get_format_from_run: UX_F_* | UX_F_FMT. With p < 0 only the run counts. */
static unsigned run_format(dx_ctx *c, int r, int p, const int *pchain, int npc)
{
    ux_buf v;
    unsigned f = UX_F_FMT;
    int rpr = rpr_of(c, r), b, e, k;
    ux_buf_init(&v);
    b = tri(c->x, rpr, "b", &v);
    if (b <= 0) {
        b = 0;
        for (k = xd_walk(&c->x->x, r, r); k >= 0 && !b; k = xd_walk(&c->x->x, r, k))
            if (is_el(c->x, k, NS_W, "b") && !(xd_attr(&c->x->x, k, "val", &v) && v.p && (!strcmp(v.p, "0") || !strcmp(v.p, "false"))))
                b = 1;
        if (!b && p >= 0) {
            int pb = wpath(c->x, p, "pPr/rPr");
            for (k = pb >= 0 ? c->x->x.n[pb].child : -1; k >= 0 && !b; k = c->x->x.n[k].next)
                if (is_el(c->x, k, NS_W, "b") && !(xd_attr(&c->x->x, k, "val", &v) && v.p && (!strcmp(v.p, "0") || !strcmp(v.p, "false"))))
                    b = 1;
            for (k = 0; k < npc && !b; k++) b = c->sty[pchain[k]].bold > 0;
        }
    }
    if (b) f |= UX_F_BOLD;
    if (tri(c->x, rpr, "i", &v) > 0) f |= UX_F_ITALIC;
    if (tri(c->x, rpr, "strike", &v) > 0) f |= UX_F_STRIKE;
    e = child_el(c->x, rpr, NS_W, "u");
    if (e >= 0 && xd_attr(&c->x->x, e, "val", &v) && v.p && strcmp(v.p, "none")) f |= UX_F_UNDERLINE;
    e = child_el(c->x, rpr, NS_W, "vertAlign");
    if (e >= 0 && xd_attr(&c->x->x, e, "val", &v) && v.p) {
        if (!strcmp(v.p, "subscript")) f |= UX_F_SUB;
        else if (!strcmp(v.p, "superscript")) f |= UX_F_SUP;
    }
    ux_buf_free(&v);
    return f;
}

/* a piece of paragraph content: a run, a link or a content control */
typedef struct {
    size_t   off, len; /* in the text buffer */
    unsigned fmt;      /* 0: no formatting (None) */
    char    *href;     /* NULL: none */
} dx_piece;

typedef struct {
    ux_buf    text;
    dx_piece *v;
    size_t    n, cap;
} dx_content;

static void content_init(dx_content *ct) { memset(ct, 0, sizeof *ct); ux_buf_init(&ct->text); }
static void content_free(dx_content *ct) { ux_buf_free(&ct->text); free(ct->v); memset(ct, 0, sizeof *ct); }

static int content_add(dx_content *ct, size_t off, unsigned fmt, char *href)
{
    if (ct->n == ct->cap) {
        size_t nc = ct->cap ? ct->cap * 2 : 8;
        dx_piece *nv = (dx_piece *)realloc(ct->v, nc * sizeof *nv);
        if (!nv) return -1;
        ct->v = nv;
        ct->cap = nc;
    }
    ct->v[ct->n].off = off;
    ct->v[ct->n].len = ct->text.n - off;
    ct->v[ct->n].fmt = fmt;
    ct->v[ct->n].href = href;
    ct->n++;
    return 0;
}

/* _get_hyperlink_target: the address and #anchor, NULL when there is none */
static char *link_target(dx_ctx *c, int h, ux_buf *v)
{
    const ox_rel *rel;
    char *addr;
    ux_buf o;
    if (!xd_pattr(&c->x->x, h, "id", v) || !v->p) return NULL;
    rel = ox_rel_by_id(c->rels, c->nrels, v->p);
    if (!rel) return NULL;
    addr = rel->raw ? rel->raw : rel->target;
    if (!addr || !*addr) return NULL;
    ux_buf_init(&o);
    ux_buf_puts(&o, addr);
    if (xd_attr(&c->x->x, h, "anchor", v) && v->p && v->n) {
        ux_buf_putc(&o, '#');
        ux_buf_put(&o, v->p, v->n);
    }
    addr = ux_arena_strndup(&c->d->arena, o.p ? o.p : "", o.n);
    ux_buf_free(&o);
    return addr;
}

/* the runs under a wrapper, looking through smartTag, customXml, ins, fldSimple */
static void unwrap_kids(dx_ctx *c, int node, int *out, size_t *n, size_t cap)
{
    int k;
    for (k = c->x->x.n[node].child; k >= 0; k = c->x->x.n[k].next) {
        if (c->x->ns[k] == NS_W && (xd_is(&c->x->x, k, "smartTag") || xd_is(&c->x->x, k, "customXml") ||
                                    xd_is(&c->x->x, k, "ins") || xd_is(&c->x->x, k, "fldSimple"))) {
            unwrap_kids(c, k, out, n, cap);
        } else if (*n < cap) {
            out[(*n)++] = k;
        }
    }
}

/* _iter_paragraph_content */
static int para_content(dx_ctx *c, int p, int with_format, const int *pchain, int npc, dx_content *ct)
{
    size_t nk = 0, i, cap = c->x->x.count;
    int *kids = (int *)malloc((cap ? cap : 1) * sizeof *kids);
    int show_all;
    ux_buf v;
    if (!kids) return -1;
    ux_buf_init(&v);
    show_all = !c->uses_hidden || hidden_para(c, p, pchain, npc);
    unwrap_kids(c, p, kids, &nk, cap);
    for (i = 0; i < nk; i++) {
        int k = kids[i];
        size_t off = ct->text.n;
        if (c->x->ns[k] != NS_W) continue;
        if (xd_is(&c->x->x, k, "sdt")) { /* .//w:sdtContent//w:r: the shown runs, their w:t only */
            int r, first = -1;
            for (r = xd_walk(&c->x->x, k, k); r >= 0; r = xd_walk(&c->x->x, k, r)) {
                int t;
                if (!is_el(c->x, r, NS_W, "r") || !anc_below(c->x, r, k, NS_W, "sdtContent") ||
                    (!show_all && hidden_run(c, r, pchain, npc)))
                    continue;
                if (first < 0) first = r;
                for (t = c->x->x.n[r].child; t >= 0; t = c->x->x.n[t].next)
                    if (is_el(c->x, t, NS_W, "t")) {
                        size_t tn;
                        const char *ts = xd_text(&c->x->x, t, &tn);
                        ux_buf_put(&ct->text, ts, tn);
                    }
            }
            if (ct->text.n == off) continue;
            if (content_add(ct, off, with_format && first >= 0 ? run_format(c, first, p, pchain, npc) : 0, NULL)) goto oom;
            continue;
        }
        if (xd_is(&c->x->x, k, "r")) {
            if (!show_all && hidden_run(c, k, pchain, npc)) continue;
            run_text(c, k, &ct->text);
            if (content_add(ct, off, with_format ? run_format(c, k, p, pchain, npc) : 0, NULL)) goto oom;
        } else if (xd_is(&c->x->x, k, "hyperlink")) {
            int sub[512];
            size_t ns = 0, j;
            int all = 0, first = -1;
            unwrap_kids(c, k, sub, &ns, sizeof sub / sizeof sub[0]);
            for (j = 0; j < ns; j++) {
                if (!is_el(c->x, sub[j], NS_W, "r")) continue;
                all++;
                if (!show_all && hidden_run(c, sub[j], pchain, npc)) continue;
                if (first < 0) first = sub[j];
                run_text(c, sub[j], &ct->text);
            }
            if (all && first < 0) continue; /* a fully hidden link */
            if (content_add(ct, off, with_format && first >= 0 ? run_format(c, first, p, pchain, npc) : 0,
                            with_format ? link_target(c, k, &v) : NULL))
                goto oom;
        }
    }
    free(kids);
    ux_buf_free(&v);
    return ct->text.oom ? -1 : 0;
oom:
    free(kids);
    ux_buf_free(&v);
    return -1;
}

/* --------------------------------------------------------------- elements */

/* _get_paragraph_elements: runs grouped by formatting, links alone, edges trimmed */
static int para_elements(const dx_content *ct, dx_content *el)
{
    size_t k, gstart = 0;
    unsigned prev = 0;
    int have = 0;
    ux_buf_reset(&el->text);
    el->n = 0;
    if (py_blank(ct->text.p ? ct->text.p : "", ct->text.n)) {
        return content_add(el, 0, 0, NULL);
    }
    for (k = 0; k < ct->n; k++) {
        const dx_piece *pc = &ct->v[k];
        const char *t = ct->text.p + pc->off;
        int nonblank = !py_blank(t, pc->len);
        if ((nonblank && pc->fmt != prev) || pc->href) {
            if (el->text.n > gstart && content_add(el, gstart, prev, NULL)) return -1;
            gstart = el->text.n;
            if (pc->href) {
                ux_buf_put(&el->text, t, pc->len);
                if (content_add(el, gstart, pc->fmt, pc->href)) return -1;
                gstart = el->text.n;
                continue;
            }
            prev = pc->fmt;
        }
        ux_buf_put(&el->text, t, pc->len);
        have = 1;
    }
    (void)have;
    if (el->text.n > gstart && content_add(el, gstart, prev, NULL)) return -1;
    { /* trim_run_edges */
        size_t a = 0, b = el->n, j, o = 0;
        while (a < b) {
            size_t st, ln;
            py_strip(el->text.p + el->v[a].off, el->v[a].len, &st, &ln, 1, 0);
            if (ln) { el->v[a].off += st; el->v[a].len = ln; break; }
            a++;
        }
        while (b > a) {
            size_t st, ln;
            py_strip(el->text.p + el->v[b - 1].off, el->v[b - 1].len, &st, &ln, 0, 1);
            if (ln) { el->v[b - 1].len = ln; break; }
            b--;
        }
        for (j = a; j < b; j++)
            if (el->v[j].len) el->v[o++] = el->v[j];
        el->n = o;
    }
    return el->text.oom ? -1 : 0;
}

/* the text of the content */
static const char *ct_text(const dx_content *ct, size_t *n)
{
    *n = ct->text.n;
    return ct->text.p ? ct->text.p : "";
}

/* -------------------------------------------------------------- labels */

static int split_text_number(const char *s, char *a, char *b, size_t cap)
{
    /* re.match(r"(\D+)(\d+)$|^(\d+)(\D+)") */
    size_t n = strlen(s), k;
    if (!n || n >= cap) return 0;
    if (!isdigit((unsigned char)s[0])) {
        for (k = n; k > 0 && isdigit((unsigned char)s[k - 1]); k--) {}
        if (k == n || k == 0) return 0;
        for (size_t j = 0; j < k; j++)
            if (isdigit((unsigned char)s[j])) goto other;
        memcpy(a, s, k); a[k] = '\0';
        memcpy(b, s + k, n - k); b[n - k] = '\0';
        return 1;
    }
other:
    if (isdigit((unsigned char)s[0])) {
        for (k = 0; k < n && isdigit((unsigned char)s[k]); k++) {}
        if (k == n) return 0;
        {
            size_t j;
            for (j = k; j < n; j++)
                if (isdigit((unsigned char)s[j])) return 0;
        }
        memcpy(a, s, k); a[k] = '\0';
        memcpy(b, s + k, n - k); b[n - k] = '\0';
        return 1;
    }
    return 0;
}

static int is_heading_word(const char *s)
{
    size_t a, l;
    py_strip(s, strlen(s), &a, &l, 1, 1);
    if (l != 7) return 0;
    for (l = 0; l < 7; l++)
        if (tolower((unsigned char)s[a + l]) != "heading"[l]) return 0;
    return 1;
}

/* _get_heading_and_level */
static void heading_and_level(const char *style_label, char *label, size_t cap, long *level)
{
    char a[256], b[256];
    if (split_text_number(style_label, a, b, sizeof a)) {
        const char *p0 = strcmp(a, b) <= 0 ? a : b, *p1 = strcmp(a, b) <= 0 ? b : a;
        long lv = 0, x;
        label[0] = '\0';
        if (is_heading_word(p0)) { snprintf(label, cap, "Heading"); lv = py_int(p1, &x) ? x : NONE; }
        if (is_heading_word(p1)) { snprintf(label, cap, "Heading"); lv = py_int(p0, &x) ? x : NONE; }
        if (lv != NONE) lv = lv < 1 ? 1 : lv > MAX_HEADING ? MAX_HEADING : lv;
        *level = lv;
        return;
    }
    snprintf(label, cap, "%s", style_label);
    *level = NONE;
}

static long outline_of(dx_ctx *c, const dx_dom *dm, int el, int descendant, ux_buf *v)
{
    int e = descendant ? desc_el(dm, el, NS_W, "outlineLvl") : wpath(dm, el, "pPr/outlineLvl");
    long x;
    if (e < 0 || !xd_attr(&dm->x, e, "val", v) || !v->p || !py_int(v->p, &x)) return NONE;
    (void)c;
    return x + 1;
}

static int is_code_style(const dx_ctx *c, const int *chain, int n)
{
    static const char *const names[] = {"source code", "code", "code block", "code listing", "html preformatted",
                                        "preformatted text", "preformatted", "verbatim", NULL};
    static const char *const ids[] = {"sourcecode", "source_code", "code", "codeblock", "codelisting",
                                      "htmlpreformatted", "preformattedtext", "preformatted", "verbatim", NULL};
    int k;
    for (k = 0; k < n; k++) {
        const dx_sty *s = &c->sty[chain[k]];
        const char *const *q;
        char buf[256];
        size_t a, l, i;
        for (q = names; *q; q++) {
            py_strip(s->name ? s->name : "", s->name ? strlen(s->name) : 0, &a, &l, 1, 1);
            if (l < sizeof buf) {
                for (i = 0; i < l; i++) buf[i] = (char)tolower((unsigned char)s->name[a + i]);
                buf[l] = '\0';
                if (!strcmp(buf, *q)) return 1;
            }
        }
        for (q = ids; *q; q++) {
            py_strip(s->id ? s->id : "", s->id ? strlen(s->id) : 0, &a, &l, 1, 1);
            if (l < sizeof buf) {
                for (i = 0; i < l; i++) buf[i] = (char)tolower((unsigned char)s->id[a + i]);
                buf[l] = '\0';
                if (!strcmp(buf, *q)) return 1;
            }
        }
    }
    return 0;
}

static int u_space(char ch) { return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v'; }

/* _CODE_CALL_PATTERN */
static int code_call(const char *s, size_t n)
{
    static const char *set = "0123456789,._='\"";
    size_t i;
    for (i = 0; i + 1 < n; i++) {
        size_t j, k;
        if (!(isalpha((unsigned char)s[i]) || s[i] == '_') || s[i + 1] != '(') continue;
        j = i + 2;
        for (k = j; k < n && u_space(s[k]); k++) {}
        if (k < n && s[k] == ')') return 1;
        for (k = j; k < n && k - j < 200 && s[k] != ')' && !strchr(set, s[k]); k++) {}
        if (k < n && s[k] && strchr(set, s[k])) {
            size_t m;
            for (m = k + 1; m < n && m - (k + 1) <= 200 && s[m] != ')'; m++) {}
            if (m < n && s[m] == ')' && m - (k + 1) <= 200) return 1;
        }
    }
    return 0;
}

/* _CODE_DEF_PATTERN */
static int code_def(const char *s, size_t n)
{
    static const char *const kw[] = {"def", "class", "if", "elif", "while", "for", "with", "except", "finally", "try",
                                     "catch", "switch", "function", "func", "fn", "sub", "proc", NULL};
    size_t ls = 0;
    while (ls <= n) {
        size_t le = ls, i;
        const char *const *q;
        while (le < n && s[le] != '\n') le++;
        i = ls;
        while (i < le && (s[i] == ' ' || s[i] == '\t')) i++;
        if (le - i > 6 && !strncmp(s + i, "async", 5) && u_space(s[i + 5])) {
            i += 5;
            while (i < le && u_space(s[i])) i++;
        }
        for (q = kw; *q; q++) {
            size_t kl = strlen(*q), j;
            if (i + kl >= le || strncmp(s + i, *q, kl) || !u_space(s[i + kl])) continue;
            j = i + kl;
            while (j < le && u_space(s[j])) j++;
            if (j >= le) continue;
            { /* \S[^\n]*:[ \t]*$ */
                size_t e = le;
                while (e > j && (s[e - 1] == ' ' || s[e - 1] == '\t')) e--;
                if (e >= j + 2 && s[e - 1] == ':') return 1;
            }
        }
        ls = le + 1;
    }
    return 0;
}

static const char *const MONO_FONTS[] = {"consolas", "courier", "courier new", "lucida console", "menlo", "monaco",
                                          "dejavu sans mono", "andale mono", "liberation mono", "sf mono", NULL};

static int is_mono(const char *f)
{
    char buf[128];
    size_t a, l, i;
    if (!f) return 0;
    py_strip(f, strlen(f), &a, &l, 1, 1);
    if (!l || l >= sizeof buf) return 0;
    for (i = 0; i < l; i++) buf[i] = (char)tolower((unsigned char)f[a + i]);
    buf[l] = '\0';
    return in_set(buf, MONO_FONTS);
}

static void numid_ilvl(dx_ctx *c, int p, int sty, long *numid, long *ilvl);

/* _is_code_by_font */
static int code_by_font(dx_ctx *c, int p, int sty, const int *chain, int nchain)
{
    ux_buf raw, v;
    size_t a, l, k;
    const char *t;
    int has = 0, r;
    long mono = 0, total = 0, numid, ilvl;
    const char *style_font = "";
    if (c->layer == UX_LAYER_FURNITURE) return 0;
    if (sty >= 0 && c->sty[sty].name &&
        (icontains(c->sty[sty].name, "caption") || icontains(c->sty[sty].name, "figure") ||
         icontains(c->sty[sty].name, "table") || icontains(c->sty[sty].name, "label")))
        return 0;
    ux_buf_init(&raw);
    ux_buf_init(&v);
    para_text_plain(c, p, &raw);
    t = raw.p ? raw.p : "";
    py_strip(t, raw.n, &a, &l, 1, 1);
    if (!l) goto no;
    { /* ^(figure|table|listing)\s+\d, case-insensitive */
        const char *w[] = {"figure", "table", "listing"};
        int i;
        for (i = 0; i < 3; i++) {
            size_t wl = strlen(w[i]), j = a + wl;
            if (l > wl && ci_prefix(t + a, w[i], wl) && j < a + l && u_space(t[j])) {
                while (j < a + l && u_space(t[j])) j++;
                if (j < a + l && isdigit((unsigned char)t[j])) goto no;
            }
        }
    }
    for (k = a; k < a + l; k++)
        if (strchr("{}=<>", t[k]) && t[k]) has = 1;
    if (!has) has = code_call(t + a, l) || code_def(t + a, l) || ux_detect_code_language(t + a, l) != NULL;
    if (!has && !(c->prev_sibling_is_code && raw.n && py_space((unsigned char)t[0]))) goto no;
    numid_ilvl(c, p, sty, &numid, &ilvl);
    if (numid != NONE && numid && ilvl != NONE) goto no;
    for (k = 0; k < (size_t)nchain; k++) { /* _effective_style_font */
        if (chain[k] == c->def_para) break;
        if (c->sty[chain[k]].font && *c->sty[chain[k]].font) { style_font = c->sty[chain[k]].font; break; }
    }
    for (r = xd_walk(&c->x->x, p, p); r >= 0; r = xd_walk(&c->x->x, p, r)) {
        ux_buf rt;
        size_t ra, rl;
        const char *f;
        if (!is_el(c->x, r, NS_W, "r")) continue;
        ux_buf_init(&rt);
        run_text_plain(c, r, &rt);
        py_strip(rt.p ? rt.p : "", rt.n, &ra, &rl, 1, 1);
        if (rl) {
            long cl = 0;
            size_t i;
            for (i = 0; i < rl; i++)
                if (((unsigned char)rt.p[ra + i] & 0xC0) != 0x80) cl++;
            total += cl;
            f = run_font(c, r, &v);
            if (!f || !*f) f = style_font;
            if (is_mono(f)) mono += cl;
        }
        ux_buf_free(&rt);
    }
    if (!total || (double)mono / (double)total < 0.9) goto no;
    if (anc_el(c->x, p, NS_W, "tc") >= 0) goto no;
    ux_buf_free(&raw);
    ux_buf_free(&v);
    return 1;
no:
    ux_buf_free(&raw);
    ux_buf_free(&v);
    return 0;
}

static int is_title_style(const char *const *labels, int n)
{
    int k;
    for (k = 0; k < n; k++)
        if (labels[k] && icontains(labels[k], "title")) return 1;
    return 0;
}

/* _get_label_and_level */
static void label_and_level(dx_ctx *c, int p, int sty, const int *chain, int nchain, char *label, size_t cap, long *level)
{
    const dx_sty *s, *base = NULL;
    const char *id, *name;
    ux_buf v;
    long outline;
    int heading;
    *level = NONE;
    if (sty < 0) { snprintf(label, cap, "Normal"); return; }
    s = &c->sty[sty];
    id = s->id;
    name = s->name ? s->name : "";
    if (s->base >= 0 && c->sty[s->base].type == 1) base = &c->sty[s->base];
    if (!id || !*id) { snprintf(label, cap, "Normal"); return; }
    {
        const char *colon = strchr(id, ':');
        if (colon && !strchr(colon + 1, ':')) {
            long x;
            snprintf(label, cap, "%.*s", (int)(colon - id), id);
            *level = py_int(colon + 1, &x) ? x : NONE;
            return;
        }
    }
    heading = icontains(id, "heading") || icontains(name, "heading") || (base && base->id && icontains(base->id, "heading")) ||
              (base && base->name && icontains(base->name, "heading"));
    ux_buf_init(&v);
    outline = outline_of(c, c->x, p, 0, &v);
    if (outline == NONE) outline = outline_of(c, &c->sd, s->el, 1, &v);
    ux_buf_free(&v);
    if (outline != NONE && !(outline >= 1 && outline <= 9)) outline = NONE;
    if (heading) {
        if (outline != NONE) { snprintf(label, cap, "Heading"); *level = outline; return; }
        if (icontains(id, "heading")) { heading_and_level(id, label, cap, level); return; }
        if (icontains(name, "heading")) { heading_and_level(name, label, cap, level); return; }
        if (base && base->id && icontains(base->id, "heading")) { heading_and_level(base->id, label, cap, level); return; }
        if (base && base->name && icontains(base->name, "heading")) { heading_and_level(base->name, label, cap, level); return; }
    }
    if (is_code_style(c, chain, nchain) || code_by_font(c, p, sty, chain, nchain)) { snprintf(label, cap, "Code"); return; }
    {
        const char *labels[4];
        labels[0] = id;
        labels[1] = name;
        labels[2] = base ? base->id : NULL;
        labels[3] = base ? base->name : NULL;
        if (outline != NONE && !is_title_style(labels, 4)) { snprintf(label, cap, "Heading"); *level = outline; return; }
    }
    snprintf(label, cap, "%s", id);
}

/* _get_numId_and_ilvl */
static void numid_ilvl(dx_ctx *c, int p, int sty, long *numid, long *ilvl)
{
    ux_buf v;
    int np = wpath(c->x, p, "pPr/numPr");
    long x;
    *numid = *ilvl = NONE;
    ux_buf_init(&v);
    if (np >= 0) {
        int e = child_el(c->x, np, NS_W, "numId");
        if (e >= 0 && xd_attr(&c->x->x, e, "val", &v) && v.p) *numid = py_int(v.p, &x) ? x : NONE;
        e = child_el(c->x, np, NS_W, "ilvl");
        if (e >= 0 && xd_attr(&c->x->x, e, "val", &v) && v.p) *ilvl = py_int(v.p, &x) ? x : NONE;
        ux_buf_free(&v);
        return;
    }
    if (sty >= 0) { /* _style_numbering, numId and ilvl inherited independently */
        int chain[MAX_STYLE_DEPTH], n = style_chain(c, sty, chain), k;
        char *nid = NULL, *il = NULL;
        for (k = 0; k < n && (!nid || !il); k++) {
            int snp = desc_el(&c->sd, c->sty[chain[k]].el, NS_W, "numPr"), e;
            if (snp < 0) continue;
            if (!nid && (e = child_el(&c->sd, snp, NS_W, "numId")) >= 0 && xd_attr(&c->sd.x, e, "val", &v))
                nid = ux_arena_strndup(&c->d->arena, v.p ? v.p : "", v.n);
            if (!il && (e = child_el(&c->sd, snp, NS_W, "ilvl")) >= 0 && xd_attr(&c->sd.x, e, "val", &v))
                il = ux_arena_strndup(&c->d->arena, v.p ? v.p : "", v.n);
        }
        if (nid) {
            if (!il) il = "0";
            *numid = py_int(nid, &x) ? x : NONE;
            *ilvl = py_int(il, &x) ? x : NONE;
        }
    }
    ux_buf_free(&v);
}

/* _get_list_left_indent */
static long left_indent(dx_ctx *c, int p, long numid, long ilvl, const int *chain, int nchain)
{
    ux_buf v;
    long r = NONE, x;
    int so, k;
    ux_buf_init(&v);
    {
        int ind = wpath(c->x, p, "pPr/ind");
        if (ind >= 0) {
            if (xd_attr(&c->x->x, ind, "left", &v) && py_int(v.p, &x)) r = x;
            else if (xd_attr(&c->x->x, ind, "start", &v) && py_int(v.p, &x)) r = x;
        }
    }
    if (r == NONE) {
        int lvl = num_level(c, numid, ilvl, &so), ind = wpath(&c->nd, lvl, "pPr/ind");
        if (ind >= 0) {
            if (xd_attr(&c->nd.x, ind, "left", &v) && py_int(v.p, &x)) r = x;
            else if (xd_attr(&c->nd.x, ind, "start", &v) && py_int(v.p, &x)) r = x;
        }
    }
    for (k = 0; k < nchain && r == NONE; k++) {
        int ind = wpath(&c->sd, c->sty[chain[k]].el, "pPr/ind");
        if (ind >= 0) {
            if (xd_attr(&c->sd.x, ind, "left", &v) && py_int(v.p, &x)) r = x;
            else if (xd_attr(&c->sd.x, ind, "start", &v) && py_int(v.p, &x)) r = x;
        }
    }
    ux_buf_free(&v);
    return r == NONE ? 0 : r;
}

/* ---------------------------------------------------------- list structure */

static int get_level(const dx_ctx *c)
{
    int k;
    for (k = 0; k < MAX_SLOTS; k++)
        if (!PARENT(c, k)) return k;
    return 0;
}

static dn *slot(const dx_ctx *c, long k)
{
    if (k < -1 || k >= MAX_SLOTS) return NULL;
    return PARENT(c, k);
}

static void set_slot(dx_ctx *c, long k, dn *v)
{
    if (k >= -1 && k < MAX_SLOTS) PARENT(c, k) = v;
}

static void clear_slots_from(dx_ctx *c, long from)
{
    long k;
    for (k = from < 0 ? 0 : from; k < MAX_SLOTS; k++) PARENT(c, k) = NULL;
}

static void update_history(dx_ctx *c, long numid, long ilvl)
{
    c->ls.prev_numid = numid;
    c->ls.prev_indent = ilvl;
}

static void clear_list_cache(dx_ctx *c)
{
    c->ls.last_list_group = NULL;
    c->ls.last_list_group_numid = NONE;
    c->ls.last_list_group_parent = NULL;
}

/* _sub_list_parent */
static dn *sub_list_parent(dn *parent)
{
    if (parent && parent->kind == DN_LIST && parent->nk && parent->kids[parent->nk - 1]->kind == DN_LISTITEM)
        return parent->kids[parent->nk - 1];
    return parent;
}

static int list_layer(const dx_ctx *c) { return c->layer_around_hidden >= 0 ? c->layer_around_hidden : c->layer; }

static int deferred_has(const dx_ctx *c, dn *x)
{
    size_t k;
    for (k = 0; k < c->deferred.n; k++)
        if (c->deferred.v[k] == x) return 1;
    return 0;
}

static dn *list_group(dx_ctx *c, long numid, dn *parent, dnl *refs)
{
    dn *g;
    if (c->last_numid == numid && c->ls.last_list_group && c->ls.last_list_group_numid == numid &&
        c->ls.last_list_group_parent == parent) {
        dn *ct = container(c, parent);
        size_t k = ct->nk, first_empty = ct->nk;
        while (k > 0) {
            dn *it = ct->kids[k - 1];
            if (DN_IS_TEXT(it->kind) && py_blank(it->b->text.p, it->b->text.n)) { first_empty = --k; continue; }
            if (it == c->ls.last_list_group) {
                size_t j;
                for (j = ct->nk; j > first_empty; j--)
                    if (!deferred_has(c, ct->kids[j - 1]) && dnl_add(&c->deferred, ct->kids[j - 1])) c->oom = 1;
                return c->ls.last_list_group;
            }
            break;
        }
    }
    g = add_group(c, UX_GROUP_LIST, "list", parent, list_layer(c));
    if (!g || dnl_add(refs, g)) { c->oom = 1; return NULL; }
    c->ls.last_list_group = g;
    c->ls.last_list_group_numid = numid;
    c->ls.last_list_group_parent = parent;
    return g;
}

static long slot_for(const dx_ctx *c, long ilvl)
{
    long d;
    if (c->ls.n_nested) {
        const dx_nested *ns = &c->ls.nested[c->ls.n_nested - 1];
        d = ilvl - ns->start_ilevel;
        return ns->slot + (d > 0 ? d : 0);
    }
    d = ilvl - c->ls.level_start_ilevel;
    return c->ls.level_at_new_list + (d > 0 ? d : 0);
}

static void reset_counters(dx_ctx *c, long numid)
{
    size_t k;
    for (k = 0; k < c->ncnt; k++)
        if (c->cnt[k].numid == numid) c->cnt[k].val = 0;
}

static int is_list(const dn *x) { return x && x->kind == DN_LIST; }

/* _manage_list_structure: the slot of the item */
static long manage_list(dx_ctx *c, long numid, long ilvl, long indent, dnl *refs)
{
    long level = get_level(c), prev_numid = c->ls.prev_numid, prev_indent = c->ls.prev_indent, use;
    if (prev_numid != NONE && prev_numid != numid && c->ls.level_at_new_list != NONE && is_list(slot(c, level - 1))) {
        dx_nested closed;
        int has_closed = 0;
        while (c->ls.n_nested && indent <= c->ls.nested[c->ls.n_nested - 1].outer_left_indent) {
            closed = c->ls.nested[--c->ls.n_nested];
            has_closed = 1;
        }
        if (has_closed) {
            clear_slots_from(c, closed.slot);
            level = get_level(c);
            prev_numid = closed.outer_numid;
            prev_indent = closed.outer_ilevel;
        } else if (indent > c->ls.last_list_left_indent) {
            if (c->ls.n_nested == c->ls.cap_nested) {
                size_t nc = c->ls.cap_nested ? c->ls.cap_nested * 2 : 4;
                dx_nested *nn = (dx_nested *)realloc(c->ls.nested, nc * sizeof *nn);
                if (!nn) { c->oom = 1; return 0; }
                c->ls.nested = nn;
                c->ls.cap_nested = nc;
            }
            c->ls.nested[c->ls.n_nested].slot = (int)level;
            c->ls.nested[c->ls.n_nested].start_ilevel = (int)ilvl;
            c->ls.nested[c->ls.n_nested].outer_numid = prev_numid;
            c->ls.nested[c->ls.n_nested].outer_ilevel = prev_indent;
            c->ls.nested[c->ls.n_nested].outer_left_indent = c->ls.last_list_left_indent;
            c->ls.n_nested++;
        }
    }
    if (prev_numid == NONE || (prev_numid == numid && c->ls.level_at_new_list == NONE)) { /* open a list */
        dn *g;
        c->ls.level_at_new_list = level;
        c->ls.level_start_ilevel = ilvl;
        c->ls.n_nested = 0;
        if (!started(c, numid)) { reset_counters(c, numid); start_numid(c, numid); }
        g = list_group(c, numid, sub_list_parent(slot(c, level - 1)), refs);
        set_slot(c, level, g);
        use = level;
        c->last_numid = numid;
    } else if (prev_numid == numid && c->ls.level_at_new_list != NONE && prev_indent != NONE && prev_indent < ilvl) {
        long i, from = slot_for(c, prev_indent) + 1, to = slot_for(c, ilvl);
        for (i = from; i <= to && i < MAX_SLOTS; i++) { /* open indented lists */
            dn *g = add_group(c, UX_GROUP_LIST, "list", sub_list_parent(slot(c, i - 1)), list_layer(c));
            if (!g || dnl_add(refs, g)) { c->oom = 1; return 0; }
            set_slot(c, i, g);
        }
        use = to;
    } else if (prev_numid == numid && c->ls.level_at_new_list != NONE && prev_indent != NONE && ilvl < prev_indent) {
        use = slot_for(c, ilvl);
        clear_slots_from(c, use + 1);
    } else if (prev_numid == numid && is_list(slot(c, level - 1))) {
        use = level - 1;
    } else if (prev_numid != numid || !is_list(slot(c, level - 1))) { /* a new list sequence */
        dn *g;
        if (c->ls.level_at_new_list != NONE) {
            use = slot_for(c, ilvl);
            clear_slots_from(c, use + 1);
        } else {
            use = level;
            c->ls.level_at_new_list = use;
            c->ls.level_start_ilevel = ilvl;
            c->ls.n_nested = 0;
        }
        if (!started(c, numid)) { reset_counters(c, numid); start_numid(c, numid); }
        g = list_group(c, numid, sub_list_parent(slot(c, use - 1)), refs);
        set_slot(c, use, g);
        c->last_numid = numid;
    } else {
        use = level - 1;
    }
    c->ls.last_list_left_indent = indent;
    return use;
}

/* _add_formatted_list_item */
static void add_list_item(dx_ctx *c, const dx_content *el, const char *marker, size_t mn, int enumerated, long use)
{
    dn *g = slot(c, use), *it;
    if (!is_list(g)) {
        ux_doc_warn(c->d, UX_E_FMT, 0, "docx: a list item outside a list group is left out");
        return;
    }
    if (!el->n) return;
    if (el->n == 1) {
        const dx_piece *e = &el->v[0];
        if (!e->len) return;
        it = add_text(c, UX_LIST_ITEM, 0, DN_LISTITEM, g, el->text.p + e->off, e->len, e->fmt, e->href, c->layer);
        if (!it) return;
    } else {
        dn *ig;
        size_t k;
        it = add_text(c, UX_LIST_ITEM, 0, DN_LISTITEM, g, "", 0, 0, NULL, c->layer);
        if (!it) return;
        it->b->marker = ux_doc_str(c->d, marker, mn);
        it->b->ordered = enumerated;
        ig = add_group(c, UX_GROUP_INLINE, "group", it, c->layer);
        if (!ig) return;
        for (k = 0; k < el->n; k++)
            if (el->v[k].len)
                add_text(c, UX_PARAGRAPH, 0, DN_TEXT, ig, el->text.p + el->v[k].off, el->v[k].len, el->v[k].fmt,
                         el->v[k].href, c->layer);
        return;
    }
    it->b->marker = ux_doc_str(c->d, marker, mn);
    it->b->ordered = enumerated;
}

static void list_item(dx_ctx *c, long numid, long ilvl, long indent, const dx_content *el, int numbered, dnl *refs)
{
    long use;
    ux_buf m;
    if (!el->n) return;
    use = manage_list(c, numid, ilvl, indent, refs);
    ux_buf_init(&m);
    if (numbered) {
        list_counter(c, numid, ilvl);
        enum_marker(c, numid, ilvl, &m);
    }
    add_list_item(c, el, m.p ? m.p : "", m.n, numbered, use);
    ux_buf_free(&m);
}

/* _close_list_before_table */
static void close_list_before_table(dx_ctx *c)
{
    if (c->ls.prev_numid == NONE) return;
    c->last_numid = c->ls.n_nested && c->ls.level_at_new_list != NONE ? c->ls.nested[0].outer_numid : c->ls.prev_numid;
    c->ls.n_nested = 0;
    clear_list_cache(c);
    if (c->ls.level_at_new_list != NONE && c->ls.level_at_new_list) {
        clear_slots_from(c, c->ls.level_at_new_list);
        c->level = c->ls.level_at_new_list - 1;
        c->ls.level_at_new_list = NONE;
    } else {
        clear_slots_from(c, 0);
        c->level = 0;
    }
    update_history(c, NONE, NONE);
}

/* ---------------------------------------------------------------- headings */

static void set_heading_counter(dx_ctx *c, long numid, long ilvl, long v)
{
    size_t k, o = 0;
    for (k = 0; k < c->nhcnt; k++)
        if (!(c->hcnt[k].numid == numid && c->hcnt[k].ilvl >= ilvl)) c->hcnt[o++] = c->hcnt[k];
    c->nhcnt = o;
    {
        long *p = counter_ref(c, &c->hcnt, &c->nhcnt, &c->chcnt, numid, ilvl, 1);
        if (p) *p = v;
    }
}

/* _add_heading */
static void add_heading(dx_ctx *c, long curr, const char *text, size_t tn, int numbered, long numid, long ilvl, dnl *refs)
{
    long level = get_level(c), current, parent_level, add_level;
    ux_buf t;
    dn *h;
    ux_buf_init(&t);
    ux_buf_put(&t, text, tn);
    if (curr != NONE) {
        if (curr > level) {
            long i;
            for (i = level; i < curr && i < MAX_SLOTS; i++) {
                char name[32];
                dn *g;
                snprintf(name, sizeof name, "header-%ld", i);
                g = add_group(c, UX_GROUP_SECTION, name, slot(c, i - 1), UX_LAYER_BODY);
                if (!g || dnl_add(refs, g)) { c->oom = 1; ux_buf_free(&t); return; }
                set_slot(c, i, g);
            }
        } else if (curr < level) {
            clear_slots_from(c, curr);
        }
        curr = curr < 1 ? 1 : curr > MAX_HEADING ? MAX_HEADING : curr;
        current = curr;
        parent_level = curr - 1;
        add_level = curr;
    } else {
        current = c->level;
        parent_level = c->level - 1;
        add_level = 1;
    }
    if (numbered) {
        long k;
        ux_buf pre;
        if (c->numbered_headers[add_level] >= 0) c->numbered_headers[add_level]++;
        else c->numbered_headers[add_level] = 1;
        for (k = add_level + 1; k <= MAX_HEADING && c->numbered_headers[k] >= 0; k++) c->numbered_headers[k] = 0;
        ux_buf_init(&pre);
        ux_buf_printf(&pre, "%ld", c->numbered_headers[add_level]);
        for (k = add_level - 1; k >= 1 && c->numbered_headers[k] >= 0; k--) {
            ux_buf q;
            if (c->numbered_headers[k] == 0) c->numbered_headers[k]++;
            ux_buf_init(&q);
            ux_buf_printf(&q, "%ld.", c->numbered_headers[k]);
            ux_buf_put(&q, pre.p, pre.n);
            ux_buf_reset(&pre);
            ux_buf_put(&pre, q.p, q.n);
            ux_buf_free(&q);
        }
        ux_buf_reset(&t);
        ux_buf_put(&t, pre.p, pre.n);
        ux_buf_putc(&t, ' ');
        ux_buf_put(&t, text, tn);
        ux_buf_free(&pre);
        if (numid != NONE) {
            long hl = ilvl != NONE ? ilvl : 0;
            long *v = cnt(c, numid, hl, 1);
            size_t j;
            ux_buf mk;
            if (v) *v = c->numbered_headers[add_level];
            for (j = 0; j < c->ncnt; j++) {
                int so, lvl;
                ux_buf lt;
                char ph[32];
                const char *q;
                if (c->cnt[j].numid != numid || c->cnt[j].ilvl <= hl) continue;
                lvl = num_level(c, numid, c->cnt[j].ilvl, &so);
                ux_buf_init(&lt);
                if (lvl >= 0 && lvl_text_of(c, lvl, 1, &lt) && lt.p) {
                    snprintf(ph, sizeof ph, "%%%ld", hl + 1);
                    for (q = strstr(lt.p, ph); q; q = strstr(q + 1, ph))
                        if (!isdigit((unsigned char)q[strlen(ph)])) { c->cnt[j].val = 0; break; }
                }
                ux_buf_free(&lt);
            }
            start_numid(c, numid);
            set_heading_counter(c, numid, hl, c->numbered_headers[add_level]);
            ux_buf_init(&mk);
            if (heading_marker(c, numid, hl, &mk)) {
                size_t a, l;
                ux_buf full;
                ux_buf_init(&full);
                ux_buf_put(&full, mk.p, mk.n);
                ux_buf_putc(&full, ' ');
                ux_buf_put(&full, text, tn);
                py_strip(full.p, full.n, &a, &l, 1, 1);
                ux_buf_reset(&t);
                ux_buf_put(&t, full.p + a, l);
                ux_buf_free(&full);
            }
            ux_buf_free(&mk);
        }
    }
    h = add_text(c, UX_HEADING, (int)add_level + 1, DN_HEADING, slot(c, parent_level), t.p ? t.p : "", t.n, 0, NULL,
                 c->layer);
    if (h) {
        set_slot(c, current, h);
        if (dnl_add(refs, h)) c->oom = 1;
    }
    ux_buf_free(&t);
}

/* ---------------------------------------------------------- comment links */

static void record_comments(dx_ctx *c, int p, const dnl *items)
{
    dx_crec *r;
    int k;
    ux_buf v;
    if (!items->n) return;
    ux_buf_init(&v);
    if (c->ncrec == c->ccrec) {
        size_t nc = c->ccrec ? c->ccrec * 2 : 32;
        dx_crec *nr = (dx_crec *)realloc(c->crec, nc * sizeof *nr);
        if (!nr) { c->oom = 1; ux_buf_free(&v); return; }
        c->crec = nr;
        c->ccrec = nc;
    }
    r = &c->crec[c->ncrec];
    memset(r, 0, sizeof *r);
    for (k = xd_walk(&c->x->x, p, p); k >= 0; k = xd_walk(&c->x->x, p, k)) {
        char **ni;
        size_t j;
        if (!(is_el(c->x, k, NS_W, "commentRangeStart") || is_el(c->x, k, NS_W, "commentRangeEnd") ||
              is_el(c->x, k, NS_W, "commentReference")))
            continue;
        if (!xd_attr(&c->x->x, k, "id", &v) || !v.p || !v.n) continue;
        for (j = 0; j < r->n_ids && strcmp(r->ids[j], v.p); j++) {}
        if (j < r->n_ids) continue;
        ni = (char **)realloc(r->ids, (r->n_ids + 1) * sizeof *ni);
        if (!ni) { c->oom = 1; break; }
        r->ids = ni;
        r->ids[r->n_ids++] = ux_arena_strndup(&c->d->arena, v.p, v.n);
    }
    ux_buf_free(&v);
    if (!r->n_ids) { free(r->ids); return; }
    r->el = p;
    r->dom = c->x;
    if (dnl_cat(&r->items, items)) c->oom = 1;
    c->ncrec++;
}

/* ------------------------------------------------------------- paragraphs */

static int checkbox_label(dx_ctx *c, int p)
{
    ux_buf v;
    int cb = desc_el(c->x, p, NS_W14, "checkbox"), ck, r = 2;
    if (cb < 0) return 0;
    ux_buf_init(&v);
    ck = desc_el(c->x, cb, NS_W14, "checked");
    if (ck >= 0 && xd_attr(&c->x->x, ck, "val", &v) && v.p && !strcmp(v.p, "1")) r = 3;
    ux_buf_free(&v);
    return r;
}

/* _clean_checkbox_symbols on the first element */
static void clean_checkbox(dx_content *el)
{
    static const uint32_t syms[] = {0x2610, 0x2611, 0x2612, 0x25A1, 0x25A0, 0x25AA, 0x25AB};
    dx_piece *e = &el->v[0];
    size_t a, l, k;
    uint32_t cp;
    py_strip(el->text.p + e->off, e->len, &a, &l, 1, 0);
    e->off += a;
    e->len = l;
    if (l && (k = ux_utf8_next((const uint8_t *)el->text.p + e->off, e->len, &cp)) != 0) {
        size_t j;
        for (j = 0; j < sizeof syms / sizeof syms[0]; j++)
            if (cp == syms[j]) {
                e->off += k;
                e->len -= k;
                py_strip(el->text.p + e->off, e->len, &a, &l, 1, 0);
                e->off += a;
                e->len = l;
                break;
            }
    }
}

/* trim_run_edges again (after the checkbox cleaning) */
static void trim_edges(dx_content *el)
{
    size_t a = 0, b = el->n, j, o = 0;
    while (a < b) {
        size_t st, ln;
        py_strip(el->text.p + el->v[a].off, el->v[a].len, &st, &ln, 1, 0);
        if (ln) { el->v[a].off += st; el->v[a].len = ln; break; }
        a++;
    }
    while (b > a) {
        size_t st, ln;
        py_strip(el->text.p + el->v[b - 1].off, el->v[b - 1].len, &st, &ln, 0, 1);
        if (ln) { el->v[b - 1].len = ln; break; }
        b--;
    }
    for (j = a; j < b; j++)
        if (el->v[j].len) el->v[o++] = el->v[j];
    el->n = o;
}

/* _add_body_text_items */
static void body_text(dx_ctx *c, dx_content *el, int checkbox, int skip_empty, dnl *refs)
{
    dn *parent;
    size_t k;
    int any = 0;
    if (checkbox && el->n) {
        unsigned f = el->v[0].fmt;
        char *h = el->v[0].href;
        clean_checkbox(el);
        trim_edges(el);
        if (!el->n) {
            el->v[0].off = el->v[0].len = 0;
            el->v[0].fmt = f;
            el->v[0].href = h;
            el->n = 1;
        }
    }
    for (k = 0; k < el->n; k++)
        if (!py_blank(el->text.p + el->v[k].off, el->v[k].len)) any = 1;
    if (skip_empty && !any) return;
    parent = slot(c, get_level(c) - 1);
    if (el->n > 1) parent = add_group(c, UX_GROUP_INLINE, "group", parent, c->layer);
    for (k = 0; k < el->n; k++) {
        dn *t = add_text(c, UX_PARAGRAPH, checkbox ? checkbox : 0, DN_TEXT, parent, el->text.p ? el->text.p + el->v[k].off : "",
                         el->v[k].len, el->v[k].fmt, el->v[k].href, c->layer);
        if (!t || dnl_add(refs, t)) { c->oom = 1; return; }
    }
}

/* _get_caption_numbering_marker */
static int caption_marker(dx_ctx *c, long numid, long ilvl, const char *label, ux_buf *o)
{
    int so, lvl, alpha, refs_lower = 0;
    ux_buf lt;
    size_t i;
    char low[16];
    if (!strcmp(label, "Title") || !strcmp(label, "Heading") || !strcmp(label, "Code")) return 0;
    for (i = 0; i < 6 && label[i]; i++) low[i] = (char)tolower((unsigned char)label[i]);
    low[i] = '\0';
    if (!strncmp(low, "list", 4) || !strncmp(low, "normal", 6)) return 0;
    lvl = num_level(c, numid, ilvl, &so);
    if (lvl < 0) return 0;
    ux_buf_init(&lt);
    if (!lvl_text_of(c, lvl, 1, &lt) || !lt.p || !lt.n) { ux_buf_free(&lt); return 0; }
    for (i = 0; lt.p[i]; i++)
        if (lt.p[i] == '%' && isdigit((unsigned char)lt.p[i + 1])) {
            long v = 0;
            size_t j = i + 1;
            while (isdigit((unsigned char)lt.p[j])) { if (v < 100000) v = v * 10 + (lt.p[j] - '0'); j++; }
            if (v - 1 < ilvl) refs_lower = 1;
        }
    literal_text(lt.p, 0, &alpha);
    ux_buf_free(&lt);
    if (!(refs_lower && alpha)) return 0;
    list_counter(c, numid, ilvl);
    enum_marker(c, numid, ilvl, o);
    return o->n > 0;
}

static int walk(dx_ctx *c, int el, dnl *refs);

/* _handle_text_elements */
/* -------------------------------------------------------------- equations */

/* "oMath" in tag and "oMathPara" not in tag */
static int omath_tag(const dx_dom *dm, int k)
{
    const char *s = dm->x.n[k].name;
    size_t n = dm->x.n[k].nl, i;
    int om = 0;
    for (i = 0; i + 5 <= n; i++)
        if (!memcmp(s + i, "oMath", 5)) {
            if (i + 9 <= n && !memcmp(s + i, "oMathPara", 9)) return 0;
            om = 1;
        }
    return om;
}

/* r is in _get_hidden_run_elements(el): hidden under the style chain of a
 * w:p around it (el included) */
static int eq_hidden_run(dx_ctx *c, int el, int r)
{
    int a;
    ux_buf v;
    ux_buf_init(&v);
    for (a = c->x->x.n[r].parent; a > 0; a = c->x->x.n[a].parent) {
        if (is_el(c->x, a, NS_W, "p")) {
            int chain[MAX_STYLE_DEPTH], n = style_chain(c, para_style(c, a, &v), chain);
            if (hidden_run(c, r, chain, n)) { ux_buf_free(&v); return 1; }
        }
        if (a == el) break;
    }
    ux_buf_free(&v);
    return 0;
}

typedef struct {
    ux_buf  out;    /* the text with the equations as <eq>...</eq> */
    ux_buf  texts;  /* only_texts, joined */
    size_t *eq;     /* each equation: offset and length in eqs */
    size_t  neq, ceq;
    ux_buf  eqs;    /* the equations, with their bookends */
} dx_eqs;

static void eqs_free(dx_eqs *q)
{
    ux_buf_free(&q->out);
    ux_buf_free(&q->texts);
    ux_buf_free(&q->eqs);
    free(q->eq);
    memset(q, 0, sizeof *q);
}

static void eq_run(dx_ctx *c, int el, int r, int hide, dx_eqs *q)
{
    size_t m;
    if (hide && eq_hidden_run(c, el, r)) return;
    m = q->texts.n;
    run_text(c, r, &q->texts);
    ux_buf_put(&q->out, q->texts.p ? q->texts.p + m : "", q->texts.n - m);
}

static void eq_math(dx_ctx *c, int k, dx_eqs *q)
{
    ux_buf l;
    size_t a, n;
    ux_buf_init(&l);
    ux_omml_latex(&c->x->x, c->x->ns, NS_M, k, &l);
    py_strip(l.p ? l.p : "", l.n, &a, &n, 1, 1);
    if (n) {
        if (q->neq == q->ceq) {
            size_t nc = q->ceq ? q->ceq * 2 : 8, *nv = (size_t *)realloc(q->eq, nc * 2 * sizeof *nv);
            if (!nv) { c->oom = 1; ux_buf_free(&l); return; }
            q->eq = nv;
            q->ceq = nc;
        }
        q->eq[2 * q->neq] = q->eqs.n;
        ux_buf_puts(&q->eqs, "<eq>");
        ux_buf_put(&q->eqs, l.p + a, n);
        ux_buf_puts(&q->eqs, "</eq>");
        q->eq[2 * q->neq + 1] = q->eqs.n - q->eq[2 * q->neq];
        ux_buf_put(&q->out, q->eqs.p + q->eq[2 * q->neq], q->eq[2 * q->neq + 1]);
        q->neq++;
    }
    ux_buf_free(&l);
}

/* the text without any whitespace (re.sub(r"\s+", "", s)) */
static void squeeze(const char *s, size_t n, ux_buf *o)
{
    size_t i = 0;
    while (i < n) {
        uint32_t cp;
        size_t l = ux_utf8_next((const uint8_t *)s + i, n - i, &cp);
        if (!l) { ux_buf_putc(o, s[i++]); continue; }
        if (!py_space(cp)) ux_buf_put(o, s + i, l);
        i += l;
    }
}

/* _handle_equations_in_text: 1 when el has equations (q->out is the new
 * text, q->eq the equations), 0 when the text stays as it is */
static int equations_in(dx_ctx *c, int el, const char *text, size_t tn, dx_eqs *q)
{
    int k, direct = 0, hide;
    memset(q, 0, sizeof *q);
    if (desc_el(c->x, el, NS_M, "oMath") < 0 && !omath_tag(c->x, el)) {
        int any = 0; /* any namespace: look for the tag by name */
        for (k = xd_walk(&c->x->x, el, el); k >= 0 && !any; k = xd_walk(&c->x->x, el, k)) any = omath_tag(c->x, k);
        if (!any) return 0;
    }
    hide = c->uses_hidden && desc_el(c->x, el, NS_M, "oMath") >= 0;
    for (k = c->x->x.n[el].child; k >= 0; k = c->x->x.n[k].next)
        if (omath_tag(c->x, k)) direct = 1;
    if (direct) {
        for (k = c->x->x.n[el].child; k >= 0; k = c->x->x.n[k].next) {
            int r;
            if (omath_tag(c->x, k)) { eq_math(c, k, q); continue; }
            if (is_el(c->x, k, NS_W, "r")) eq_run(c, el, k, hide, q);
            for (r = xd_walk(&c->x->x, k, k); r >= 0; r = xd_walk(&c->x->x, k, r))
                if (is_el(c->x, r, NS_W, "r")) eq_run(c, el, r, hide, q);
        }
    } else {
        for (k = el; k >= 0; k = xd_walk(&c->x->x, el, k)) {
            if (is_el(c->x, k, NS_W, "r")) eq_run(c, el, k, hide, q);
            else if (omath_tag(c->x, k)) eq_math(c, k, q);
        }
    }
    if (!q->neq) { eqs_free(q); return 0; }
    {
        ux_buf a, b;
        int same;
        ux_buf_init(&a);
        ux_buf_init(&b);
        squeeze(q->texts.p ? q->texts.p : "", q->texts.n, &a);
        squeeze(text, tn, &b);
        same = a.n == b.n && (!a.n || !memcmp(a.p, b.p, a.n));
        ux_buf_free(&a);
        ux_buf_free(&b);
        if (!same) { eqs_free(q); return 0; }
    }
    return 1;
}

/* s with every "<eq>" and "</eq>" replaced */
static void untag(const char *s, size_t n, const char *open, const char *close, ux_buf *o)
{
    size_t i;
    for (i = 0; i < n;) {
        if (i + 4 <= n && !memcmp(s + i, "<eq>", 4)) { ux_buf_puts(o, open); i += 4; }
        else if (i + 5 <= n && !memcmp(s + i, "</eq>", 5)) { ux_buf_puts(o, close); i += 5; }
        else ux_buf_putc(o, s[i++]);
    }
}

static const char *find_sub(const char *s, size_t n, const char *nd, size_t l)
{
    size_t i;
    if (!l) return s;
    for (i = 0; i + l <= n; i++)
        if (!memcmp(s + i, nd, l)) return s + i;
    return NULL;
}

/* _add_inline_equations_to_parent */
static void inline_equations(dx_ctx *c, dn *parent, const char *text, size_t tn, const dx_eqs *q, dnl *refs)
{
    struct { int formula; const char *s; size_t n; ux_buf own; } *runs;
    size_t nr = 0, k, rest_n = tn;
    const char *rest = text;
    runs = calloc(2 * q->neq + 1, sizeof *runs);
    if (!runs) { c->oom = 1; return; }
    for (k = 0; k < q->neq; k++) {
        const char *eq = q->eqs.p + q->eq[2 * k];
        size_t el = q->eq[2 * k + 1], a, l;
        const char *hit;
        if (!rest_n) break;
        py_strip(eq, el, &a, &l, 1, 1);
        hit = find_sub(rest, rest_n, eq + a, l);
        if (hit && hit > rest) { runs[nr].s = rest; runs[nr++].n = (size_t)(hit - rest); }
        if (!hit) { runs[nr].s = rest; runs[nr++].n = rest_n; rest_n = 0; }
        else { rest_n -= (size_t)(hit - rest) + l; rest = hit + l; }
        runs[nr].formula = 1;
        ux_buf_init(&runs[nr].own);
        untag(eq, el, "", "", &runs[nr].own);
        runs[nr].s = runs[nr].own.p ? runs[nr].own.p : "";
        runs[nr].n = runs[nr].own.n;
        nr++;
    }
    if (rest_n) { runs[nr].s = rest; runs[nr++].n = rest_n; }
    if (nr && !runs[0].formula) {
        size_t a, l;
        py_strip(runs[0].s, runs[0].n, &a, &l, 1, 0);
        runs[0].s += a;
        runs[0].n = l;
    }
    if (nr && !runs[nr - 1].formula) {
        size_t a, l;
        py_strip(runs[nr - 1].s, runs[nr - 1].n, &a, &l, 0, 1);
        runs[nr - 1].n = l;
    }
    for (k = 0; k < nr; k++) {
        dn *it;
        if (!runs[k].formula && !runs[k].n) continue;
        it = add_text(c, runs[k].formula ? UX_FORMULA : UX_PARAGRAPH, 0, runs[k].formula ? DN_FORMULA : DN_TEXT, parent,
                      runs[k].s, runs[k].n, 0, NULL, c->layer);
        if (it && refs && dnl_add(refs, it)) c->oom = 1;
    }
    for (k = 0; k < nr; k++)
        if (runs[k].formula) ux_buf_free(&runs[k].own);
    free(runs);
}

/* _add_list_item_with_equations */
static void list_item_equations(dx_ctx *c, long numid, long ilvl, long indent, const char *text, size_t tn, const dx_eqs *q,
                                int numbered, dnl *refs)
{
    long use = manage_list(c, numid, ilvl, indent, refs);
    ux_buf m;
    dn *g = slot(c, use), *it, *ig;
    ux_buf_init(&m);
    if (numbered) {
        list_counter(c, numid, ilvl);
        enum_marker(c, numid, ilvl, &m);
    }
    if (!is_list(g)) {
        ux_doc_warn(c->d, UX_E_FMT, 0, "docx: a list item outside a list group is left out");
        ux_buf_free(&m);
        return;
    }
    it = add_text(c, UX_LIST_ITEM, 0, DN_LISTITEM, g, "", 0, 0, NULL, c->layer);
    if (it) {
        it->b->marker = ux_doc_str(c->d, m.p ? m.p : "", m.n);
        it->b->ordered = numbered;
        ig = add_group(c, UX_GROUP_INLINE, "group", it, c->layer);
        if (ig) inline_equations(c, ig, text, tn, q, NULL);
    }
    ux_buf_free(&m);
}

static void handle_text(dx_ctx *c, int p, int skip_empty, dnl *refs)
{
    int sty, chain[MAX_STYLE_DEPTH], nchain, checkbox;
    dx_content ct, el;
    ux_buf v;
    char label[256];
    long plevel, numid, ilvl;
    size_t tn, a, l;
    const char *text;
    dnl mine = {0};
    dx_eqs q;
    int has_eq = 0;
    const char *ptext;
    size_t ptn;
    if (c->oom) return;
    ux_buf_init(&v);
    sty = para_style(c, p, &v);
    nchain = style_chain(c, sty, chain);
    if (c->layer != UX_LAYER_INVISIBLE && hidden_para(c, p, chain, nchain)) {
        c->layer_around_hidden = c->layer;
        c->layer = UX_LAYER_INVISIBLE;
        handle_text(c, p, skip_empty, refs);
        c->layer = c->layer_around_hidden;
        c->layer_around_hidden = -1;
        ux_buf_free(&v);
        return;
    }
    content_init(&ct);
    content_init(&el);
    if (para_content(c, p, 1, chain, nchain, &ct) || para_elements(&ct, &el)) { c->oom = 1; goto out; }
    ptext = ct_text(&ct, &ptn);
    has_eq = equations_in(c, p, ptext, ptn, &q);
    if (has_eq) {
        text = q.out.p ? q.out.p : "";
        tn = q.out.n;
    } else {
        text = ptext;
        tn = ptn;
    }
    py_strip(text, tn, &a, &l, 1, 1);
    checkbox = checkbox_label(c, p);
    {
        dn *last = dn_last(container(c, slot(c, get_level(c) - 1)));
        c->prev_sibling_is_code = last && last->kind == DN_CODE;
    }
    label_and_level(c, p, sty, chain, nchain, label, sizeof label, &plevel);
    if (!l && strstr(label, "Heading")) goto out;
    numid_ilvl(c, p, sty, &numid, &ilvl);
    if (numid == 0) numid = NONE;
    if (numid != NONE && ilvl != NONE) { /* _apply_caption_numbering */
        ux_buf mk;
        ux_buf_init(&mk);
        if (caption_marker(c, numid, ilvl, label, &mk)) {
            size_t k;
            for (k = 0; k < el.n; k++)
                if (!py_blank(el.text.p + el.v[k].off, el.v[k].len)) { /* the marker joins the first text */
                    ux_buf nt;
                    size_t j, add = mk.n + 1;
                    ux_buf_init(&nt);
                    ux_buf_put(&nt, el.text.p, el.v[k].off);
                    ux_buf_put(&nt, mk.p, mk.n);
                    ux_buf_putc(&nt, ' ');
                    ux_buf_put(&nt, el.text.p + el.v[k].off, el.text.n - el.v[k].off);
                    ux_buf_reset(&el.text);
                    ux_buf_put(&el.text, nt.p, nt.n);
                    ux_buf_free(&nt);
                    el.v[k].len += add;
                    for (j = k + 1; j < el.n; j++) el.v[j].off += add;
                    break;
                }
            numid = ilvl = NONE;
        }
        ux_buf_free(&mk);
    }
    if (numid != NONE && ilvl != NONE && strcmp(label, "Title") && strcmp(label, "Heading") && strcmp(label, "Code")) {
        int chainn[MAX_STYLE_DEPTH], nn = style_chain(c, sty, chainn);
        if (has_eq)
            list_item_equations(c, numid, ilvl, left_indent(c, p, numid, ilvl, chainn, nn), text + a, l, &q,
                                visible_numbering(c, numid, ilvl), refs);
        else
            list_item(c, numid, ilvl, left_indent(c, p, numid, ilvl, chainn, nn), &el, visible_numbering(c, numid, ilvl), refs);
        update_history(c, numid, ilvl);
        goto out;
    } else if (c->ls.prev_numid != NONE && strcmp(label, "Title") && strcmp(label, "Heading") &&
               (numid == NONE || !strcmp(label, "Code"))) { /* close the list */
        c->last_numid = c->ls.n_nested && c->ls.level_at_new_list != NONE ? c->ls.nested[0].outer_numid : c->ls.prev_numid;
        c->ls.n_nested = 0;
        if (l) {
            clear_list_cache(c);
        } else if (c->ls.level_at_new_list != NONE && c->ls.level_at_new_list && c->ls.level_at_new_list < MAX_SLOTS) {
            dn *pi = slot(c, c->ls.level_at_new_list);
            if (is_list(pi)) {
                c->ls.last_list_group = pi;
                c->ls.last_list_group_numid = c->last_numid;
                c->ls.last_list_group_parent = slot(c, c->ls.level_at_new_list - 1);
            }
        }
        if (c->ls.level_at_new_list != NONE && c->ls.level_at_new_list) {
            clear_slots_from(c, c->ls.level_at_new_list);
            c->level = c->ls.level_at_new_list - 1;
            c->ls.level_at_new_list = NONE;
        } else {
            clear_slots_from(c, 0);
            c->level = 0;
        }
    }
    if (!strcmp(label, "Title")) {
        dn *t;
        clear_slots_from(c, 0);
        c->ls.level_at_new_list = NONE;
        t = add_text(c, UX_HEADING, 1, DN_TITLE, NULL, text + a, l, 0, NULL, c->layer);
        if (t) {
            set_slot(c, 0, t);
            if (dnl_add(&mine, t)) c->oom = 1;
        }
    } else if (strstr(label, "Heading")) {
        long hn, hl;
        c->ls.level_at_new_list = NONE;
        numid_ilvl(c, p, sty, &hn, &hl);
        add_heading(c, plevel, text + a, l, hn != NONE && visible_numbering(c, hn, hl != NONE ? hl : 0), numid, ilvl, &mine);
    } else if (has_eq) {
        dn *parent = slot(c, get_level(c) - 1);
        if (py_blank(ptext, ptn) && l) { /* standalone equations */
            if (q.neq > 1) {
                size_t k;
                for (k = 0; k < q.neq; k++) {
                    size_t ea = q.eq[2 * k] + 4, en = q.eq[2 * k + 1] - 9, sa, sl;
                    dn *f;
                    py_strip(q.eqs.p + ea, en, &sa, &sl, 1, 1);
                    if (!sl) continue;
                    f = add_text(c, UX_FORMULA, 0, DN_FORMULA, parent, q.eqs.p + ea + sa, sl, 0, NULL, c->layer);
                    if (f && dnl_add(&mine, f)) c->oom = 1;
                }
            } else {
                ux_buf t;
                dn *f;
                ux_buf_init(&t);
                untag(text + a, l, "", "", &t);
                f = add_text(c, UX_FORMULA, 0, DN_FORMULA, parent, t.p ? t.p : "", t.n, 0, NULL, c->layer);
                if (f && dnl_add(&mine, f)) c->oom = 1;
                ux_buf_free(&t);
            }
        } else {
            dn *ig = add_group(c, UX_GROUP_INLINE, "group", parent, c->layer);
            if (ig) {
                if (dnl_add(&mine, ig)) c->oom = 1;
                inline_equations(c, ig, text + a, l, &q, &mine);
            }
        }
    } else if (!strcmp(label, "Code") && !checkbox) {
        dn *parent = slot(c, get_level(c) - 1), *last = dn_last(container(c, parent)), *target;
        size_t cs, cl;
        py_strip(text, tn, &cs, &cl, 0, 1); /* code keeps its leading indentation */
        target = c->force_new_code_block ? NULL : last;
        if (target && target->kind == DN_CODE && target->b->layer == c->layer && c->last_text == target) {
            if (cl) {
                ux_buf m;
                int k;
                ux_buf_init(&m);
                ux_buf_put(&m, target->b->text.p, target->b->text.n);
                for (k = 0; k <= c->pending_code_blank_lines; k++) ux_buf_putc(&m, '\n');
                ux_buf_put(&m, text, cl);
                target->b->text = ux_doc_str(c->d, m.p ? m.p : "", m.n);
                ux_buf_free(&m);
                c->pending_code_blank_lines = 0;
                if (!target->b->lang.n) {
                    const char *lg = ux_detect_code_language(target->b->text.p, target->b->text.n);
                    if (lg) target->b->lang = ux_doc_str(c->d, lg, strlen(lg));
                }
            } else {
                c->pending_code_blank_lines++;
            }
            if (dnl_add(&mine, target)) c->oom = 1;
            c->force_new_code_block = 0;
        } else if (l) {
            dn *code;
            c->pending_code_blank_lines = 0;
            code = add_text(c, UX_CODE, 0, DN_CODE, parent, text, cl, 0, NULL, c->layer);
            if (code) {
                const char *lg = ux_detect_code_language(text, cl);
                if (lg) code->b->lang = ux_doc_str(c->d, lg, strlen(lg));
                if (dnl_add(&mine, code)) c->oom = 1;
            }
            c->force_new_code_block = 0;
        }
    } else {
        if (l) clear_list_cache(c); /* _end_list_on_body_text */
        body_text(c, &el, checkbox, skip_empty, &mine);
    }
    update_history(c, numid, ilvl);
    record_comments(c, p, &mine);
    if (dnl_cat(refs, &mine)) c->oom = 1;
out:
    if (has_eq) eqs_free(&q);
    free(mine.v);
    content_free(&ct);
    content_free(&el);
    ux_buf_free(&v);
}

/* ------------------------------------------------------------------ tables */

/* the target elements under parent, looking through customXml and sdt/sdtContent */
static void unwrapped(const dx_dom *dm, int parent, const char *target, int **out, size_t *n, size_t *cap)
{
    int k;
    for (k = dm->x.n[parent].child; k >= 0; k = dm->x.n[k].next) {
        if (xd_is(&dm->x, k, target)) {
            if (*n == *cap) {
                size_t nc = *cap ? *cap * 2 : 16;
                int *nv = (int *)realloc(*out, nc * sizeof *nv);
                if (!nv) return;
                *out = nv;
                *cap = nc;
            }
            (*out)[(*n)++] = k;
        } else if (xd_is(&dm->x, k, "customXml")) {
            unwrapped(dm, k, target, out, n, cap);
        } else if (xd_is(&dm->x, k, "sdt")) {
            int sc = child_el(dm, k, NS_W, "sdtContent");
            if (sc >= 0) unwrapped(dm, sc, target, out, n, cap);
        }
    }
}

static long wval(dx_ctx *c, int el, const char *path, long dflt)
{
    ux_buf v;
    long r = dflt;
    int e = wpath(c->x, el, path);
    ux_buf_init(&v);
    if (e >= 0 && xd_attr(&c->x->x, e, "val", &v) && v.p && !py_int(v.p, &r)) r = dflt;
    ux_buf_free(&v);
    return r;
}

/* the tc continues a vertical merge (vMerge without val, or val="continue") */
static int vmerge_continue(dx_ctx *c, int tc)
{
    ux_buf v;
    int e = wpath(c->x, tc, "tcPr/vMerge"), r;
    if (e < 0) return 0;
    ux_buf_init(&v);
    r = !xd_attr(&c->x->x, e, "val", &v) || !v.p || !strcmp(v.p, "continue");
    ux_buf_free(&v);
    return r;
}

/* _ANY_TEXTBOX_XPATH(el) is not empty */
static int any_textbox(dx_ctx *c, int el)
{
    int k, body_pr = 0;
    for (k = xd_walk(&c->x->x, el, el); k >= 0; k = xd_walk(&c->x->x, el, k)) {
        if (is_el(c->x, k, NS_W, "txbxContent")) return 1;
        if (is_el(c->x, k, NS_W, "p") && (anc_below(c->x, k, el, NS_V, "textbox") || anc_below(c->x, k, el, NS_WPS, "txbx") ||
                                          anc_below(c->x, k, el, NS_W10, "wrap")))
            return 1;
        if (is_el(c->x, k, NS_A, "t") && anc_below(c->x, k, el, NS_A, "txBody")) return 1;
        if (is_el(c->x, k, NS_A, "bodyPr")) body_pr = 1;
    }
    if (body_pr) /* a:bodyPr/ancestor::*, then //a:t: any a:t of the part */
        for (k = 1; (size_t)k < c->x->x.count; k++)
            if (is_el(c->x, k, NS_A, "t")) return 1;
    return 0;
}

/* _has_blip: a child holding an a:blip or a w:drawing */
static int has_blip(dx_ctx *c, int el)
{
    int k;
    for (k = c->x->x.n[el].child; k >= 0; k = c->x->x.n[k].next)
        if (desc_el(c->x, k, NS_A, "blip") >= 0 || desc_el(c->x, k, NS_W, "drawing") >= 0) return 1;
    return 0;
}

/* _is_rich_table_cell */
static int rich_cell(dx_ctx *c, int tc)
{
    int k, np = 0, first = -1;
    for (k = c->x->x.n[tc].child; k >= 0; k = c->x->x.n[k].next) {
        if (xd_is(&c->x->x, k, "p") && c->x->ns[k] == NS_W) {
            if (first < 0) first = k;
            np++;
        } else if (!xd_is(&c->x->x, k, "p") && !xd_is(&c->x->x, k, "tcPr")) {
            return 1;
        }
    }
    if (np > 1) return 1;
    if (has_blip(c, tc) || any_textbox(c, tc)) return 1;
    if (first >= 0) {
        int r;
        for (r = c->x->x.n[first].child; r >= 0; r = c->x->x.n[r].next)
            if (is_el(c->x, r, NS_W, "r") && (run_format(c, r, -1, NULL, 0) & ~UX_F_FMT)) return 1;
        {
            ux_buf t, v;
            int sty, chain[MAX_STYLE_DEPTH], n, res = 0;
            ux_buf_init(&t);
            ux_buf_init(&v);
            para_text_plain(c, first, &t);
            if (!py_blank(t.p ? t.p : "", t.n)) {
                sty = para_style(c, first, &v);
                n = style_chain(c, sty, chain);
                res = is_code_style(c, chain, n);
            }
            ux_buf_free(&t);
            ux_buf_free(&v);
            if (res) return 1;
        }
    }
    return 0;
}

/* _get_cell_text */
static void cell_text(dx_ctx *c, int tc, ux_buf *o)
{
    int k, first = 1;
    ux_buf v;
    ux_buf_init(&v);
    for (k = c->x->x.n[tc].child; k >= 0; k = c->x->x.n[k].next) {
        int sty, chain[MAX_STYLE_DEPTH], n;
        dx_content ct;
        if (!is_el(c->x, k, NS_W, "p")) continue;
        sty = para_style(c, k, &v);
        n = style_chain(c, sty, chain);
        if (hidden_para(c, k, chain, n)) continue;
        if (!first) ux_buf_putc(o, '\n');
        first = 0;
        content_init(&ct);
        if (para_content(c, k, 0, chain, n, &ct)) c->oom = 1;
        ux_buf_put(o, ct.text.p ? ct.text.p : "", ct.text.n);
        content_free(&ct);
    }
    ux_buf_free(&v);
    { /* equations in the cell: $...$ */
        dx_eqs q;
        if (equations_in(c, tc, o->p ? o->p : "", o->n, &q)) {
            ux_buf_reset(o);
            untag(q.out.p ? q.out.p : "", q.out.n, "$", "$", o);
            eqs_free(&q);
        }
    }
}

/* does b hang (through its parents) from g */
static int under(const ux_block *b, const ux_block *g)
{
    int guard = 0;
    for (b = b->parent; b && guard < 10000; b = b->parent, guard++)
        if (b == g) return 1;
    return 0;
}

/* _handle_tables */
static void handle_table(dx_ctx *c, int tbl, dnl *refs)
{
    int *rows = NULL, *cells = NULL;
    size_t nrows = 0, crows = 0, ncells = 0, ccells = 0, r, k;
    long num_cols = 0, declared = 0;
    int grid;
    ux_block *tb;
    dn *tn;
    long *open = NULL;      /* per grid column: the merge index of the cell still open, -1 */
    ux_range *mg = NULL;
    size_t nmg = 0;

    unwrapped(c->x, tbl, "tr", &rows, &nrows, &crows);
    grid = child_el(c->x, tbl, NS_W, "tblGrid");
    if (grid >= 0)
        for (k = (size_t)c->x->x.n[grid].child; (int)k >= 0; k = (size_t)c->x->x.n[k].next)
            if (is_el(c->x, (int)k, NS_W, "gridCol")) declared++;
    num_cols = declared;
    for (r = 0; r < nrows; r++) {
        long w = wval(c, rows[r], "trPr/gridBefore", 0) + wval(c, rows[r], "trPr/gridAfter", 0);
        ncells = 0;
        unwrapped(c->x, rows[r], "tc", &cells, &ncells, &ccells);
        for (k = 0; k < ncells; k++) w += wval(c, cells[k], "tcPr/gridSpan", 1);
        if (w > num_cols) num_cols = w;
    }
    if (num_cols > 4096) num_cols = 4096;
    if (nrows == 1 && num_cols == 1) {
        ncells = 0;
        unwrapped(c->x, rows[0], "tc", &cells, &ncells, &ccells);
        if (ncells) {
            clear_list_cache(c);
            c->force_new_code_block = 1;
            walk(c, cells[0], refs);
            c->force_new_code_block = 1;
        }
        goto out;
    }
    if (!nrows || !num_cols) {
        /* docling still adds an empty table */
    }
    close_list_before_table(c);
    tb = new_block(c, UX_TABLE, 0, slot(c, get_level(c) - 1), c->layer);
    if (!tb) goto out;
    tn = dn_new(c, tb, slot(c, get_level(c) - 1), DN_TABLE);
    if (!tn || dnl_add(refs, tn)) { c->oom = 1; goto out; }
    c->n_tables++;
    if (nrows && num_cols) {
        if (!ux_doc_table_alloc(tb, c->d, nrows, (size_t)num_cols)) { c->oom = 1; goto out; }
        tb->absent = (unsigned char *)ux_arena_alloc(&c->d->arena, nrows * (size_t)num_cols);
        open = (long *)malloc((size_t)num_cols * sizeof *open);
        mg = (ux_range *)malloc((nrows * (size_t)num_cols + 1) * sizeof *mg);
        if (!tb->absent || !open || !mg) { c->oom = 1; goto out; }
        memset(tb->absent, 1, nrows * (size_t)num_cols);
        for (k = 0; k < (size_t)num_cols; k++) open[k] = -1;
        tb->header_rows = 1;
    }
    for (r = 0; r < nrows && !c->oom; r++) {
        long gc = wval(c, rows[r], "trPr/gridBefore", 0);
        ncells = 0;
        unwrapped(c->x, rows[r], "tc", &cells, &ncells, &ccells);
        for (k = 0; k < ncells; k++) {
            int tc = cells[k];
            long span = wval(c, tc, "tcPr/gridSpan", 1), cc;
            ux_buf txt;
            ux_str s;
            ux_block *chain = NULL;
            if (gc < 0) gc = 0;
            if (gc >= num_cols) break;
            if (vmerge_continue(c, tc) && open[gc] >= 0) {
                ux_range *m = &mg[open[gc]];
                size_t cc2;
                m->r1 = r;
                for (cc2 = m->c0; cc2 <= m->c1; cc2++) {
                    tb->cells[r * (size_t)num_cols + cc2] = tb->cells[m->r0 * (size_t)num_cols + cc2];
                    tb->absent[r * (size_t)num_cols + cc2] = 0;
                    if (tb->rich) tb->rich[r * (size_t)num_cols + cc2] = tb->rich[m->r0 * (size_t)num_cols + m->c0];
                }
                gc += span;
                continue;
            }
            ux_buf_init(&txt);
            cell_text(c, tc, &txt);
            s = ux_doc_str(c->d, txt.p ? txt.p : "", txt.n);
            ux_buf_free(&txt);
            if (rich_cell(c, tc)) {
                dx_lstate saved = c->ls;
                dx_nested *nested_copy = NULL;
                ux_block *mark = c->d->tail, *cut, *b, *nb, *keep = NULL, *kt = NULL;
                dnl cref = {0};
                dn *grp;
                ux_block *gb;
                if (saved.n_nested) {
                    nested_copy = (dx_nested *)malloc(saved.n_nested * sizeof *nested_copy);
                    if (!nested_copy) { c->oom = 1; break; }
                    memcpy(nested_copy, saved.nested, saved.n_nested * sizeof *nested_copy);
                }
                c->ls.nested = NULL;
                c->ls.n_nested = c->ls.cap_nested = 0;
                if (nested_copy) {
                    c->ls.nested = nested_copy;
                    c->ls.n_nested = c->ls.cap_nested = saved.n_nested;
                    nested_copy = NULL;
                }
                clear_list_cache(c);
                walk(c, tc, &cref);
                free(c->ls.nested);
                c->ls = saved;
                if (cref.n) {
                    char name[96];
                    size_t j;
                    snprintf(name, sizeof name, "rich_cell_group_%d_%ld_%zu", c->n_tables, gc, r);
                    /* the group is a block of its own only while the items move into it */
                    gb = ux_doc_new_block(c->d, UX_GROUP);
                    grp = gb ? (dn *)ux_arena_alloc(&c->d->arena, sizeof *grp) : NULL;
                    if (!grp) { c->oom = 1; free(cref.v); break; }
                    memset(grp, 0, sizeof *grp);
                    gb->level = UX_GROUP_OTHER;
                    gb->text = ux_doc_str(c->d, name, strlen(name));
                    grp->b = gb;
                    grp->kind = DN_CELL;
                    grp->parent = tn;
                    for (j = 0; j < cref.n; j++) {
                        dn *it = cref.v[j], *ip = it->parent;
                        if (ip && ip->kind == DN_INLINE) it = ip;
                        if (it->parent == grp) continue;
                        dn_move(c, it, grp);
                    }
                    /* the blocks made in the cell: those in the group are its chain */
                    cut = ux_doc_cut(c->d, mark);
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
                            ux_doc_push(c->d, b);
                        }
                    }
                    /* the items of the group hang from the cell */
                    for (j = 0; j < grp->nk; j++) grp->kids[j]->b->parent = NULL;
                    grp->b = NULL;
                    chain = keep;
                    if (!chain) { /* nothing kept: an empty group still */
                        chain = ux_doc_new_block(c->d, UX_PAGEBREAK);
                        if (!chain) { c->oom = 1; free(cref.v); break; }
                    }
                }
                free(cref.v);
            }
            cc = gc + span > num_cols ? num_cols : gc + span;
            {
                long j;
                for (j = gc; j < cc; j++) {
                    tb->cells[r * (size_t)num_cols + (size_t)j] = s;
                    tb->absent[r * (size_t)num_cols + (size_t)j] = 0;
                    if (chain) {
                        if (!tb->rich && !ux_doc_table_rich(tb, c->d)) { c->oom = 1; break; }
                        tb->rich[r * (size_t)num_cols + (size_t)j] = chain;
                    }
                }
            }
            mg[nmg].r0 = mg[nmg].r1 = r;
            mg[nmg].c0 = (size_t)gc;
            mg[nmg].c1 = (size_t)(cc - 1);
            open[gc] = (long)nmg++;
            gc += span;
        }
    }
    if (nmg && !c->oom) { /* the merged ones */
        size_t n = 0;
        for (k = 0; k < nmg; k++)
            if (mg[k].r1 > mg[k].r0 || mg[k].c1 > mg[k].c0) n++;
        if (n) {
            tb->merges = (ux_range *)ux_arena_alloc(&c->d->arena, n * sizeof *tb->merges);
            if (!tb->merges) c->oom = 1;
            else
                for (k = 0; k < nmg; k++)
                    if (mg[k].r1 > mg[k].r0 || mg[k].c1 > mg[k].c0) tb->merges[tb->n_merges++] = mg[k];
        }
    }
out:
    free(rows);
    free(cells);
    free(open);
    free(mg);
}

/* ---------------------------------------------------------------- pictures */

static unsigned long be16(const unsigned char *u) { return ((unsigned long)u[0] << 8) | u[1]; }
static unsigned long be32(const unsigned char *u) { return (be16(u) << 16) | be16(u + 2); }
static unsigned long le16(const unsigned char *u) { return ((unsigned long)u[1] << 8) | u[0]; }
static unsigned long le32(const unsigned char *u) { return (le16(u + 2) << 16) | le16(u); }

/* the pixel area of a PNG, GIF, JPEG or BMP from its header, -1 when unknown */
static double image_area(dx_ctx *c, const char *path)
{
    const ux_zip_entry *e = path ? ux_zip_find(&c->p->zip, path) : NULL;
    ux_buf b;
    double r = -1;
    const unsigned char *u;
    if (!e) return -1;
    ux_buf_init(&b);
    if (!ux_zip_peek(&c->p->zip, e, &b, 65536) && b.n >= 26) {
        u = (const unsigned char *)b.p;
        if (!memcmp(u, "\x89PNG\r\n\x1a\n", 8) && !memcmp(u + 12, "IHDR", 4)) {
            r = (double)be32(u + 16) * (double)be32(u + 20);
        } else if (!memcmp(u, "GIF8", 4)) {
            r = (double)le16(u + 6) * (double)le16(u + 8);
        } else if (u[0] == 'B' && u[1] == 'M') {
            long h = (long)le32(u + 22);
            r = (double)le32(u + 18) * (double)(h < 0 ? -h : h);
        } else if (u[0] == 0xFF && u[1] == 0xD8) {
            size_t i = 2;
            while (i + 9 < b.n) {
                unsigned m;
                if (u[i] != 0xFF) break;
                m = u[i + 1];
                if (m == 0xFF) { i++; continue; }
                if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
                    r = (double)be16(u + i + 5) * (double)be16(u + i + 7);
                    break;
                }
                if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) { i += 2; continue; }
                i += 2 + be16(u + i + 2);
            }
        }
    }
    ux_buf_free(&b);
    return r;
}

#define SPACER_AREA 25

static dn *add_picture(dx_ctx *c, dn *parent, int spacer)
{
    ux_block *b = new_block(c, UX_PICTURE, 0, parent, spacer ? UX_LAYER_INVISIBLE : c->layer);
    return b ? dn_new(c, b, parent, DN_PICTURE) : NULL;
}

/* _handle_pictures and _handle_vml_pictures: images[] are a:blip or v:imagedata */
static void handle_images(dx_ctx *c, const int *img, size_t n, int vml, dnl *refs)
{
    dn *parent = slot(c, get_level(c) - 1);
    size_t k;
    ux_buf v;
    if (!n) return;
    if (n > 1) parent = add_group(c, UX_GROUP_PICTURE, "group", parent, c->layer);
    if (!parent && n > 1) return;
    ux_buf_init(&v);
    for (k = 0; k < n; k++) {
        const ox_rel *rel = NULL;
        int spacer = 0;
        dn *pic;
        if ((vml ? xd_pattr(&c->x->x, img[k], "id", &v) : xd_pattr(&c->x->x, img[k], "embed", &v)) && v.p)
            rel = ox_rel_by_id(c->rels, c->nrels, v.p);
        if (rel && !rel->external) {
            double a = image_area(c, rel->target);
            spacer = a >= 0 && a <= SPACER_AREA;
        }
        pic = add_picture(c, parent, spacer);
        if (!pic || dnl_add(refs, pic)) { c->oom = 1; break; }
    }
    ux_buf_free(&v);
}

/* a w:drawing with a native chart */
static void handle_chart(dx_ctx *c, int drawing, dnl *refs)
{
    dn *parent = slot(c, get_level(c) - 1), *pic;
    int ch = desc_el(c->x, drawing, NS_C, "chart");
    const ox_rel *rel = NULL;
    ux_block *b;
    ux_buf v, x;
    ux_buf_init(&v);
    if (ch >= 0 && xd_pattr(&c->x->x, ch, "id", &v) && v.p) rel = ox_rel_by_id(c->rels, c->nrels, v.p);
    ux_buf_free(&v);
    b = new_block(c, UX_PICTURE, 1, parent, c->layer);
    if (!b) return;
    b->cls = NULL;
    ux_buf_init(&x);
    if (rel && !rel->external && ux_zip_find(&c->p->zip, rel->target) && !ox_read_part(c->p, rel->target, &x)) {
        b->cls = "other_chart";
        if (ux_chart_read_py(c->d, x.p ? x.p : "", x.n, b, 1)) c->oom = 1;
    }
    ux_buf_free(&x);
    pic = dn_new(c, b, parent, DN_PICTURE);
    if (!pic || dnl_add(refs, pic)) c->oom = 1;
}

/* ------------------------------------------------------------- text boxes */

/* _in_textbox: an ancestor named txbxContent or textbox */
static int in_textbox(const dx_dom *dm, int i)
{
    for (i = dm->x.n[i].parent; i > 0; i = dm->x.n[i].parent)
        if (xd_is(&dm->x, i, "txbxContent") || xd_is(&dm->x, i, "textbox")) return 1;
    return 0;
}

/* _is_in_mc_fallback_with_choice_txbx */
static int fallback_dup(const dx_dom *dm, int el)
{
    int fb = -1, i;
    for (i = dm->x.n[el].parent; i > 0; i = dm->x.n[i].parent) {
        if (is_el(dm, i, NS_MC, "Fallback")) fb = i;
        if (is_el(dm, i, NS_MC, "AlternateContent")) {
            int k;
            if (fb < 0) return 0;
            for (k = dm->x.n[i].child; k >= 0; k = dm->x.n[k].next)
                if (is_el(dm, k, NS_MC, "Choice") && desc_el(dm, k, NS_W, "txbxContent") >= 0) return 1;
            return 0;
        }
    }
    return 0;
}

typedef struct { int p; double pos; int has; size_t seq; } dx_tbp;

static int tbp_cmp(const void *a, const void *b)
{
    const dx_tbp *x = (const dx_tbp *)a, *y = (const dx_tbp *)b;
    if (x->has != y->has) return x->has ? -1 : 1;
    if (x->has && x->pos != y->pos) return x->pos < y->pos ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

/* _get_paragraph_position: the index among the w:p siblings (a parent always exists) */
static double para_position(const dx_dom *dm, int p)
{
    int k, i = 0;
    for (k = dm->x.n[dm->x.n[p].parent].child; k >= 0; k = dm->x.n[k].next) {
        if (k == p) return i;
        if (xd_is(&dm->x, k, "p")) i++;
    }
    return 0;
}

static void handle_text(dx_ctx *c, int p, int skip_empty, dnl *refs);

/* _handle_textbox_content over the elements found (txbxContent or w:p) */
static void textbox_content(dx_ctx *c, const int *els, size_t n, dnl *refs)
{
    long level = get_level(c);
    dn *g = add_group(c, UX_GROUP_SECTION, "textbox", slot(c, level - 1), c->layer), *orig;
    dx_tbp *all = NULL;
    size_t na = 0, ca = 0, k, start;
    unsigned char *seen;
    if (!g || dnl_add(refs, g)) { c->oom = 1; return; }
    orig = slot(c, level);
    set_slot(c, level, g);
    seen = (unsigned char *)calloc(c->x->x.count, 1);
    if (!seen) { c->oom = 1; return; }
    /* _collect_textbox_paragraphs: containers in order of first appearance */
    {
        int *cont = NULL;
        size_t nc = 0, j;
        size_t *cstart = NULL;
        dx_tbp *tmp = NULL;
        size_t nt = 0, ct = 0;
        int *ckey = NULL;
        for (k = 0; k < n; k++) {
            int el = els[k], key, q;
            if (seen[el]) continue;
            seen[el] = 1;
            if (xd_is(&c->x->x, el, "p")) {
                if (fallback_dup(c->x, el)) continue;
                key = 0;
                for (q = c->x->x.n[el].parent; q > 0; q = c->x->x.n[q].parent) {
                    /* "textbox", "shape" or "txbx" in the Clark tag: the local name, as the URIs have none */
                    const xd_node *nd = &c->x->x.n[q];
                    char nm[64];
                    size_t m = nd->nl < sizeof nm - 1 ? nd->nl : sizeof nm - 1;
                    memcpy(nm, nd->name, m);
                    nm[m] = '\0';
                    if (strstr(nm, "textbox") || strstr(nm, "shape") || strstr(nm, "txbx")) { key = q; break; }
                }
                for (j = 0; j < nc && ckey[j] != key; j++) {}
                if (j == nc) {
                    int *nk = (int *)realloc(ckey, (nc + 1) * sizeof *nk);
                    if (!nk) { c->oom = 1; break; }
                    ckey = nk;
                    ckey[nc++] = key;
                }
                if (nt == ct) {
                    size_t ncap = ct ? ct * 2 : 16;
                    dx_tbp *nv = (dx_tbp *)realloc(tmp, ncap * sizeof *nv);
                    if (!nv) { c->oom = 1; break; }
                    tmp = nv;
                    ct = ncap;
                }
                tmp[nt].p = el;
                tmp[nt].pos = para_position(c->x, el);
                tmp[nt].has = 1;
                tmp[nt].seq = j; /* the container, for now */
                nt++;
            } else {
                int d;
                if (is_el(c->x, el, NS_W, "txbxContent") && fallback_dup(c->x, el)) continue;
                for (j = 0; j < nc && ckey[j] != el; j++) {}
                if (j == nc) {
                    int *nk = (int *)realloc(ckey, (nc + 1) * sizeof *nk);
                    if (!nk) { c->oom = 1; break; }
                    ckey = nk;
                    ckey[nc++] = el;
                }
                for (d = xd_walk(&c->x->x, el, el); d >= 0; d = xd_walk(&c->x->x, el, d)) {
                    if (!is_el(c->x, d, NS_W, "p") || seen[d]) continue;
                    seen[d] = 1;
                    if (nt == ct) {
                        size_t ncap = ct ? ct * 2 : 16;
                        dx_tbp *nv = (dx_tbp *)realloc(tmp, ncap * sizeof *nv);
                        if (!nv) { c->oom = 1; break; }
                        tmp = nv;
                        ct = ncap;
                    }
                    tmp[nt].p = d;
                    tmp[nt].pos = para_position(c->x, d);
                    tmp[nt].has = 1;
                    tmp[nt].seq = j;
                    nt++;
                }
            }
        }
        /* group by container (in order of first appearance), sort each stably by position */
        cstart = (size_t *)calloc(nc + 1, sizeof *cstart);
        all = (dx_tbp *)malloc((nt ? nt : 1) * sizeof *all);
        if (!cstart || !all) c->oom = 1;
        if (!c->oom) {
            for (j = 0; j < nc; j++) {
                start = na;
                for (k = 0; k < nt; k++)
                    if (tmp[k].seq == j) {
                        all[na] = tmp[k];
                        all[na].seq = k;
                        na++;
                    }
                qsort(all + start, na - start, sizeof *all, tbp_cmp);
            }
        }
        (void)ca;
        free(cstart);
        free(tmp);
        free(ckey);
        free(cont);
    }
    for (k = 0; k < na && !c->oom; k++) {
        int p = all[k].p, d;
        int *imgs = NULL;
        size_t ni = 0, ci = 0;
        int vml = 0, drawing = 0;
        handle_text(c, p, 0, refs);
        for (d = xd_walk(&c->x->x, p, p); d >= 0; d = xd_walk(&c->x->x, p, d))
            if (is_el(c->x, d, NS_A, "blip")) {
                if (ni == ci) {
                    size_t nc2 = ci ? ci * 2 : 4;
                    int *nv = (int *)realloc(imgs, nc2 * sizeof *nv);
                    if (!nv) { c->oom = 1; break; }
                    imgs = nv;
                    ci = nc2;
                }
                imgs[ni++] = d;
            }
        if (!ni) {
            vml = 1;
            for (d = xd_walk(&c->x->x, p, p); d >= 0; d = xd_walk(&c->x->x, p, d))
                if (is_el(c->x, d, NS_V, "imagedata")) {
                    if (ni == ci) {
                        size_t nc2 = ci ? ci * 2 : 4;
                        int *nv = (int *)realloc(imgs, nc2 * sizeof *nv);
                        if (!nv) { c->oom = 1; break; }
                        imgs = nv;
                        ci = nc2;
                    }
                    imgs[ni++] = d;
                }
        }
        if (ni) {
            handle_images(c, imgs, ni, vml, refs);
        } else {
            drawing = desc_el(c->x, p, NS_W, "drawing") >= 0;
            if (drawing) add_picture(c, slot(c, get_level(c) - 1), 0); /* not in refs */
        }
        free(imgs);
    }
    free(all);
    free(seen);
    set_slot(c, level, orig);
}

/* ------------------------------------------------------------------- walk */

/* the namespace URI bound to prefix at el, NULL when unbound */
static int prefix_supported(const dx_dom *dm, int el, const char *prefix, size_t pn)
{
    static const char *const sup[] = {
        "http://schemas.openxmlformats.org/drawingml/2006/main", "http://purl.oclc.org/ooxml/drawingml/main",
        "http://schemas.openxmlformats.org/drawingml/2006/chart", "http://purl.oclc.org/ooxml/drawingml/chart",
        "http://schemas.openxmlformats.org/officeDocument/2006/relationships",
        "http://purl.oclc.org/ooxml/officeDocument/relationships",
        "http://schemas.openxmlformats.org/wordprocessingml/2006/main", "http://purl.oclc.org/ooxml/wordprocessingml/main",
        "http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing",
        "http://purl.oclc.org/ooxml/drawingml/wordprocessingDrawing",
        "http://schemas.openxmlformats.org/markup-compatibility/2006", "urn:schemas-microsoft-com:vml",
        "http://schemas.microsoft.com/office/word/2010/wordprocessingShape", "urn:schemas-microsoft-com:office:word",
        "http://schemas.microsoft.com/office/drawing/2010/main", "http://schemas.microsoft.com/office/word/2010/wordml", NULL};
    char q[80];
    ux_buf v;
    int i, r = 0;
    if (pn + 7 > sizeof q) return 0;
    memcpy(q, "xmlns:", 6);
    memcpy(q + 6, prefix, pn);
    q[6 + pn] = '\0';
    ux_buf_init(&v);
    for (i = el; i > 0; i = dm->x.n[i].parent)
        if (xd_qattr(&dm->x, i, q, &v)) {
            const char *const *s;
            for (s = sup; *s && !r; s++) r = v.p && !strcmp(v.p, *s);
            break;
        }
    ux_buf_free(&v);
    return r;
}

/* _select_alternate_content_branch: -1 for none */
static int ac_branch(const dx_dom *dm, int ac)
{
    int k;
    ux_buf v;
    ux_buf_init(&v);
    for (k = dm->x.n[ac].child; k >= 0; k = dm->x.n[k].next) {
        const char *s;
        int ok = 1;
        if (!is_el(dm, k, NS_MC, "Choice")) continue;
        s = xd_attr(&dm->x, k, "Requires", &v) && v.p ? v.p : "";
        while (*s && ok) {
            size_t l;
            while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
            l = strcspn(s, " \t\n\r");
            if (l) ok = prefix_supported(dm, k, s, l);
            s += l;
        }
        if (ok) { ux_buf_free(&v); return k; }
    }
    ux_buf_free(&v);
    return child_el(dm, ac, NS_MC, "Fallback");
}

/* _has_paragraph_text */
static int has_para_text(const dx_dom *dm, int p)
{
    int k;
    if (desc_el(dm, p, NS_W, "t") >= 0) return 1;
    for (k = xd_walk(&dm->x, p, p); k >= 0; k = xd_walk(&dm->x, p, k))
        if (is_el(dm, k, NS_W, "sym") || is_el(dm, k, NS_M, "oMath")) {
            int a = anc_el(dm, k, NS_W, "p");
            if (a == p) return 1;
        }
    return 0;
}

typedef struct { int *v; size_t n, cap; } ixl;

static void ixl_add(dx_ctx *c, ixl *l, int i)
{
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 8;
        int *nv = (int *)realloc(l->v, nc * sizeof *nv);
        if (!nv) { c->oom = 1; return; }
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n++] = i;
}

/* the textbox elements of el (_TEXTBOX_XPATH, then _ALT_TEXTBOX_XPATH), in document order */
static void textbox_els(dx_ctx *c, int el, int alt, ixl *o)
{
    int k;
    for (k = xd_walk(&c->x->x, el, el); k >= 0; k = xd_walk(&c->x->x, el, k)) {
        if (!alt) {
            if (is_el(c->x, k, NS_W, "txbxContent") ||
                (is_el(c->x, k, NS_W, "p") && anc_below(c->x, k, el, NS_V, "textbox")))
                ixl_add(c, o, k);
        } else if (is_el(c->x, k, NS_W, "p")) {
            if (anc_below(c->x, k, el, NS_WPS, "txbx") || anc_below(c->x, k, el, NS_W10, "wrap"))
                ixl_add(c, o, k);
            else if (anc_below(c->x, k, el, NS_W, "txbxContent")) { /* .//v:textbox//w:txbxContent//w:p */
                int a;
                for (a = c->x->x.n[k].parent; a > 0 && a != el; a = c->x->x.n[a].parent)
                    if (is_el(c->x, a, NS_W, "txbxContent") && anc_below(c->x, a, el, NS_V, "textbox")) {
                        ixl_add(c, o, k);
                        break;
                    }
            }
        }
    }
}

/* _SHAPE_TEXT_XPATH: the a:t not yet processed */
static void shape_text_els(dx_ctx *c, int el, ixl *o)
{
    int k, body_pr = desc_el(c->x, el, NS_A, "bodyPr") >= 0;
    if (body_pr) {
        for (k = 1; (size_t)k < c->x->x.count; k++)
            if (is_el(c->x, k, NS_A, "t") && !c->x->done[k]) ixl_add(c, o, k);
        return;
    }
    for (k = xd_walk(&c->x->x, el, el); k >= 0; k = xd_walk(&c->x->x, el, k))
        if (is_el(c->x, k, NS_A, "t") && anc_below(c->x, k, el, NS_A, "txBody") && !c->x->done[k]) ixl_add(c, o, k);
}

static void textboxes(dx_ctx *c, int el, dnl *refs)
{
    ixl raw = {0}, tb = {0};
    size_t k;
    textbox_els(c, el, 0, &raw);
    if (!raw.n) {
        textbox_els(c, el, 1, &raw);
        if (!raw.n) {
            ixl st = {0};
            shape_text_els(c, el, &st);
            if (st.n) {
                ux_buf t;
                size_t a, l;
                int first = 1;
                c->x->done[el] = 1;
                ux_buf_init(&t);
                for (k = 0; k < st.n; k++) {
                    size_t tn;
                    const char *ts = xd_text(&c->x->x, st.v[k], &tn);
                    c->x->done[st.v[k]] = 1;
                    if (!tn) continue;
                    if (!first) ux_buf_putc(&t, ' ');
                    first = 0;
                    ux_buf_put(&t, ts, tn);
                }
                py_strip(t.p ? t.p : "", t.n, &a, &l, 1, 1);
                if (l) {
                    dn *g = add_group(c, UX_GROUP_SECTION, "shape-text", slot(c, get_level(c) - 1), c->layer);
                    if (!g || dnl_add(refs, g)) c->oom = 1;
                    else add_text(c, UX_PARAGRAPH, 0, DN_TEXT, g, t.p, t.n, 0, NULL, c->layer);
                }
                ux_buf_free(&t);
            }
            free(st.v);
        }
    }
    for (k = 0; k < raw.n; k++)
        if (!c->x->done[raw.v[k]]) ixl_add(c, &tb, raw.v[k]);
    if (tb.n) {
        c->x->done[el] = 1;
        for (k = 0; k < tb.n; k++) {
            int d;
            c->x->done[tb.v[k]] = 1;
            for (d = xd_walk(&c->x->x, tb.v[k], tb.v[k]); d >= 0; d = xd_walk(&c->x->x, tb.v[k], d))
                if (is_el(c->x, d, NS_W, "p")) c->x->done[d] = 1;
        }
        textbox_content(c, tb.v, tb.n, refs);
    }
    free(raw.v);
    free(tb.v);
}

/* _walk_linear over the children of container */
static int walk(dx_ctx *c, int container, dnl *refs)
{
    int el;
    if (container < 0) return 0;
    if (++c->depth > 64) {
        c->depth--;
        return 0;
    }
    for (el = c->x->x.n[container].child; el >= 0 && !c->oom; el = c->x->x.n[el].next) {
        ixl blips = {0}, vml = {0}, draw = {0};
        int k, is_p = is_el(c->x, el, NS_W, "p"), is_tbl = xd_is(&c->x->x, el, "tbl"), is_sdt = xd_is(&c->x->x, el, "sdt");
        if (xd_is(&c->x->x, el, "AlternateContent")) {
            walk(c, ac_branch(c->x, el), refs);
            continue;
        }
        for (k = xd_walk(&c->x->x, el, el); k >= 0; k = xd_walk(&c->x->x, el, k)) {
            if (is_el(c->x, k, NS_A, "blip") && !in_textbox(c->x, k)) ixl_add(c, &blips, k);
            else if (is_el(c->x, k, NS_W, "drawing") && !in_textbox(c->x, k)) ixl_add(c, &draw, k);
            else if (is_el(c->x, k, NS_V, "imagedata") && !in_textbox(c->x, k)) ixl_add(c, &vml, k);
        }
        if (!is_tbl && !is_sdt && !c->x->done[el]) textboxes(c, el, refs);
        if (is_tbl) {
            handle_table(c, el, refs);
        } else if (is_sdt) {
            walk(c, child_el(c->x, el, NS_W, "sdtContent"), refs);
        } else if (blips.n) {
            handle_images(c, blips.v, blips.n, 0, refs);
            if (is_p && has_para_text(c->x, el)) handle_text(c, el, 0, refs);
        } else if (vml.n) {
            handle_images(c, vml.v, vml.n, 1, refs);
            if (is_p && has_para_text(c->x, el)) handle_text(c, el, 0, refs);
        } else if (draw.n) {
            size_t j;
            int other = 0;
            for (j = 0; j < draw.n; j++) {
                if (desc_el(c->x, draw.v[j], NS_C, "chart") >= 0) handle_chart(c, draw.v[j], refs);
                else other = 1;
            }
            if (other) add_picture(c, slot(c, get_level(c) - 1), 0); /* rendered with LibreOffice, not in refs */
            if (is_p && has_para_text(c->x, el)) handle_text(c, el, 1, refs);
        } else if (is_p) {
            handle_text(c, el, 0, refs);
        }
        free(blips.v);
        free(vml.v);
        free(draw.v);
    }
    c->depth--;
    return 0;
}

/* ------------------------------------------------------- headers, footers */

typedef struct {
    dx_dom dom;
    const char *path;
    ox_rel *rels;
    size_t nrels;
} dx_part;

/* switch the part being read */
static void use_part(dx_ctx *c, dx_dom *dm, const ox_rel *rels, size_t n)
{
    c->x = dm;
    c->rels = rels;
    c->nrels = n;
}

/* python-docx Paragraph.text (with w:sym) not blank */
static int para_has_text(dx_ctx *c, int p)
{
    ux_buf t;
    int r;
    ux_buf_init(&t);
    para_text_plain(c, p, &t);
    r = !py_blank(t.p ? t.p : "", t.n) || desc_el(c->x, p, NS_W, "sym") >= 0;
    ux_buf_free(&t);
    return r;
}

static void hdr_ftr_part(dx_ctx *c, const char *path, const char *name, const char ***emitted, size_t *ne)
{
    dx_dom dm;
    ox_rel *rels;
    size_t nr, k;
    int root, el, any = 0;
    const char **ne2;
    for (k = 0; k < *ne; k++)
        if (!strcmp((*emitted)[k], path)) return;
    ne2 = (const char **)realloc((void *)*emitted, (*ne + 1) * sizeof *ne2);
    if (!ne2) { c->oom = 1; return; }
    *emitted = ne2;
    (*emitted)[(*ne)++] = path;
    if (dom_load(c->p, &dm, path) || !dm.ok) { dom_free(&dm); return; }
    nr = ox_read_rels(c->p, path, &rels);
    use_part(c, &dm, rels, nr);
    root = dm.x.n[0].child;
    for (el = root >= 0 ? dm.x.n[root].child : -1; el >= 0 && !any; el = dm.x.n[el].next) {
        if (is_el(&dm, el, NS_W, "p") && para_has_text(c, el)) any = 1;
        else if (is_el(&dm, el, NS_W, "tbl")) any = 1;
    }
    if (!any && root >= 0) any = has_blip(c, root);
    if (!any && root >= 0) /* .//w:txbxContent|.//v:textbox//w:p|.//wps:txbx//w:p|.//a:p//a:t */
        for (el = xd_walk(&dm.x, root, root); el >= 0 && !any; el = xd_walk(&dm.x, root, el))
            any = is_el(&dm, el, NS_W, "txbxContent") ||
                  (is_el(&dm, el, NS_W, "p") && (anc_below(&dm, el, root, NS_V, "textbox") || anc_below(&dm, el, root, NS_WPS, "txbx"))) ||
                  (is_el(&dm, el, NS_A, "t") && anc_below(&dm, el, root, NS_A, "p"));
    if (any) {
        dn *g;
        clear_slots_from(c, -1);
        PARENT(c, -1) = NULL;
        c->level = 0;
        c->ls.n_nested = 0;
        g = add_group(c, UX_GROUP_SECTION, name, NULL, c->layer);
        set_slot(c, 0, g);
        c->force_new_code_block = 1;
        c->pending_code_blank_lines = 0;
        {
            dnl r = {0};
            walk(c, root, &r);
            free(r.v);
        }
    }
    dom_free(&dm);
}

/* the part of a headerReference/footerReference of this type in sections[0..s], NULL */
static const char *hf_target(dx_ctx *c, dx_dom *body, const int *sect, size_t s, const char *ref, const char *type)
{
    ux_buf v;
    const char *r = NULL;
    size_t i = s + 1;
    ux_buf_init(&v);
    while (i-- > 0 && !r) {
        int k;
        for (k = body->x.n[sect[i]].child; k >= 0; k = body->x.n[k].next) {
            const ox_rel *rel;
            if (!is_el(body, k, NS_W, ref) || !xd_attr(&body->x, k, "type", &v) || !v.p || strcmp(v.p, type)) continue;
            if (xd_pattr(&body->x, k, "id", &v) && v.p && (rel = ox_rel_by_id(c->main_rels, c->n_main_rels, v.p)) != NULL &&
                !rel->external && ux_zip_find(&c->p->zip, rel->target))
                r = rel->target;
            break;
        }
        if (k >= 0) break; /* defined here (even if unreadable) */
    }
    ux_buf_free(&v);
    return r;
}

static void headers_footers(dx_ctx *c, dx_dom *body, int even_odd)
{
    int *sect = NULL, k, root = body->x.n[0].child, bd = root >= 0 ? child_el(body, root, NS_W, "body") : -1;
    size_t ns = 0, cs = 0, s, ne = 0;
    const char **emitted = NULL;
    dx_lstate saved = c->ls;
    long level = c->level;
    int layer = c->layer;
    dx_nested *nested_copy = NULL;
    if (bd < 0) return;
    /* ./w:body/w:p/w:pPr/w:sectPr | ./w:body/w:sectPr, in document order */
    for (k = body->x.n[bd].child; k >= 0; k = body->x.n[k].next) {
        int sp = -1;
        if (is_el(body, k, NS_W, "p")) sp = wpath(body, k, "pPr/sectPr");
        else if (is_el(body, k, NS_W, "sectPr")) sp = k;
        if (sp < 0) continue;
        if (ns == cs) {
            size_t nc = cs ? cs * 2 : 4;
            int *nv = (int *)realloc(sect, nc * sizeof *nv);
            if (!nv) { c->oom = 1; free(sect); return; }
            sect = nv;
            cs = nc;
        }
        sect[ns++] = sp;
    }
    if (saved.n_nested) {
        nested_copy = (dx_nested *)malloc(saved.n_nested * sizeof *nested_copy);
        if (!nested_copy) { c->oom = 1; free(sect); return; }
        memcpy(nested_copy, saved.nested, saved.n_nested * sizeof *nested_copy);
    }
    c->ls.nested = nested_copy; /* the walk may grow it: saved.nested stays for the restore */
    c->ls.cap_nested = saved.n_nested;
    c->layer = UX_LAYER_FURNITURE;
    for (s = 0; s < ns && !c->oom; s++) {
        static const char *const refs[2] = {"headerReference", "footerReference"};
        static const char *const names[2] = {"page header", "page footer"};
        int h, title_pg;
        ux_buf v;
        int tp = child_el(body, sect[s], NS_W, "titlePg");
        ux_buf_init(&v);
        title_pg = tp >= 0 && onoff(body, tp, &v);
        ux_buf_free(&v);
        for (h = 0; h < 2; h++) {
            const char *t;
            if (title_pg && (t = hf_target(c, body, sect, s, refs[h], "first")) != NULL)
                hdr_ftr_part(c, t, names[h], &emitted, &ne);
            if ((t = hf_target(c, body, sect, s, refs[h], "default")) != NULL) hdr_ftr_part(c, t, names[h], &emitted, &ne);
            if (even_odd && (t = hf_target(c, body, sect, s, refs[h], "even")) != NULL)
                hdr_ftr_part(c, t, names[h], &emitted, &ne);
        }
    }
    free((void *)emitted);
    free(sect);
    free(c->ls.nested);
    /* docling keeps the list history; only the parents and the level come back */
    {
        dx_lstate now = c->ls;
        c->ls = saved;
        c->ls.prev_numid = now.prev_numid;
        c->ls.prev_indent = now.prev_indent;
        c->ls.level_at_new_list = now.level_at_new_list;
        c->ls.level_start_ilevel = now.level_start_ilevel;
        c->ls.last_list_left_indent = now.last_list_left_indent;
        c->ls.last_list_group = now.last_list_group;
        c->ls.last_list_group_parent = now.last_list_group_parent;
        c->ls.last_list_group_numid = now.last_list_group_numid;
        c->ls.n_nested = 0;
    }
    c->force_new_code_block = 1;
    c->pending_code_blank_lines = 0;
    c->layer = layer;
    c->level = level;
}

/* -------------------------------------------------------- footnotes, endnotes */

static void notes(dx_ctx *c, const char *suffix, const char *tag)
{
    const ox_rel *rel = ox_rel_by_type(c->main_rels, c->n_main_rels, suffix);
    dx_dom dm;
    ox_rel *rels;
    size_t nr;
    int root, note;
    ux_buf v;
    if (!rel || !ux_zip_find(&c->p->zip, rel->target)) return;
    if (dom_load(c->p, &dm, rel->target) || !dm.ok) { dom_free(&dm); return; }
    nr = ox_read_rels(c->p, rel->target, &rels);
    use_part(c, &dm, rels, nr);
    ux_buf_init(&v);
    root = dm.x.n[0].child;
    for (note = root >= 0 ? dm.x.n[root].child : -1; note >= 0 && !c->oom; note = dm.x.n[note].next) {
        int p, links = 0;
        size_t np = 0, k;
        dx_content *els = NULL;
        ux_buf all;
        if (!is_el(&dm, note, NS_W, tag)) continue;
        if (xd_attr(&dm.x, note, "type", &v) && v.p &&
            (!strcmp(v.p, "separator") || !strcmp(v.p, "continuationSeparator") || !strcmp(v.p, "continuationNotice")))
            continue;
        ux_buf_init(&all);
        for (p = xd_walk(&dm.x, note, note); p >= 0; p = xd_walk(&dm.x, note, p)) {
            int sty, chain[MAX_STYLE_DEPTH], n;
            dx_content ct, *ne;
            size_t a, l;
            if (!is_el(&dm, p, NS_W, "p")) continue;
            sty = para_style(c, p, &v);
            n = style_chain(c, sty, chain);
            if (hidden_para(c, p, chain, n)) continue;
            content_init(&ct);
            if (para_content(c, p, 1, chain, n, &ct)) c->oom = 1;
            py_strip(ct.text.p ? ct.text.p : "", ct.text.n, &a, &l, 1, 1);
            if (!l) { content_free(&ct); continue; }
            if (np) ux_buf_putc(&all, ' ');
            ux_buf_put(&all, ct.text.p + a, l);
            ne = (dx_content *)realloc(els, (np + 1) * sizeof *ne);
            if (!ne) { c->oom = 1; content_free(&ct); break; }
            els = ne;
            content_init(&els[np]);
            if (para_elements(&ct, &els[np])) c->oom = 1;
            for (k = 0; k < els[np].n; k++)
                if (els[np].v[k].href) links = 1;
            np++;
            content_free(&ct);
        }
        if (np && !links) {
            add_text(c, UX_PARAGRAPH, 4, DN_TEXT, NULL, all.p, all.n, 0, NULL, UX_LAYER_FURNITURE);
        } else if (np) {
            dn *g = add_group(c, UX_GROUP_INLINE, "group", NULL, UX_LAYER_FURNITURE);
            size_t j;
            for (j = 0; j < np && g; j++)
                for (k = 0; k < els[j].n; k++) {
                    ux_buf t;
                    ux_buf_init(&t);
                    if (j && !k) ux_buf_putc(&t, ' ');
                    ux_buf_put(&t, els[j].text.p + els[j].v[k].off, els[j].v[k].len);
                    add_text(c, UX_PARAGRAPH, 4, DN_TEXT, g, t.p ? t.p : "", t.n, els[j].v[k].fmt, els[j].v[k].href,
                             UX_LAYER_FURNITURE);
                    ux_buf_free(&t);
                }
        }
        for (k = 0; k < np; k++) content_free(&els[k]);
        free(els);
        ux_buf_free(&all);
    }
    ux_buf_free(&v);
    dom_free(&dm);
}

/* ---------------------------------------------------------------- comments */

/* python-docx's datetime, as isoformat(timespec='milliseconds') */
static void comment_time(const char *s, ux_buf *o)
{
    int y, mo, d, h, mi, sec, n = 0;
    char frac[8] = "000", tz[8] = "";
    const char *q;
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d%n", &y, &mo, &d, &h, &mi, &sec, &n) != 6) return;
    q = s + n;
    if (*q == '.') {
        int i = 0;
        q++;
        while (isdigit((unsigned char)*q)) {
            if (i < 3) frac[i++] = *q;
            q++;
        }
    }
    if (*q == 'Z') strcpy(tz, "+00:00");
    else if ((*q == '+' || *q == '-') && strlen(q) >= 6) snprintf(tz, sizeof tz, "%.6s", q);
    ux_buf_printf(o, "%04d-%02d-%02dT%02d:%02d:%02d.%s%s", y, mo, d, h, mi, sec, frac, tz);
}

static void comments(dx_ctx *c)
{
    const ox_rel *rel = ox_rel_by_type(c->main_rels, c->n_main_rels, "/comments");
    dx_dom dm;
    int root, cm;
    ux_buf v;
    if (!rel || !ux_zip_find(&c->p->zip, rel->target)) return;
    if (dom_load(c->p, &dm, rel->target) || !dm.ok) { dom_free(&dm); return; }
    use_part(c, &dm, NULL, 0);
    ux_buf_init(&v);
    root = dm.x.n[0].child;
    for (cm = root >= 0 ? dm.x.n[root].child : -1; cm >= 0 && !c->oom; cm = dm.x.n[cm].next) {
        ux_buf meta, text, full;
        int p, first = 1;
        size_t a, l, k, nt = 0;
        long id = 0;
        char ids[32], name[48];
        dn *g;
        const ux_block **tg = NULL;
        if (!is_el(&dm, cm, NS_W, "comment")) continue;
        ux_buf_init(&meta);
        ux_buf_init(&text);
        ux_buf_init(&full);
        if (xd_attr(&dm.x, cm, "author", &v) && v.p && v.n) {
            ux_buf_puts(&meta, "author: ");
            ux_buf_put(&meta, v.p, v.n);
            if (xd_attr(&dm.x, cm, "initials", &v) && v.p && v.n) {
                ux_buf_puts(&meta, " (");
                ux_buf_put(&meta, v.p, v.n);
                ux_buf_putc(&meta, ')');
            }
        }
        if (xd_attr(&dm.x, cm, "date", &v) && v.p && v.n) {
            ux_buf ts;
            ux_buf_init(&ts);
            comment_time(v.p, &ts);
            if (ts.n) {
                if (meta.n) ux_buf_puts(&meta, ", ");
                ux_buf_puts(&meta, "time: ");
                ux_buf_put(&meta, ts.p, ts.n);
            }
            ux_buf_free(&ts);
        }
        for (p = dm.x.n[cm].child; p >= 0; p = dm.x.n[p].next) {
            if (!is_el(&dm, p, NS_W, "p")) continue;
            if (!first) ux_buf_putc(&text, '\n');
            first = 0;
            para_text_plain(c, p, &text);
        }
        py_strip(text.p ? text.p : "", text.n, &a, &l, 1, 1);
        if (meta.n) {
            ux_buf_putc(&full, '[');
            ux_buf_put(&full, meta.p, meta.n);
            ux_buf_putc(&full, ']');
            if (l) ux_buf_puts(&full, ": ");
        }
        if (l) ux_buf_put(&full, text.p + a, l);
        if (!full.n) goto next;
        if (xd_attr(&dm.x, cm, "id", &v) && v.p) py_int(v.p, &id);
        snprintf(ids, sizeof ids, "%ld", id);
        snprintf(name, sizeof name, "comment-%ld", id);
        g = add_group(c, UX_GROUP_COMMENT, name, NULL, UX_LAYER_NOTES);
        if (!g) goto next;
        add_text(c, UX_PARAGRAPH, 0, DN_TEXT, g, full.p, full.n, 0, NULL, UX_LAYER_NOTES);
        for (k = 0; k < c->ncrec; k++) { /* the items of the paragraphs it marks */
            const dx_crec *r = &c->crec[k];
            size_t j, i;
            int hit = 0;
            for (j = 0; j < r->n_ids && !hit; j++) {
                long rid;
                hit = py_int(r->ids[j], &rid) ? rid == id : !strcmp(r->ids[j], ids);
            }
            if (!hit) continue;
            for (j = 0; j < r->items.n; j++) {
                dn *it = r->items.v[j];
                const ux_block **nt2;
                if (!DN_IS_ITEM(it->kind) || it->gone) continue;
                for (i = 0; i < nt && tg[i] != it->b; i++) {}
                if (i < nt) continue;
                nt2 = (const ux_block **)ux_arena_realloc(&c->d->arena, (void *)tg, nt * sizeof *tg, (nt + 1) * sizeof *tg);
                if (!nt2) { c->oom = 1; break; }
                tg = nt2;
                tg[nt++] = it->b;
            }
        }
        g->b->targets = tg;
        g->b->n_targets = nt;
    next:
        ux_buf_free(&meta);
        ux_buf_free(&text);
        ux_buf_free(&full);
    }
    ux_buf_free(&v);
    dom_free(&dm);
}

/* ------------------------------------------------------------------ entry */

static const char *dx_memmem(const char *h, size_t hn, const char *nd, size_t nn)
{
    size_t i;
    if (nn > hn) return NULL;
    for (i = 0; i + nn <= hn; i++)
        if (h[i] == nd[0] && !memcmp(h + i, nd, nn)) return h + i;
    return NULL;
}

static int part_has_vanish(ox_pkg *p)
{
    size_t k;
    for (k = 0; k < p->zip.n_entries; k++) {
        const ux_zip_entry *e = &p->zip.entries[k];
        ux_buf b;
        int r;
        if (e->name_len < 4 || strcmp(e->name + e->name_len - 4, ".xml") || e->usize > ((uint64_t)64 << 20)) continue;
        ux_buf_init(&b);
        r = !ux_zip_peek(&p->zip, e, &b, (size_t)e->usize) && b.p && b.n >= 6 && dx_memmem(b.p, b.n, "vanish", 6);
        ux_buf_free(&b);
        if (r) return 1;
    }
    return 0;
}

/* the XML comments (<!-- -->) of the main part, as text items in the notes */
static void xml_comments(dx_ctx *c, const dx_dom *dm)
{
    const char *s = dm->x.x.s, *e = s + dm->x.x.n, *q;
    while (s && (q = dx_memmem(s, (size_t)(e - s), "<!--", 4)) != NULL) {
        const char *end = dx_memmem(q + 4, (size_t)(e - q - 4), "-->", 3);
        size_t a, l;
        if (!end) break;
        py_strip(q + 4, (size_t)(end - q - 4), &a, &l, 1, 1);
        if (l) add_text(c, UX_PARAGRAPH, 0, DN_TEXT, NULL, q + 4 + a, l, 0, NULL, UX_LAYER_NOTES);
        s = end + 3;
    }
}

int ux_parse_docx(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ox_pkg p;
    dx_ctx *c;
    ox_rel *rels;
    size_t nr, k;
    const ox_rel *r;
    const char *mainp;
    dx_dom body;
    int rc, even_odd = 0;
    if ((rc = ox_pkg_open(&p, data, len, o, doc, err)) != 0) return rc;
    c = (dx_ctx *)calloc(1, sizeof *c);
    if (!c) { ux_zip_close(&p.zip); return UX_E_NOMEM; }
    c->p = &p;
    c->d = doc;
    doc->tree = 1;
    c->def_para = c->def_char = -1;
    c->layer = UX_LAYER_BODY;
    c->layer_around_hidden = -1;
    c->last_numid = NONE;
    c->ls.prev_numid = c->ls.prev_indent = NONE;
    c->ls.level_at_new_list = NONE;
    c->ls.last_list_group_numid = NONE;
    for (k = 0; k < sizeof c->numbered_headers / sizeof c->numbered_headers[0]; k++) c->numbered_headers[k] = -1;
    mainp = ox_main_part(&p, "word/document.xml");
    nr = ox_read_rels(&p, mainp, &rels);
    c->main_rels = rels;
    c->n_main_rels = nr;
    c->main_path = mainp;
    if ((r = ox_rel_by_type(rels, nr, "/styles")) != NULL && ux_zip_find(&p.zip, r->target)) read_styles(c, r->target);
    if ((r = ox_rel_by_type(rels, nr, "/numbering")) != NULL && ux_zip_find(&p.zip, r->target)) read_numbering(c, r->target);
    if ((r = ox_rel_by_type(rels, nr, "/settings")) != NULL && ux_zip_find(&p.zip, r->target)) {
        dx_dom sd;
        if (!dom_load(&p, &sd, r->target) && sd.ok) {
            int root = sd.x.n[0].child, e = root >= 0 ? child_el(&sd, root, NS_W, "evenAndOddHeaders") : -1;
            ux_buf v;
            ux_buf_init(&v);
            even_odd = e >= 0 && onoff(&sd, e, &v);
            ux_buf_free(&v);
        }
        dom_free(&sd);
    }
    c->uses_hidden = part_has_vanish(&p);
    rc = dom_load(&p, &body, mainp);
    if (!rc && body.ok) {
        int root = body.x.n[0].child, bd = root >= 0 ? child_el(&body, root, NS_W, "body") : -1;
        dnl refs = {0};
        use_part(c, &body, rels, nr);
        walk(c, bd, &refs);
        free(refs.v);
        headers_footers(c, &body, even_odd);
        use_part(c, &body, rels, nr);
        comments(c);
        xml_comments(c, &body);
        notes(c, "/footnotes", "footnote");
        notes(c, "/endnotes", "endnote");
        for (k = 0; k < c->deferred.n; k++) { /* _delete_deferred_empty_paragraphs */
            c->deferred.v[k]->gone = 1;
            c->deferred.v[k]->b->kind = UX_PAGEBREAK;
        }
    } else if (!rc) {
        ux_doc_warn(doc, UX_E_FMT, 0, "docx: the main document part is missing or empty");
    }
    if (c->oom) rc = UX_E_NOMEM;
    dom_free(&body);
    dom_free(&c->sd);
    dom_free(&c->nd);
    for (k = 0; k < c->ncrec; k++) {
        free(c->crec[k].ids);
        free(c->crec[k].items.v);
    }
    free(c->crec);
    free(c->sty);
    free(c->nums);
    free(c->abss);
    free(c->cnt);
    free(c->hcnt);
    free(c->started);
    free(c->ls.nested);
    free(c->deferred.v);
    free(c);
    ux_zip_close(&p.zip);
    return rc;
}
