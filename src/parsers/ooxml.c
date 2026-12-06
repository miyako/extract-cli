/* ooxml.c - Office Open XML: docx, xlsx, pptx.
 *
 * Shared: ZIP package, relationship resolution, expansion budget.
 * docx: heading levels from styles (Title, Heading N, outlineLvl), lists from
 *       numbering (bullet vs numbered, ilvl depth), tables with gridSpan and
 *       vMerge, tabs and breaks, mc:AlternateContent read once (Choice).
 * xlsx: sheets in workbook order, shared strings with runs in document order
 *       and phonetic runs (rPh) skipped, real cell positions from "r", dates
 *       from number formats, merged cells.
 * pptx: slides in sldIdLst order, as docling's backend (see the pptx part).
 */
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "office.h"
#include "extract/utf.h"
#include "extract/xml.h"
#include "xdom.h"
#include "extract/zip.h"

/* ---------------------------------------------------------------- package */

typedef struct {
    char *id, *type, *target; /* target resolved to a package path */
    int   external;
} ox_rel;

typedef struct {
    ux_zip               zip;
    ux_doc              *doc;
    const ux_parse_opts *o;
    ux_err              *err;
    size_t               budget; /* remaining decompressed bytes */
    int                  depth;
} ox_pkg;

static char *dupn(ux_doc *d, const char *s, size_t n) { return ux_arena_strndup(&d->arena, s, n); }

static int read_part(ox_pkg *p, const char *path, ux_buf *out)
{
    const ux_zip_entry *e = ux_zip_find(&p->zip, path);
    int rc;
    if (!e) return ux_fail(p->err, UX_E_FMT, UX_NOPOS, "ooxml: missing part %s", path);
    rc = ux_zip_read(&p->zip, e, out, p->budget, p->err);
    if (rc == UX_E_CAP)
        return ux_fail(p->err, UX_E_CAP, UX_NOPOS, "ooxml: decompressed size exceeds the cap (zip bomb?)");
    if (rc) return rc;
    p->budget -= out->n < p->budget ? out->n : p->budget;
    return 0;
}

/* Resolve target relative to the directory of part ("word/document.xml"). */
static char *resolve(ux_doc *d, const char *part, const char *target)
{
    char tmp[1024];
    size_t n = 0, i;
    const char *slash;
    if (target[0] == '/') return dupn(d, target + 1, strlen(target + 1));
    slash = strrchr(part, '/');
    if (slash) {
        n = (size_t)(slash - part) + 1;
        if (n >= sizeof tmp) n = 0;
        memcpy(tmp, part, n);
    }
    for (i = 0; target[i] && n < sizeof tmp - 1;) {
        if (!strncmp(target + i, "../", 3)) {
            if (n) { /* drop the last directory */
                n--;
                while (n && tmp[n - 1] != '/') n--;
            }
            i += 3;
        } else if (!strncmp(target + i, "./", 2)) {
            i += 2;
        } else {
            tmp[n++] = target[i++];
        }
    }
    return dupn(d, tmp, n);
}

/* Parse the relationships of part; returns count (0 if none). */
static size_t read_rels(ox_pkg *p, const char *part, ox_rel **out)
{
    char path[1100];
    const char *slash = strrchr(part, '/');
    ux_buf b, v;
    ux_xml x;
    size_t n = 0, cap = 0;
    ox_rel *rels = NULL;
    int ev;
    ux_err sink;
    ux_err *saved = p->err;
    *out = NULL;
    if (slash) snprintf(path, sizeof path, "%.*s_rels/%s.rels", (int)(slash - part + 1), part, slash + 1);
    else snprintf(path, sizeof path, "_rels/%s.rels", part);
    ux_buf_init(&b);
    ux_buf_init(&v);
    p->err = &sink; /* missing rels are normal */
    if (!ux_zip_find(&p->zip, path) || read_part(p, path, &b)) {
        p->err = saved;
        ux_buf_free(&b);
        return 0;
    }
    p->err = saved;
    ux_xml_init(&x, b.p, b.n, 64);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
        ox_rel *r;
        if (ev != UX_XML_START || !ux_xml_is(&x, "Relationship")) continue;
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 16;
            ox_rel *nr = (ox_rel *)ux_arena_realloc(&p->doc->arena, rels, cap * sizeof *nr, nc * sizeof *nr);
            if (!nr) break;
            rels = nr;
            cap = nc;
        }
        r = &rels[n];
        memset(r, 0, sizeof *r);
        if (ux_xml_attr(&x, "Id", &v)) r->id = dupn(p->doc, v.p, v.n);
        if (ux_xml_attr(&x, "Type", &v)) r->type = dupn(p->doc, v.p, v.n);
        if (ux_xml_attr(&x, "TargetMode", &v)) r->external = v.n == 8 && !memcmp(v.p, "External", 8);
        if (ux_xml_attr(&x, "Target", &v))
            r->target = r->external ? dupn(p->doc, v.p, v.n) : resolve(p->doc, part, v.p);
        if (r->id && r->type && r->target) n++;
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&v);
    *out = rels;
    return n;
}

static const ox_rel *rel_by_id(const ox_rel *r, size_t n, const char *id)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!strcmp(r[i].id, id)) return &r[i];
    return NULL;
}

static const ox_rel *rel_by_type(const ox_rel *r, size_t n, const char *suffix)
{
    size_t i, sl = strlen(suffix);
    for (i = 0; i < n; i++) {
        size_t tl = strlen(r[i].type);
        if (!r[i].external && tl >= sl && !strcmp(r[i].type + tl - sl, suffix)) return &r[i];
    }
    return NULL;
}

/* Main part from the package relationships, with conventional fallbacks. */
static const char *main_part(ox_pkg *p, const char *fallback)
{
    ox_rel *rels;
    size_t n = read_rels(p, "", &rels);
    const ox_rel *r = rel_by_type(rels, n, "/officeDocument");
    if (r && ux_zip_find(&p->zip, r->target)) return r->target;
    return fallback;
}

static int pkg_open(ox_pkg *p, const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    memset(p, 0, sizeof *p);
    p->doc = doc;
    p->o = o;
    p->err = err;
    /* the whole package may expand to at most max_bytes (default 512 MiB) and
     * 200x its compressed size, whichever is smaller */
    p->budget = o->max_bytes ? o->max_bytes : (size_t)1 << 30;
    if (len < p->budget / 200) p->budget = len * 200 > ((size_t)64 << 20) ? len * 200 : ((size_t)64 << 20);
    if (data[0] == 0xD0 && data[1] == 0xCF)
        return ux_fail(err, UX_E_PASSWORD, 0, "ooxml: encrypted package (password-protected Office files are not supported yet)");
    return ux_zip_open(&p->zip, data, len, err);
}

/* Trim, then add the block if it has content. */
static ux_block *add_trimmed(ux_doc *d, ux_kind kind, int level, const char *s, size_t n)
{
    while (n && ux_is_space((unsigned char)*s)) { s++; n--; }
    while (n && ux_is_space((unsigned char)s[n - 1])) n--;
    if (!n) return NULL;
    return ux_doc_add_text(d, kind, level, s, n);
}

/* Grid of strings built row by row with spans; spanned positions repeat text. */
typedef struct {
    ux_str *cells;      /* rows x cap_cols, grown as needed */
    size_t  rows, cols, cap_rows, cap_cols;
    size_t  header_rows;
    ux_block **chains;  /* docx: the blocks of each cell (NULL until a cell has some) */
    unsigned char *rich;/* docx: the cell is a rich cell */
} ox_grid;

static int grid_set(ox_grid *g, ux_doc *d, size_t r, size_t c, ux_str s)
{
    if (c >= 4096 || r >= 1000000) return 0;
    if (c >= g->cap_cols || r >= g->cap_rows) {
        size_t nc = g->cap_cols ? g->cap_cols : 8, nr = g->cap_rows ? g->cap_rows : 8, i, j;
        ux_str *cells;
        while (nc <= c) nc *= 2;
        while (nr <= r) nr *= 2;
        cells = (ux_str *)ux_arena_alloc(&d->arena, nr * nc * sizeof(ux_str));
        if (!cells) return -1;
        for (i = 0; i < nr * nc; i++) cells[i].p = "";
        for (i = 0; i < g->rows; i++)
            for (j = 0; j < g->cols; j++) cells[i * nc + j] = g->cells[i * g->cap_cols + j];
        if (g->chains) {
            ux_block **ch = (ux_block **)ux_arena_alloc(&d->arena, nr * nc * sizeof(ux_block *));
            unsigned char *rf = (unsigned char *)ux_arena_alloc(&d->arena, nr * nc);
            if (!ch || !rf) return -1;
            memset(ch, 0, nr * nc * sizeof(ux_block *));
            memset(rf, 0, nr * nc);
            for (i = 0; i < g->rows; i++)
                for (j = 0; j < g->cols; j++) {
                    ch[i * nc + j] = g->chains[i * g->cap_cols + j];
                    rf[i * nc + j] = g->rich[i * g->cap_cols + j];
                }
            g->chains = ch;
            g->rich = rf;
        }
        g->cells = cells;
        g->cap_cols = nc;
        g->cap_rows = nr;
    }
    g->cells[r * g->cap_cols + c] = s;
    if (r >= g->rows) g->rows = r + 1;
    if (c >= g->cols) g->cols = c + 1;
    return 0;
}

/* the blocks of the cell at r, c (set with grid_set first) */
static int grid_set_chain(ox_grid *g, ux_doc *d, size_t r, size_t c, ux_block *chain, int rich)
{
    if (r >= g->rows || c >= g->cols) return 0;
    if (!g->chains) {
        g->chains = (ux_block **)ux_arena_alloc(&d->arena, g->cap_rows * g->cap_cols * sizeof(ux_block *));
        g->rich = (unsigned char *)ux_arena_alloc(&d->arena, g->cap_rows * g->cap_cols);
        if (!g->chains || !g->rich) return -1;
        memset(g->chains, 0, g->cap_rows * g->cap_cols * sizeof(ux_block *));
        memset(g->rich, 0, g->cap_rows * g->cap_cols);
    }
    g->chains[r * g->cap_cols + c] = chain;
    g->rich[r * g->cap_cols + c] = (unsigned char)(rich != 0);
    return 0;
}

static ux_str grid_get(const ox_grid *g, size_t r, size_t c)
{
    ux_str e = {"", 0};
    if (r >= g->rows || c >= g->cols) return e;
    return g->cells[r * g->cap_cols + c];
}

static int grid_emit(ox_grid *g, ux_doc *d)
{
    ux_block *b;
    size_t r, c;
    int any = 0;
    if (!g->rows || !g->cols) return 0;
    for (r = 0; r < g->rows && !any; r++)
        for (c = 0; c < g->cols; c++)
            if (g->cells[r * g->cap_cols + c].n || (g->rich && g->rich[r * g->cap_cols + c])) { any = 1; break; }
    if (!any) return 0;
    b = ux_doc_new_block(d, UX_TABLE);
    if (!b || !ux_doc_table_alloc(b, d, g->rows, g->cols)) return -1;
    for (r = 0; r < g->rows; r++)
        for (c = 0; c < g->cols; c++) {
            b->cells[r * g->cols + c] = g->cells[r * g->cap_cols + c];
            if (g->rich && g->rich[r * g->cap_cols + c]) {
                if (!ux_doc_table_rich(b, d)) return -1;
                b->rich[r * g->cols + c] = g->chains[r * g->cap_cols + c];
            }
        }
    b->header_rows = g->header_rows;
    ux_doc_push(d, b);
    return 0;
}

static long attr_long(ux_xml *x, const char *name, ux_buf *v, long dflt)
{
    if (!ux_xml_attr(x, name, v) || !v->n) return dflt;
    return strtol(v->p, NULL, 10);
}

/* Boolean OOXML attribute: absent = dflt; "0"/"false"/"off" = 0. */
static int attr_bool(ux_xml *x, const char *name, ux_buf *v, int dflt)
{
    if (!ux_xml_attr(x, name, v)) return dflt;
    return !(v->n && (v->p[0] == '0' || v->p[0] == 'f' || !strcmp(v->p, "off")));
}

/* ------------------------------------------------------------------- docx */

typedef struct {
    char *id;
    char *based_on;
    int   level;    /* IR heading level, 0 = none, -1 = unresolved */
    int   num_id;   /* style-level numbering */
    int   code;     /* code-like style (e.g. "HTML Preformatted") */
    int   list_depth; /* "List Bullet 3" -> 2 */
    int   bold;       /* rPr/b set on the style */
} dx_style;

typedef struct {
    int num_id, abstract_id;
} dx_num;

typedef struct {
    int abstract_id, ilvl, ordered;
} dx_lvl;

typedef struct {
    ox_pkg   *p;
    dx_style *styles;
    size_t    n_styles;
    dx_num   *nums;
    size_t    n_nums;
    dx_lvl   *lvls;
    size_t    n_lvls;
    /* list continuity */
    int       last_num_id;
    unsigned  list_id;
    const ox_rel *rels; /* of the main part, for hyperlinks */
    size_t    n_rels;
} dx_ctx;

static int heading_from_name(const char *name)
{
    char low[64];
    size_t i, n = strlen(name);
    if (n >= sizeof low) return 0;
    for (i = 0; i <= n; i++) low[i] = (char)tolower((unsigned char)name[i]);
    if (!strcmp(low, "title")) return 1;
    if (!strncmp(low, "heading", 7)) {
        const char *q = low + 7;
        while (*q == ' ') q++;
        if (*q >= '1' && *q <= '9' && q[1] == '\0') return (*q - '0') + 1;
    }
    return 0;
}

static void dx_read_styles(dx_ctx *c, const char *path)
{
    ux_buf b, v;
    ux_xml x;
    int ev, in_style = 0, depth_style = 0;
    size_t cap = 0;
    dx_style *cur = NULL;
    ux_buf_init(&b);
    ux_buf_init(&v);
    if (read_part(c->p, path, &b)) { ux_buf_free(&b); return; }
    ux_xml_init(&x, b.p, b.n, 256);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
        if (ev == UX_XML_START && ux_xml_is(&x, "style")) {
            if (!ux_xml_attr(&x, "type", &v) || strcmp(v.p, "paragraph")) { ux_xml_skip(&x); continue; }
            if (c->n_styles == cap) {
                size_t nc = cap ? cap * 2 : 64;
                dx_style *ns = (dx_style *)ux_arena_realloc(&c->p->doc->arena, c->styles, cap * sizeof *ns, nc * sizeof *ns);
                if (!ns) break;
                c->styles = ns;
                cap = nc;
            }
            cur = &c->styles[c->n_styles++];
            memset(cur, 0, sizeof *cur);
            cur->level = -1;
            cur->id = dupn(c->p->doc, "", 0);
            if (ux_xml_attr(&x, "styleId", &v)) cur->id = dupn(c->p->doc, v.p, v.n);
            in_style = 1;
            depth_style = x.depth;
        } else if (ev == UX_XML_END && in_style && x.depth < depth_style) {
            in_style = 0;
            if (cur && cur->level < 0 && !cur->based_on) cur->level = 0;
        } else if (ev == UX_XML_START && in_style && cur) {
            if (ux_xml_is(&x, "name") && ux_xml_attr(&x, "val", &v)) {
                int h = heading_from_name(v.p);
                if (h) cur->level = h;
                if (strstr(v.p, "Preformatted") || !strcmp(v.p, "Code") || strstr(v.p, "Source Code")) cur->code = 1;
                if (!strncmp(v.p, "List", 4) && v.n > 5 && v.p[v.n - 2] == ' ' && v.p[v.n - 1] >= '2' &&
                    v.p[v.n - 1] <= '9')
                    cur->list_depth = v.p[v.n - 1] - '1';
            } else if (ux_xml_is(&x, "basedOn") && ux_xml_attr(&x, "val", &v)) {
                cur->based_on = dupn(c->p->doc, v.p, v.n);
            } else if (ux_xml_is(&x, "outlineLvl") && cur->level < 0) {
                long l = attr_long(&x, "val", &v, 9);
                cur->level = l >= 0 && l < 9 ? (int)l + 2 : 0;
            } else if (ux_xml_is(&x, "numId")) {
                cur->num_id = (int)attr_long(&x, "val", &v, 0);
            } else if (ux_xml_is(&x, "b") && x.depth == depth_style + 2) { /* style/rPr/b */
                cur->bold = attr_bool(&x, "val", &v, 1);
            }
        }
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&v);
}

static dx_style *dx_find_style(dx_ctx *c, const char *id)
{
    size_t i;
    for (i = 0; i < c->n_styles; i++)
        if (!strcmp(c->styles[i].id, id)) return &c->styles[i];
    return NULL;
}

static int dx_style_level(dx_ctx *c, const char *id, int *num_id, int *code, int *depth)
{
    dx_style *s = dx_find_style(c, id);
    int guard = 0, level = 0;
    *num_id = 0;
    *code = 0;
    *depth = s ? s->list_depth : 0;
    while (s && guard++ < 16) {
        if (!*num_id) *num_id = s->num_id;
        if (s->code) *code = 1;
        if (s->level > 0) { level = s->level; break; }
        if (s->level == 0 && !s->based_on) break;
        s = s->based_on ? dx_find_style(c, s->based_on) : NULL;
    }
    return level;
}

/* docling reports every run of a paragraph whose style chain is bold as bold */
static int dx_style_bold(dx_ctx *c, const char *id)
{
    dx_style *s = dx_find_style(c, id);
    int guard = 0;
    while (s && guard++ < 16) {
        if (s->bold) return 1;
        s = s->based_on ? dx_find_style(c, s->based_on) : NULL;
    }
    return 0;
}

static void dx_read_numbering(dx_ctx *c, const char *path)
{
    ux_buf b, v;
    ux_xml x;
    int ev, abs_id = -1, ilvl = -1;
    size_t cap_n = 0, cap_l = 0;
    ux_buf_init(&b);
    ux_buf_init(&v);
    if (read_part(c->p, path, &b)) { ux_buf_free(&b); return; }
    ux_xml_init(&x, b.p, b.n, 256);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
        if (ev != UX_XML_START) continue;
        if (ux_xml_is(&x, "abstractNum")) {
            abs_id = (int)attr_long(&x, "abstractNumId", &v, -1);
        } else if (ux_xml_is(&x, "lvl") && abs_id >= 0) {
            ilvl = (int)attr_long(&x, "ilvl", &v, 0);
        } else if (ux_xml_is(&x, "numFmt") && abs_id >= 0 && ilvl >= 0) {
            dx_lvl *l;
            if (c->n_lvls == cap_l) {
                size_t nc = cap_l ? cap_l * 2 : 64;
                dx_lvl *nl = (dx_lvl *)ux_arena_realloc(&c->p->doc->arena, c->lvls, cap_l * sizeof *nl, nc * sizeof *nl);
                if (!nl) break;
                c->lvls = nl;
                cap_l = nc;
            }
            l = &c->lvls[c->n_lvls++];
            l->abstract_id = abs_id;
            l->ilvl = ilvl;
            l->ordered = ux_xml_attr(&x, "val", &v) && strcmp(v.p, "bullet") && strcmp(v.p, "none");
            ilvl = -1;
        } else if (ux_xml_is(&x, "num")) {
            int id = (int)attr_long(&x, "numId", &v, -1);
            abs_id = -1;
            if (id >= 0) {
                dx_num *nm;
                if (c->n_nums == cap_n) {
                    size_t nc = cap_n ? cap_n * 2 : 64;
                    dx_num *nn = (dx_num *)ux_arena_realloc(&c->p->doc->arena, c->nums, cap_n * sizeof *nn, nc * sizeof *nn);
                    if (!nn) break;
                    c->nums = nn;
                    cap_n = nc;
                }
                nm = &c->nums[c->n_nums++];
                nm->num_id = id;
                nm->abstract_id = -1;
            }
        } else if (ux_xml_is(&x, "abstractNumId") && c->n_nums) {
            c->nums[c->n_nums - 1].abstract_id = (int)attr_long(&x, "val", &v, -1);
        }
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&v);
}

static int dx_ordered(dx_ctx *c, int num_id, int ilvl)
{
    size_t i, k;
    for (i = 0; i < c->n_nums; i++) {
        if (c->nums[i].num_id != num_id) continue;
        for (k = 0; k < c->n_lvls; k++)
            if (c->lvls[k].abstract_id == c->nums[i].abstract_id && c->lvls[k].ilvl == ilvl) return c->lvls[k].ordered;
        return 0;
    }
    return 0;
}

#define DX_MAX_PARA 8

typedef struct {
    ux_buf  text;
    ux_rich rich;      /* the same text as formatted runs */
    char    style[64];
    int     num_id, ilvl, has_num, outline;
    int     mark_bold; /* pPr/rPr/b */
    int     bold_all;  /* -1 not yet known */
    unsigned prev_fmt; /* formatting a run of white space takes */
    int     n_blip, n_vml; /* pictures: DrawingML blips, VML image data */
} dx_para;

/* run and hyperlink state inside a paragraph */
typedef struct {
    unsigned    fmt;        /* of the current run */
    const char *href;       /* current hyperlink target, NULL if none */
    int         link_fmt_set;
    unsigned    link_fmt;   /* a hyperlink takes the formatting of its first run */
    int         math;       /* inside m:oMath: no formatting */
    int         depth;      /* xml depth of the w:r */
} dx_run;

static int all_space(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!ux_is_space((unsigned char)s[i])) return 0;
    return 1;
}

static void dx_put(dx_ctx *c, dx_para *pp, dx_run *r, const char *s, size_t n)
{
    unsigned f = r->fmt;
    if (!n) return;
    ux_buf_put(&pp->text, s, n);
    if (r->math) {
        ux_rich_put(&pp->rich, s, n, 0, r->href, r->href ? strlen(r->href) : 0);
        return;
    }
    if (pp->bold_all < 0) pp->bold_all = pp->mark_bold || (pp->style[0] && dx_style_bold(c, pp->style));
    if (pp->bold_all) f |= UX_F_BOLD;
    if (r->href) {
        if (!r->link_fmt_set) {
            r->link_fmt = f;
            r->link_fmt_set = 1;
        }
        ux_rich_put(&pp->rich, s, n, r->link_fmt, r->href, strlen(r->href));
        return;
    }
    /* white space does not change the formatting of a group of runs */
    if (all_space(s, n)) f = pp->prev_fmt;
    else pp->prev_fmt = f;
    ux_rich_put(&pp->rich, s, n, f, NULL, 0);
}

/* A table being built. Tables in cells are tables of their own, up to
 * DX_MAX_TBL deep; deeper ones write their text into the deepest cell. A
 * cell's paragraphs are made as blocks too, as docling walks a cell: they
 * stay the cell's own when docling makes it a rich cell. */
#define DX_MAX_TBL 8

typedef struct {
    ox_grid grid;
    size_t  row, col;    /* current grid position */
    int     in_cell;
    long    span;
    int     vmerge;      /* 0 none, 1 restart, 2 continue */
    ux_buf  cell;
    size_t  rows_header; /* leading rows marked tblHeader */
    int     row_is_header;
    /* the current cell, for docling's _is_rich_table_cell */
    int       tc_depth;  /* xml depth of its w:tc */
    ux_block *mark;      /* the last block before the cell's own */
    int       n_paras;   /* w:p children */
    int       n_text;    /* paragraphs in its text */
    int       rich;      /* other children, pictures, text boxes, formatted runs */
    int       saved_last_num;
    unsigned  saved_list_id;
} dx_table;

static void dx_begin_cell(dx_ctx *c, dx_table *t, int depth)
{
    t->in_cell = 1;
    t->span = 1;
    t->vmerge = 0;
    ux_buf_reset(&t->cell);
    t->tc_depth = depth;
    t->mark = c->p->doc->tail;
    t->n_paras = t->rich = t->n_text = 0;
    t->saved_last_num = c->last_num_id; /* a cell's lists are its own */
    t->saved_list_id = c->list_id;
    c->last_num_id = 0;
}

static int dx_end_cell(dx_ctx *c, dx_table *t)
{
    ux_doc *d = c->p->doc;
    ux_buf clean;
    ux_str s;
    ux_block *chain;
    int rich;
    long k;
    if (!t->in_cell) return 0;
    t->in_cell = 0;
    chain = ux_doc_cut(d, t->mark);
    rich = chain && (t->rich || t->n_paras > 1);
    c->last_num_id = t->saved_last_num;
    c->list_id = t->saved_list_id;
    ux_buf_init(&clean);
    ux_buf_put(&clean, t->cell.p ? t->cell.p : "", t->cell.n);
    if (t->vmerge == 2 && t->row > 0) { /* the cell above goes on */
        s = grid_get(&t->grid, t->row - 1, t->col);
        chain = NULL;
        rich = 0;
        if (t->grid.chains && t->row - 1 < t->grid.rows && t->col < t->grid.cols) {
            chain = t->grid.chains[(t->row - 1) * t->grid.cap_cols + t->col];
            rich = t->grid.rich[(t->row - 1) * t->grid.cap_cols + t->col];
        }
    } else {
        s = ux_doc_str(d, clean.p ? clean.p : "", clean.n);
    }
    ux_buf_free(&clean);
    for (k = 0; k < (t->span > 0 ? t->span : 1); k++) {
        if (grid_set(&t->grid, d, t->row, t->col + (size_t)k, s)) return -1;
        if (chain && grid_set_chain(&t->grid, d, t->row, t->col + (size_t)k, chain, rich)) return -1;
    }
    t->col += (size_t)(t->span > 0 ? t->span : 1);
    ux_buf_reset(&t->cell);
    return 0;
}

/* The end of a table: a single cell is unwrapped into the document, as
 * docling does; a table in a cell gives its text to that cell. */
static int dx_end_table(dx_ctx *c, dx_table *t, dx_table *outer)
{
    ux_doc *d = c->p->doc;
    ox_grid *g = &t->grid;
    if (dx_end_cell(c, t)) return -1;
    g->header_rows = t->rows_header ? t->rows_header : 1;
    if (outer && outer->in_cell) {
        size_t r, k;
        for (r = 0; r < g->rows; r++)
            for (k = 0; k < g->cols; k++) {
                ux_str x = g->cells[r * g->cap_cols + k];
                if (outer->cell.n) ux_buf_putc(&outer->cell, ' ');
                ux_buf_put(&outer->cell, x.p, x.n);
            }
    }
    if (g->rows == 1 && g->cols == 1) {
        ux_block *b = g->chains ? g->chains[0] : NULL;
        while (b) {
            ux_block *next = b->next;
            ux_doc_push(d, b);
            b = next;
        }
    } else if (grid_emit(g, d)) {
        return -1;
    }
    c->last_num_id = 0;
    return 0;
}

static int dx_has_format(const dx_para *pp)
{
    size_t k;
    for (k = 0; k < pp->rich.n_runs; k++)
        if (pp->rich.runs[k].fmt || pp->rich.runs[k].href_len) return 1;
    return 0;
}

static void dx_emit_para(dx_ctx *c, dx_para *pp, dx_table *t)
{
    ux_doc *d = c->p->doc;
    int level = 0, style_num = 0, code = 0, style_depth = 0;
    ux_block *b;
    if (t) { /* inside a table: paragraph text joins the cell, and the paragraph its blocks */
        if (!t->in_cell) return;
        /* docling's _get_cell_text: the paragraphs' text as it is, one per line */
        if (t->n_text++) ux_buf_putc(&t->cell, '\n');
        ux_buf_put(&t->cell, pp->text.p ? pp->text.p : "", pp->text.n);
    }
    {   /* docling: a paragraph's pictures first, then its text */
        int k, n = pp->n_blip ? pp->n_blip : pp->n_vml;
        for (k = 0; k < n && k < 64; k++) {
            ux_block *pic = ux_doc_new_block(d, UX_PICTURE);
            if (!pic) return;
            ux_doc_push(d, pic);
        }
    }
    if (pp->style[0]) level = dx_style_level(c, pp->style, &style_num, &code, &style_depth);
    if (!level && pp->outline >= 0 && pp->outline < 9) level = pp->outline + 2;
    if (level) {
        ux_buf clean;
        ux_buf_init(&clean);
        ux_collapse_ws(&clean, pp->text.p ? pp->text.p : "", pp->text.n);
        if (clean.n) ux_doc_add_text(d, UX_HEADING, level > 10 ? 10 : level, clean.p, clean.n);
        ux_buf_free(&clean);
        c->last_num_id = 0;
        return;
    }
    {
        int num_id = pp->has_num ? pp->num_id : style_num;
        if (num_id > 0) {
            int ilvl = pp->ilvl > 0 ? pp->ilvl : style_depth;
            ilvl = ilvl < 0 ? 0 : (ilvl > 8 ? 8 : ilvl);
            if (dx_has_format(pp)) b = ux_doc_add_rich(d, UX_LIST_ITEM, ilvl, &pp->rich, UX_RICH_TRIM | UX_RICH_FLAT);
            else b = add_trimmed(d, UX_LIST_ITEM, ilvl, pp->text.p ? pp->text.p : "", pp->text.n);
            if (b) {
                /* consecutive list paragraphs form one list, even across numIds
                 * ("List Bullet" followed by "List Bullet 2") */
                if (!c->last_num_id) c->list_id = ux_doc_new_list(d);
                c->last_num_id = num_id;
                b->list_id = c->list_id;
                b->ordered = dx_ordered(c, num_id, pp->ilvl > 0 ? pp->ilvl : 0);
                {   /* list items are single-line: tabs and breaks become spaces */
                    char *q = (char *)b->text.p;
                    size_t i;
                    for (i = 0; i < b->text.n; i++)
                        if (q[i] == '\t' || q[i] == '\n') q[i] = ' ';
                }
            }
            return;
        }
    }
    if (!code && dx_has_format(pp)) b = ux_doc_add_rich(d, UX_PARAGRAPH, 0, &pp->rich, UX_RICH_TRIM);
    else b = add_trimmed(d, code ? UX_CODE : UX_PARAGRAPH, 0, pp->text.p ? pp->text.p : "", pp->text.n);
    if (b) c->last_num_id = 0;
}

static int dx_body(dx_ctx *c, const char *path)
{
    ox_pkg *p = c->p;
    ux_buf b, v;
    ux_xml x;
    int ev, rc = 0, in_t = 0;
    dx_para paras[DX_MAX_PARA];
    int np = 0, i;
    dx_table tbls[DX_MAX_TBL];
    int tbl_depth = 0;   /* nesting of w:tbl */
#define DX_TB (tbl_depth > 0 ? &tbls[(tbl_depth > DX_MAX_TBL ? DX_MAX_TBL : tbl_depth) - 1] : NULL)
    int in_ppr = 0, ppr_depth = 0;
    int in_rpr = 0, rpr_depth = 0, link_depth = 0;
    dx_run run;
    ux_buf href;

    ux_buf_init(&b);
    ux_buf_init(&v);
    if ((rc = read_part(p, path, &b)) != 0) { ux_buf_free(&b); return rc; }
    memset(tbls, 0, sizeof tbls);
    for (i = 0; i < DX_MAX_TBL; i++) ux_buf_init(&tbls[i].cell);
    for (i = 0; i < DX_MAX_PARA; i++) {
        ux_buf_init(&paras[i].text);
        ux_rich_init(&paras[i].rich);
    }
    memset(&run, 0, sizeof run);
    ux_buf_init(&href);
    ux_xml_init(&x, b.p, b.n, p->o->max_depth > 0 ? p->o->max_depth * 4 : 256);

    while ((ev = ux_xml_next(&x)) != UX_XML_EOF) {
        dx_para *pp = np ? &paras[np - 1] : NULL;
        if (ev == UX_XML_ERROR) {
            ux_doc_warn(p->doc, UX_E_FMT, 0, "docx: malformed xml at byte %zu", x.pos);
            break;
        }
        if (ev == UX_XML_TEXT) {
            if (in_t && pp) dx_put(c, pp, &run, x.text.p, x.text.n);
            continue;
        }
        if (ev == UX_XML_START) {
            dx_table *tb = DX_TB;
            if (tb && tb->in_cell) { /* what makes the cell rich in docling */
                if (x.depth == tb->tc_depth + 1) {
                    if (ux_xml_is(&x, "p")) tb->n_paras++;
                    else if (!ux_xml_is(&x, "tcPr")) tb->rich = 1;
                } else if (ux_xml_is(&x, "drawing") || ux_xml_is(&x, "pict") || ux_xml_is(&x, "txbxContent")) {
                    tb->rich = 1;
                }
            }
            if (pp && np <= DX_MAX_PARA && !in_ppr && ux_xml_is(&x, "rPr")) { /* run properties */
                in_rpr = 1;
                rpr_depth = x.depth;
                continue;
            }
            if (in_rpr) {
                unsigned f0 = run.fmt;
                if (ux_xml_is(&x, "b")) {
                    if (attr_bool(&x, "val", &v, 1)) run.fmt |= UX_F_BOLD;
                } else if (ux_xml_is(&x, "i")) {
                    if (attr_bool(&x, "val", &v, 1)) run.fmt |= UX_F_ITALIC;
                } else if (ux_xml_is(&x, "strike")) {
                    if (attr_bool(&x, "val", &v, 1)) run.fmt |= UX_F_STRIKE;
                } else if (ux_xml_is(&x, "u")) {
                    if (!(ux_xml_attr(&x, "val", &v) && !strcmp(v.p, "none"))) run.fmt |= UX_F_UNDERLINE;
                } else if (ux_xml_is(&x, "vertAlign") && ux_xml_attr(&x, "val", &v)) {
                    if (!strcmp(v.p, "subscript")) run.fmt |= UX_F_SUB;
                    else if (!strcmp(v.p, "superscript")) run.fmt |= UX_F_SUP;
                }
                /* a formatted run right in a paragraph of the cell */
                if (run.fmt != f0 && tb && tb->in_cell && run.depth == tb->tc_depth + 2) tb->rich = 1;
                if (!x.empty) ux_xml_skip(&x);
                continue;
            }
            if (ux_xml_is(&x, "Fallback") || ux_xml_is(&x, "delText") || ux_xml_is(&x, "instrText") ||
                (ux_xml_is(&x, "rPr") && !in_ppr) || ux_xml_is(&x, "sectPr") || ux_xml_is(&x, "del") ||
                ux_xml_is(&x, "moveFrom") || ux_xml_is(&x, "tblPr") || ux_xml_is(&x, "tblGrid")) {
                ux_xml_skip(&x);
                continue;
            }
            if (ux_xml_is(&x, "p")) {
                if (np < DX_MAX_PARA) {
                    dx_para *q = &paras[np++];
                    ux_buf_reset(&q->text);
                    q->style[0] = '\0';
                    q->num_id = q->ilvl = 0;
                    q->has_num = 0;
                    q->outline = -1;
                    q->mark_bold = 0;
                    q->bold_all = -1;
                    q->prev_fmt = 0;
                    q->n_blip = q->n_vml = 0;
                    ux_rich_reset(&q->rich);
                    if (np == 1) { /* runs and links do not cross paragraphs */
                        memset(&run, 0, sizeof run);
                        link_depth = 0;
                    }
                } else {
                    np++; /* too deep: text goes nowhere */
                }
                continue;
            }
            if (!pp || np > DX_MAX_PARA) {
                if (ux_xml_is(&x, "tbl")) {
                    if (x.empty) continue;
                    if (tbl_depth++ < DX_MAX_TBL) {
                        dx_table *t = &tbls[tbl_depth - 1];
                        memset(&t->grid, 0, sizeof t->grid);
                        t->row = (size_t)-1;
                        t->in_cell = 0;
                        t->rows_header = 0;
                    }
                } else if (tbl_depth > DX_MAX_TBL) {
                    /* too deep: only the text, in the deepest cell */
                } else if (ux_xml_is(&x, "tr") && tb) {
                    if (dx_end_cell(c, tb)) { rc = UX_E_NOMEM; break; }
                    tb->row++;
                    tb->col = 0;
                    tb->row_is_header = 0;
                } else if (ux_xml_is(&x, "tblHeader") && tb) {
                    if (attr_bool(&x, "val", &v, 1) && tb->row == tb->rows_header) tb->rows_header++;
                } else if (ux_xml_is(&x, "tc") && tb && tb->row != (size_t)-1 && !x.empty) {
                    if (dx_end_cell(c, tb)) { rc = UX_E_NOMEM; break; }
                    dx_begin_cell(c, tb, x.depth);
                } else if (ux_xml_is(&x, "gridSpan") && tb && tb->in_cell) {
                    tb->span = attr_long(&x, "val", &v, 1);
                    if (tb->span < 1 || tb->span > 1000) tb->span = 1;
                } else if (ux_xml_is(&x, "vMerge") && tb && tb->in_cell) {
                    tb->vmerge = ux_xml_attr(&x, "val", &v) && !strcmp(v.p, "restart") ? 1 : 2;
                }
                continue;
            }
            /* inside a paragraph */
            if (ux_xml_is(&x, "pPr")) { in_ppr = 1; ppr_depth = x.depth; continue; }
            if (in_ppr) {
                if (ux_xml_is(&x, "pStyle") && ux_xml_attr(&x, "val", &v))
                    snprintf(pp->style, sizeof pp->style, "%s", v.p);
                else if (ux_xml_is(&x, "numId")) { pp->num_id = (int)attr_long(&x, "val", &v, 0); pp->has_num = 1; }
                else if (ux_xml_is(&x, "ilvl")) pp->ilvl = (int)attr_long(&x, "val", &v, 0);
                else if (ux_xml_is(&x, "outlineLvl")) pp->outline = (int)attr_long(&x, "val", &v, -1);
                else if (ux_xml_is(&x, "rPr")) { /* the paragraph mark: its bold applies to all runs */
                    int ev2, d0 = x.depth;
                    if (x.empty) continue;
                    while ((ev2 = ux_xml_next(&x)) != UX_XML_EOF && ev2 != UX_XML_ERROR) {
                        if (ev2 == UX_XML_END && x.depth < d0) break;
                        if (ev2 == UX_XML_START && ux_xml_is(&x, "b") && x.depth == d0 + 1)
                            pp->mark_bold = attr_bool(&x, "val", &v, 1);
                    }
                }
                continue;
            }
            if (ux_xml_is(&x, "r")) { run.fmt = 0; run.depth = x.depth; continue; }
            if (ux_xml_is(&x, "blip")) { pp->n_blip++; continue; }
            if (ux_xml_is(&x, "imagedata")) { pp->n_vml++; continue; }
            if (ux_xml_is(&x, "oMath") && !x.empty) { run.math++; continue; }
            if (ux_xml_is(&x, "hyperlink")) {
                const ox_rel *rel;
                if (link_depth++) continue; /* nested links keep the outer one */
                run.href = NULL;
                run.link_fmt_set = 0;
                if (ux_xml_pattr(&x, "id", &v) && (rel = rel_by_id(c->rels, c->n_rels, v.p)) != NULL &&
                    rel->external && rel->target[0]) {
                    ux_buf_reset(&href);
                    ux_buf_puts(&href, rel->target);
                    if (ux_xml_attr(&x, "anchor", &v) && v.n) {
                        ux_buf_putc(&href, '#');
                        ux_buf_put(&href, v.p, v.n);
                    }
                    run.href = href.p;
                }
                continue;
            }
            if (ux_xml_is(&x, "t")) { in_t = !x.empty; continue; }
            if (ux_xml_is(&x, "tab") || ux_xml_is(&x, "ptab")) { dx_put(c, pp, &run, "\t", 1); continue; }
            if (ux_xml_is(&x, "br") || ux_xml_is(&x, "cr")) {
                if (!(ux_xml_attr(&x, "type", &v) && !strcmp(v.p, "page"))) dx_put(c, pp, &run, "\n", 1);
                continue;
            }
            if (ux_xml_is(&x, "noBreakHyphen")) { dx_put(c, pp, &run, "-", 1); continue; }
            if (ux_xml_is(&x, "sym") && ux_xml_attr(&x, "char", &v)) {
                unsigned long cp = strtoul(v.p, NULL, 16);
                if (cp >= 0xF000 && cp <= 0xF0FF) cp -= 0xF000; /* symbol-font private use */
                if (cp >= 0x20) {
                    ux_buf u;
                    ux_buf_init(&u);
                    ux_utf8_put(&u, (uint32_t)cp);
                    dx_put(c, pp, &run, u.p, u.n);
                    ux_buf_free(&u);
                }
                continue;
            }
            continue;
        }
        /* END */
        if (in_ppr && x.depth < ppr_depth) in_ppr = 0;
        if (in_rpr && x.depth < rpr_depth) in_rpr = 0;
        if (ux_xml_is(&x, "t")) { in_t = 0; continue; }
        if (ux_xml_is(&x, "oMath") && run.math) { run.math--; continue; }
        if (ux_xml_is(&x, "hyperlink") && link_depth) {
            if (--link_depth == 0) run.href = NULL;
            continue;
        }
        if (ux_xml_is(&x, "p") && np) {
            if (np <= DX_MAX_PARA) {
                dx_para *q = &paras[np - 1];
                /* a paragraph nested in a text box is emitted on its own,
                 * before the paragraph that anchors the box */
                dx_emit_para(c, q, DX_TB);
            }
            np--;
            continue;
        }
        if (np) continue;
        if (ux_xml_is(&x, "tc") && tbl_depth > 0 && tbl_depth <= DX_MAX_TBL) {
            if (dx_end_cell(c, DX_TB)) { rc = UX_E_NOMEM; break; }
            continue;
        }
        if (ux_xml_is(&x, "tr") && tbl_depth > 0 && tbl_depth <= DX_MAX_TBL) {
            if (dx_end_cell(c, DX_TB)) { rc = UX_E_NOMEM; break; }
            continue;
        }
        if (ux_xml_is(&x, "tbl") && tbl_depth > 0) {
            if (tbl_depth <= DX_MAX_TBL &&
                dx_end_table(c, &tbls[tbl_depth - 1], tbl_depth > 1 ? &tbls[tbl_depth - 2] : NULL)) {
                rc = UX_E_NOMEM;
                break;
            }
            tbl_depth--;
            continue;
        }
    }
    ux_xml_free(&x);
    for (i = 0; i < DX_MAX_PARA; i++) {
        ux_buf_free(&paras[i].text);
        ux_rich_free(&paras[i].rich);
    }
    ux_buf_free(&href);
    for (i = 0; i < DX_MAX_TBL; i++) ux_buf_free(&tbls[i].cell);
#undef DX_TB
    ux_buf_free(&b);
    ux_buf_free(&v);
    return rc;
}

int ux_parse_docx(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ox_pkg p;
    dx_ctx c;
    ox_rel *rels;
    size_t nr;
    const ox_rel *r;
    const char *mainp;
    int rc;
    if ((rc = pkg_open(&p, data, len, o, doc, err)) != 0) return rc;
    memset(&c, 0, sizeof c);
    c.p = &p;
    mainp = main_part(&p, "word/document.xml");
    nr = read_rels(&p, mainp, &rels);
    if ((r = rel_by_type(rels, nr, "/styles")) != NULL && ux_zip_find(&p.zip, r->target)) dx_read_styles(&c, r->target);
    if ((r = rel_by_type(rels, nr, "/numbering")) != NULL && ux_zip_find(&p.zip, r->target)) dx_read_numbering(&c, r->target);
    c.rels = rels;
    c.n_rels = nr;
    rc = dx_body(&c, mainp);
    ux_zip_close(&p.zip);
    return rc;
}

/* ------------------------------------------------------------------- xlsx */

typedef struct {
    ox_pkg  *p;
    ux_str  *sst;
    size_t   n_sst;
    int     *xf_fmt;   /* cellXfs index -> numFmtId */
    size_t   n_xf;
    int     *fmt_ids;  /* custom numFmt ids */
    char   **fmt_codes;
    size_t   n_fmt;
    int      date1904;
    /* images placed in cells, by the 1-based vm index of a cell */
    ux_str  *vm_alt;      /* the alternative text */
    unsigned char *vm_ok; /* 1 when the vm index is an image */
    size_t   n_vm;
    double   page_w, page_h; /* the extent of the items of the current sheet */
    size_t   ws_num;         /* the 1-based number of the current worksheet among the worksheets */
    ux_buf   persons;        /* xl/persons/person.xml, read once */
    xdom     pdom;
    int      persons_read;
} xl_ctx;

/* Shared strings: text of <t> in order, skipping phonetic runs (rPh). */
static void xl_read_sst(xl_ctx *c, const char *path)
{
    ux_buf b, cur;
    ux_xml x;
    int ev, in_t = 0, in_rph = 0, in_si = 0;
    size_t cap = 0;
    ux_buf_init(&b);
    ux_buf_init(&cur);
    if (read_part(c->p, path, &b)) { ux_buf_free(&b); return; }
    ux_xml_init(&x, b.p, b.n, 64);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
        if (ev == UX_XML_START) {
            if (ux_xml_is(&x, "si")) { in_si = 1; ux_buf_reset(&cur); }
            else if (ux_xml_is(&x, "rPh")) in_rph = 1;
            else if (ux_xml_is(&x, "t")) in_t = !x.empty;
        } else if (ev == UX_XML_TEXT) {
            if (in_si && in_t && !in_rph) ux_buf_put(&cur, x.text.p, x.text.n);
        } else if (ev == UX_XML_END) {
            if (ux_xml_is(&x, "t")) in_t = 0;
            else if (ux_xml_is(&x, "rPh")) in_rph = 0;
            else if (ux_xml_is(&x, "si")) {
                if (c->n_sst == cap) {
                    size_t nc = cap ? cap * 2 : 256;
                    ux_str *ns = (ux_str *)ux_arena_realloc(&c->p->doc->arena, c->sst, cap * sizeof *ns, nc * sizeof *ns);
                    if (!ns) break;
                    c->sst = ns;
                    cap = nc;
                }
                c->sst[c->n_sst++] = ux_doc_str(c->p->doc, cur.p ? cur.p : "", cur.n);
                in_si = 0;
            }
        }
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&cur);
}

static void xl_read_styles(xl_ctx *c, const char *path)
{
    ux_buf b, v, v2;
    ux_xml x;
    int ev, in_xfs = 0;
    size_t cap_xf = 0, cap_f = 0;
    ux_buf_init(&b);
    ux_buf_init(&v);
    ux_buf_init(&v2);
    if (read_part(c->p, path, &b)) { ux_buf_free(&b); return; }
    ux_xml_init(&x, b.p, b.n, 64);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
        if (ev == UX_XML_END && ux_xml_is(&x, "cellXfs")) in_xfs = 0;
        if (ev != UX_XML_START) continue;
        if (ux_xml_is(&x, "cellXfs")) in_xfs = 1;
        else if (ux_xml_is(&x, "numFmt") && ux_xml_attr(&x, "numFmtId", &v) && ux_xml_attr(&x, "formatCode", &v2)) {
            if (c->n_fmt == cap_f) {
                size_t nc = cap_f ? cap_f * 2 : 32;
                int *ni = (int *)ux_arena_realloc(&c->p->doc->arena, c->fmt_ids, cap_f * sizeof(int), nc * sizeof(int));
                char **nk = (char **)ux_arena_realloc(&c->p->doc->arena, c->fmt_codes, cap_f * sizeof(char *), nc * sizeof(char *));
                if (!ni || !nk) break;
                c->fmt_ids = ni;
                c->fmt_codes = nk;
                cap_f = nc;
            }
            c->fmt_ids[c->n_fmt] = atoi(v.p);
            c->fmt_codes[c->n_fmt] = dupn(c->p->doc, v2.p, v2.n);
            c->n_fmt++;
        } else if (in_xfs && ux_xml_is(&x, "xf")) {
            if (c->n_xf == cap_xf) {
                size_t nc = cap_xf ? cap_xf * 2 : 64;
                int *nx = (int *)ux_arena_realloc(&c->p->doc->arena, c->xf_fmt, cap_xf * sizeof(int), nc * sizeof(int));
                if (!nx) break;
                c->xf_fmt = nx;
                cap_xf = nc;
            }
            c->xf_fmt[c->n_xf++] = (int)attr_long(&x, "numFmtId", &v, 0);
        }
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&v);
    ux_buf_free(&v2);
}

/* the number format code of a cellXfs entry */
static const char *xl_fmt_code(const xl_ctx *c, long xf)
{
    int id;
    size_t i;
    if (xf < 0 || (size_t)xf >= c->n_xf) return "General";
    id = c->xf_fmt[xf];
    for (i = 0; i < c->n_fmt; i++)
        if (c->fmt_ids[i] == id && c->fmt_codes[i]) return c->fmt_codes[i];
    return ux_excel_builtin_format(id);
}

static int col_from_ref(const char *r, size_t *col, size_t *row)
{
    size_t c = 0, rw = 0, i = 0;
    while (r[i] >= 'A' && r[i] <= 'Z' && i < 4) { c = c * 26 + (size_t)(r[i] - 'A' + 1); i++; }
    while (r[i] >= 'a' && r[i] <= 'z' && i < 4) { c = c * 26 + (size_t)(r[i] - 'a' + 1); i++; }
    if (!c) return 0;
    while (r[i] >= '0' && r[i] <= '9' && rw < 100000000) rw = rw * 10 + (size_t)(r[i++] - '0');
    if (!rw) return 0;
    *col = c - 1;
    *row = rw - 1;
    return 1;
}

typedef ux_range xl_merge;

/* str.strip() leaves something */
static int xl_blank(ux_str t)
{
    size_t i = 0;
    while (i < t.n) {
        unsigned char ch = (unsigned char)t.p[i];
        if (ch == ' ' || (ch >= '\t' && ch <= '\r') || (ch >= 0x1c && ch <= 0x1f)) i++;
        else if (ch == 0xC2 && i + 1 < t.n && (unsigned char)t.p[i + 1] == 0xA0) i += 2;
        else return 0;
    }
    return 1;
}

#define XL_MERGED_OUTSIDE 1000 /* docling's _MAX_MERGED_CELLS_OUTSIDE_DATA */

static void set_prov(ux_block *b, size_t page, size_t l, size_t t, size_t r, size_t bt)
{
    if (!page) return;
    b->prov.page = page;
    b->prov.has_bbox = 1;
    b->prov.topleft = 1;
    b->prov.l = (double)l;
    b->prov.t = (double)t;
    b->prov.r = (double)r;
    b->prov.b = (double)bt;
}

int ux_emit_regions(ux_doc *d, const ux_str *cells, size_t rows, size_t cols, size_t stride,
                    const ux_range *merges, size_t n_merges, const ux_cellpic *pics, size_t n_pics, size_t page)
{
    size_t vr0 = (size_t)-1, vr1 = 0, vc0 = (size_t)-1, vc1 = 0, R, C, r, c, k, remaining = XL_MERGED_OUTSIDE;
    ux_range *eff = NULL;
    size_t n_eff = 0;
    unsigned char *mask = NULL; /* 1 value, 2 in a merged range; |4 visited by a flood; |8 visited as a start */
    size_t *queue = NULL;
    int rc = 0;
    for (r = 0; r < rows; r++)
        for (c = 0; c < cols; c++)
            if (cells[r * stride + c].n) {
                if (r < vr0) vr0 = r;
                if (r > vr1) vr1 = r;
                if (c < vc0) vc0 = c;
                if (c > vc1) vc1 = c;
            }
    if (vr0 == (size_t)-1) return 0;
    R = vr1 + 1;
    C = vc1 + 1;
    /* the merged ranges, clipped to the cells with values once those outside
     * pass the budget */
    if (n_merges) {
        eff = (ux_range *)malloc(n_merges * sizeof *eff);
        if (!eff) return UX_E_NOMEM;
    }
    for (k = 0; k < n_merges; k++) {
        ux_range m = merges[k];
        size_t area, inside = 0, outside;
        if (m.r1 < m.r0 || m.c1 < m.c0 || m.r1 > 2000000 || m.c1 > 20000) continue;
        area = (m.r1 - m.r0 + 1) * (m.c1 - m.c0 + 1);
        if (m.r1 >= vr0 && m.r0 <= vr1 && m.c1 >= vc0 && m.c0 <= vc1)
            inside = ((m.r1 < vr1 ? m.r1 : vr1) - (m.r0 > vr0 ? m.r0 : vr0) + 1) *
                     ((m.c1 < vc1 ? m.c1 : vc1) - (m.c0 > vc0 ? m.c0 : vc0) + 1);
        outside = area - inside;
        if (outside <= remaining) remaining -= outside;
        else {
            if (m.r1 > vr1) m.r1 = vr1 > m.r0 ? vr1 : m.r0;
            if (m.c1 > vc1) m.c1 = vc1 > m.c0 ? vc1 : m.c0;
        }
        eff[n_eff++] = m;
        if (m.r1 + 1 > R) R = m.r1 + 1;
        if (m.c1 + 1 > C) C = m.c1 + 1;
    }
    if (R > ((size_t)-1) / C / sizeof(size_t)) { free(eff); return UX_E_NOMEM; }
    mask = (unsigned char *)calloc(R * C, 1);
    queue = (size_t *)malloc(R * C * sizeof *queue);
    if (!mask || !queue) { rc = UX_E_NOMEM; goto done; }
    for (r = 0; r < rows; r++)
        for (c = 0; c < cols; c++)
            if (cells[r * stride + c].n) mask[r * C + c] = 1;
    for (k = 0; k < n_eff; k++)
        for (r = eff[k].r0; r <= eff[k].r1; r++)
            for (c = eff[k].c0; c <= eff[k].c1; c++) mask[r * C + c] |= 2;
    for (r = 0; r < R; r++)
        for (c = 0; c < C; c++) {
            size_t qh = 0, qt = 0, r0 = r, r1 = r, c0 = c, c1 = c, h, w, rr, cc, top, nrows;
            ux_block *b;
            size_t *span;
            unsigned char *shadow;
            int title = 0;
            if (!(mask[r * C + c] & 1) || (mask[r * C + c] & 8)) continue;
            /* flood fill over values and merged cells (4-neighbourhood) */
            mask[r * C + c] |= 4;
            queue[qt++] = r * C + c;
            while (qh < qt) {
                size_t cur = queue[qh++], y = cur / C, x = cur % C, ny[4], nx[4];
                int m = 0, q;
                if (y < r0) r0 = y;
                if (y > r1) r1 = y;
                if (x < c0) c0 = x;
                if (x > c1) c1 = x;
                if (x + 1 < C) { ny[m] = y; nx[m++] = x + 1; }
                if (x > 0) { ny[m] = y; nx[m++] = x - 1; }
                if (y + 1 < R) { ny[m] = y + 1; nx[m++] = x; }
                if (y > 0) { ny[m] = y - 1; nx[m++] = x; }
                for (q = 0; q < m; q++) {
                    size_t id = ny[q] * C + nx[q];
                    if ((mask[id] & 3) && !(mask[id] & 4)) {
                        mask[id] |= 4;
                        queue[qt++] = id;
                    }
                }
            }
            for (k = 0; k < qt; k++) mask[queue[k]] &= (unsigned char)~4;
            /* every value inside the box belongs to this table */
            for (rr = r0; rr <= r1; rr++)
                for (cc = c0; cc <= c1; cc++) mask[rr * C + cc] |= 8;
            h = r1 - r0 + 1;
            w = c1 - c0 + 1;
            span = (size_t *)calloc(h * w * 2, sizeof *span);
            shadow = (unsigned char *)calloc(h * w, 1);
            if (!span || !shadow) { free(span); free(shadow); rc = UX_E_NOMEM; goto done; }
            for (k = 0; k < h * w; k++) span[2 * k] = span[2 * k + 1] = 1;
            for (k = 0; k < n_eff; k++) {
                const ux_range *m = &eff[k];
                size_t k2;
                int first = 1;
                for (k2 = 0; k2 < k; k2++)
                    if (eff[k2].r0 == m->r0 && eff[k2].c0 == m->c0) first = 0;
                if (m->r1 < r0 || m->r0 > r1 || m->c1 < c0 || m->c0 > c1) continue;
                for (rr = m->r0 > r0 ? m->r0 : r0; rr <= m->r1 && rr <= r1; rr++)
                    for (cc = m->c0 > c0 ? m->c0 : c0; cc <= m->c1 && cc <= c1; cc++)
                        if (rr != m->r0 || cc != m->c0) shadow[(rr - r0) * w + cc - c0] = 1;
                if (first && m->r0 >= r0 && m->c0 >= c0) {
                    size_t i = (m->r0 - r0) * w + m->c0 - c0;
                    span[2 * i] = (m->r1 < r1 ? m->r1 : r1) - m->r0 + 1;
                    span[2 * i + 1] = (m->c1 < c1 ? m->c1 : c1) - m->c0 + 1;
                }
            }
#define TXT(y, x) ((y) + r0 < rows && (x) + c0 < cols && !shadow[(y) * w + (x)] ? cells[((y) + r0) * stride + (x) + c0] : empty)
            {
                static const ux_str empty = {"", 0};
                /* docling's _split_leading_section_label */
                if (h >= 2 && w >= 2) {
                    size_t n_text = 0, at = 0, n_hdr = 0;
                    for (cc = 0; cc < w; cc++)
                        if (!shadow[cc] && !xl_blank(TXT(0, cc))) { n_text++; at = cc; }
                    if (n_text == 1 && at == 0 && span[0] == 1 && span[1] > 1 && span[1] <= w) {
                        for (cc = 0; cc < w; cc++)
                            if (!shadow[w + cc] && !xl_blank(TXT(1, cc)) && span[2 * (w + cc) + 1] == 1) n_hdr++;
                        title = n_hdr >= 2;
                    }
                }
                if (title) {
                    ux_str t = TXT(0, 0);
                    ux_block *tb = ux_doc_add_text(d, UX_PARAGRAPH, 0, t.p, t.n);
                    if (!tb) { free(span); free(shadow); rc = UX_E_NOMEM; goto done; }
                    set_prov(tb, page, c0, r0, c0 + span[1], r0 + 1);
                }
                top = title ? 1 : 0;
                nrows = h - top;
                b = ux_doc_new_block(d, UX_TABLE);
                if (!b || !ux_doc_table_alloc(b, d, nrows, w)) { free(span); free(shadow); rc = UX_E_NOMEM; goto done; }
                for (rr = top; rr < h; rr++)
                    for (cc = 0; cc < w; cc++) {
                        size_t i = rr * w + cc, y, x;
                        ux_str t;
                        if (shadow[i]) continue;
                        t = TXT(rr, cc);
                        /* the grid repeats a merged cell over its (clipped) span */
                        for (y = rr; y < rr + span[2 * i] && y < h; y++)
                            for (x = cc; x < cc + span[2 * i + 1] && x < w; x++)
                                b->cells[(y - top) * w + x] = t;
                    }
                {   /* the merged cells, as one cell with its span */
                    size_t nm = 0, j = 0;
                    for (rr = top; rr < h; rr++)
                        for (cc = 0; cc < w; cc++)
                            if (!shadow[rr * w + cc] && (span[2 * (rr * w + cc)] > 1 || span[2 * (rr * w + cc) + 1] > 1)) nm++;
                    if (nm && !(b->merges = (ux_range *)ux_arena_alloc(&d->arena, nm * sizeof *b->merges))) {
                        free(span); free(shadow); rc = UX_E_NOMEM; goto done;
                    }
                    for (rr = top; rr < h; rr++)
                        for (cc = 0; cc < w; cc++) {
                            size_t i = rr * w + cc;
                            if (shadow[i] || (span[2 * i] <= 1 && span[2 * i + 1] <= 1)) continue;
                            b->merges[j].r0 = rr - top;
                            b->merges[j].c0 = cc;
                            b->merges[j].r1 = (rr + span[2 * i] < h ? rr + span[2 * i] : h) - 1 - top;
                            b->merges[j].c1 = (cc + span[2 * i + 1] < w ? cc + span[2 * i + 1] : w) - 1;
                            j++;
                        }
                    b->n_merges = j;
                }
                set_prov(b, page, c0, r0 + top, c1 + 1, r1 + 1);
                /* images placed in cells: a picture in a rich cell */
                for (k = 0; k < n_pics; k++) {
                    size_t pr = pics[k].r, pc = pics[k].c, i, y, x;
                    ux_block *pic;
                    if (pr < r0 + top || pr > r1 || pc < c0 || pc > c1) continue;
                    i = (pr - r0) * w + (pc - c0);
                    if (shadow[i]) continue;
                    if (!ux_doc_table_rich(b, d) || !(pic = ux_doc_new_block(d, UX_PICTURE))) {
                        free(span); free(shadow); rc = UX_E_NOMEM; goto done;
                    }
                    pic->desc = pics[k].alt;
                    pic->level = 2; /* the cell refers to the picture itself */
                    pic->layer = b->layer;
                    set_prov(pic, page, pc, pr, pc + span[2 * i + 1], pr + span[2 * i]);
                    for (y = pr - r0; y < pr - r0 + span[2 * i] && y < h; y++)
                        for (x = pc - c0; x < pc - c0 + span[2 * i + 1] && x < w; x++) {
                            b->cells[(y - top) * w + x].p = "";
                            b->cells[(y - top) * w + x].n = 0;
                            b->rich[(y - top) * w + x] = pic;
                        }
                }
            }
#undef TXT
            free(span);
            free(shadow);
            b->header_rows = 1;
            ux_doc_push(d, b);
        }
done:
    free(eff);
    free(mask);
    free(queue);
    return rc;
}

#define XL_MAX_CELLS ((size_t)4000000)
#define XL_MAX_SHEETS ((size_t)65536)

/* The images placed in cells (Excel 365 rich values), by vm index:
 *   <c vm="1"> -> metadata valueMetadata rc -> futureMetadata XLRICHVALUE rvb
 *   -> rdrichvalue rv -> structure _localImage (richValueRel) or _webimage
 *   (rdRichValueWebImage) -> an image part.
 * Only the alternative text is kept; a vm is an image when its part exists. */
#define XL_MAX_RV 100000
typedef struct { char t[24]; int pos_key, text_key; } xl_rvs;

static size_t xl_part_list(ox_pkg *p, const char *path, const char *entry, const char *id_elem, char ***out)
{
    /* the image targets of the entries of a rich-data part, in order (NULL for none) */
    ux_buf b, v;
    ux_xml x;
    ox_rel *rels;
    size_t nr, n = 0, cap = 0;
    char **list = NULL;
    int ev;
    *out = NULL;
    ux_buf_init(&b);
    ux_buf_init(&v);
    if (read_part(p, path, &b)) { ux_buf_free(&b); return 0; }
    nr = read_rels(p, path, &rels);
    ux_xml_init(&x, b.p, b.n, 64);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
        if (ev != UX_XML_START) continue;
        if (ux_xml_is(&x, entry)) {
            if (n == cap) {
                size_t nc = cap ? cap * 2 : 16;
                char **nl;
                if (nc > XL_MAX_RV) break;
                nl = (char **)ux_arena_realloc(&p->doc->arena, list, cap * sizeof *nl, nc * sizeof *nl);
                if (!nl) break;
                list = nl;
                cap = nc;
            }
            list[n++] = NULL;
            if (!id_elem && ux_xml_pattr(&x, "id", &v)) {
                const ox_rel *r = rel_by_id(rels, nr, v.p);
                size_t tl = r ? strlen(r->type) : 0;
                if (r && !r->external && tl >= 6 && !strcmp(r->type + tl - 6, "/image")) list[n - 1] = r->target;
            }
        } else if (id_elem && n && ux_xml_is(&x, id_elem) && ux_xml_pattr(&x, "id", &v)) {
            const ox_rel *r = rel_by_id(rels, nr, v.p);
            size_t tl = r ? strlen(r->type) : 0;
            if (r && !r->external && tl >= 6 && !strcmp(r->type + tl - 6, "/image")) list[n - 1] = r->target;
        }
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&v);
    *out = list;
    return n;
}

static void xl_read_richdata(xl_ctx *c, const ox_rel *rels, size_t nr)
{
    ox_pkg *p = c->p;
    ux_doc *d = p->doc;
    const ox_rel *meta = rel_by_type(rels, nr, "/sheetMetadata"), *rv = rel_by_type(rels, nr, "/rdRichValue"),
                 *rvs = rel_by_type(rels, nr, "/rdRichValueStructure"), *rel = rel_by_type(rels, nr, "/richValueRel"),
                 *web = rel_by_type(rels, nr, "/rdRichValueWebImage");
    ux_buf b, v, text;
    ux_xml x;
    int ev, type_no = 0, rich_type = -1, in_future = 0, in_value = 0, in_v = 0;
    long *future = NULL, *vm_rv = NULL;
    size_t n_future = 0, cap_future = 0, n_vmr = 0, cap_vmr = 0, n_s = 0, cap_s = 0, n_rv = 0, k;
    xl_rvs *st = NULL;
    char **rel_t = NULL, **web_t = NULL;
    size_t n_rel = 0, n_web = 0;
    ux_str *rv_alt = NULL;
    unsigned char *rv_ok = NULL;
    size_t cap_rv = 0;
    if (!meta || !rv || !rvs || (!rel && !web)) return;
    if (!ux_zip_find(&p->zip, meta->target) || !ux_zip_find(&p->zip, rv->target) || !ux_zip_find(&p->zip, rvs->target)) return;
    ux_buf_init(&b);
    ux_buf_init(&v);
    ux_buf_init(&text);
    /* metadata: the XLRICHVALUE type, its future blocks, and the value metadata */
    if (!read_part(p, meta->target, &b)) {
        ux_xml_init(&x, b.p, b.n, 64);
        while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
            if (ev == UX_XML_END) {
                if (ux_xml_is(&x, "futureMetadata")) in_future = 0;
                else if (ux_xml_is(&x, "valueMetadata")) in_value = 0;
                continue;
            }
            if (ev != UX_XML_START) continue;
            if (ux_xml_is(&x, "metadataType")) {
                type_no++;
                if (rich_type < 0 && ux_xml_attr(&x, "name", &v) && !strcmp(v.p, "XLRICHVALUE")) rich_type = type_no;
            } else if (ux_xml_is(&x, "futureMetadata")) {
                in_future = ux_xml_attr(&x, "name", &v) && !strcmp(v.p, "XLRICHVALUE");
            } else if (ux_xml_is(&x, "valueMetadata")) {
                in_value = 1;
            } else if (in_future && ux_xml_is(&x, "bk")) {
                if (n_future == cap_future) {
                    size_t nc = cap_future ? cap_future * 2 : 16;
                    long *nf = nc > XL_MAX_RV ? NULL : (long *)realloc(future, nc * sizeof *nf);
                    if (!nf) break;
                    future = nf;
                    cap_future = nc;
                }
                future[n_future++] = -1;
            } else if (in_future && n_future && ux_xml_is(&x, "rvb") && future[n_future - 1] < 0) {
                future[n_future - 1] = attr_long(&x, "i", &v, -1);
            } else if (in_value && ux_xml_is(&x, "rc")) {
                long t = attr_long(&x, "t", &v, -1), fi = attr_long(&x, "v", &v, -1);
                if (n_vmr == cap_vmr) {
                    size_t nc = cap_vmr ? cap_vmr * 2 : 16;
                    long *nv = nc > XL_MAX_RV ? NULL : (long *)realloc(vm_rv, nc * sizeof *nv);
                    if (!nv) break;
                    vm_rv = nv;
                    cap_vmr = nc;
                }
                vm_rv[n_vmr++] = t == rich_type && rich_type > 0 && fi >= 0 && (size_t)fi < n_future ? future[fi] : -1;
            }
        }
        ux_xml_free(&x);
    }
    /* the structures: type, and the positions of the image key and of Text */
    if (!read_part(p, rvs->target, &b)) {
        int key = 0;
        ux_xml_init(&x, b.p, b.n, 64);
        while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
            if (ev != UX_XML_START) continue;
            if (ux_xml_is(&x, "s")) {
                if (n_s == cap_s) {
                    size_t nc = cap_s ? cap_s * 2 : 8;
                    xl_rvs *ns = nc > XL_MAX_RV ? NULL : (xl_rvs *)realloc(st, nc * sizeof *ns);
                    if (!ns) break;
                    st = ns;
                    cap_s = nc;
                }
                memset(&st[n_s], 0, sizeof st[n_s]);
                st[n_s].pos_key = st[n_s].text_key = -1;
                if (ux_xml_attr(&x, "t", &v)) snprintf(st[n_s].t, sizeof st[n_s].t, "%s", v.p);
                n_s++;
                key = 0;
            } else if (n_s && ux_xml_is(&x, "k")) {
                xl_rvs *sp = &st[n_s - 1];
                if (ux_xml_attr(&x, "n", &v)) {
                    if (!strcmp(v.p, "Text")) { if (sp->text_key < 0) sp->text_key = key; }
                    else if ((!strcmp(sp->t, "_localImage") && !strcmp(v.p, "_rvRel:LocalImageIdentifier")) ||
                             (!strcmp(sp->t, "_webimage") && !strcmp(v.p, "WebImageIdentifier")))
                        if (sp->pos_key < 0) sp->pos_key = key;
                }
                key++;
            }
        }
        ux_xml_free(&x);
    }
    if (rel && ux_zip_find(&p->zip, rel->target)) n_rel = xl_part_list(p, rel->target, "rel", NULL, &rel_t);
    if (web && ux_zip_find(&p->zip, web->target)) n_web = xl_part_list(p, web->target, "webImageSrd", "blip", &web_t);
    /* the rich values that are images */
    if (!read_part(p, rv->target, &b)) {
        long s_idx = -1, pos = -1;
        int vi = 0;
        ux_str alt = {NULL, 0};
        ux_xml_init(&x, b.p, b.n, 64);
        while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
            if (ev == UX_XML_START && ux_xml_is(&x, "rv")) {
                s_idx = attr_long(&x, "s", &v, -1);
                vi = 0;
                pos = -1;
                alt.p = NULL;
                alt.n = 0;
            } else if (ev == UX_XML_START && ux_xml_is(&x, "v")) {
                in_v = 1;
                ux_buf_reset(&text);
            } else if (ev == UX_XML_TEXT && in_v) {
                ux_buf_put(&text, x.text.p, x.text.n);
            } else if (ev == UX_XML_END && ux_xml_is(&x, "v")) {
                if (s_idx >= 0 && (size_t)s_idx < n_s) {
                    if (vi == st[s_idx].pos_key) pos = text.n ? strtol(text.p, NULL, 10) : -1;
                    if (vi == st[s_idx].text_key && text.n) alt = ux_doc_str(d, text.p, text.n);
                }
                vi++;
                in_v = 0;
            } else if (ev == UX_XML_END && ux_xml_is(&x, "rv")) {
                int ok = 0;
                if (n_rv == cap_rv) {
                    size_t nc = cap_rv ? cap_rv * 2 : 16;
                    ux_str *na = nc > XL_MAX_RV ? NULL : (ux_str *)realloc(rv_alt, nc * sizeof *na);
                    unsigned char *no;
                    if (!na) break;
                    rv_alt = na;
                    no = (unsigned char *)realloc(rv_ok, nc);
                    if (!no) break;
                    rv_ok = no;
                    cap_rv = nc;
                }
                if (s_idx >= 0 && (size_t)s_idx < n_s && pos >= 0) {
                    if (!strcmp(st[s_idx].t, "_localImage")) ok = (size_t)pos < n_rel && rel_t[pos];
                    else if (!strcmp(st[s_idx].t, "_webimage")) ok = (size_t)pos < n_web && web_t[pos];
                }
                rv_ok[n_rv] = (unsigned char)ok;
                rv_alt[n_rv] = alt.p ? alt : ux_doc_str(d, "", 0);
                n_rv++;
            }
        }
        ux_xml_free(&x);
    }
    if (n_vmr) {
        c->vm_alt = (ux_str *)ux_arena_alloc(&d->arena, n_vmr * sizeof *c->vm_alt);
        c->vm_ok = (unsigned char *)ux_arena_alloc(&d->arena, n_vmr);
        if (c->vm_alt && c->vm_ok) {
            for (k = 0; k < n_vmr; k++) {
                long r = vm_rv[k];
                c->vm_ok[k] = r >= 0 && (size_t)r < n_rv && rv_ok[r];
                c->vm_alt[k] = c->vm_ok[k] ? rv_alt[r] : ux_doc_str(d, "", 0);
            }
            c->n_vm = n_vmr;
        }
    }
    free(future);
    free(vm_rv);
    free(st);
    free(rv_alt);
    free(rv_ok);
    ux_buf_free(&b);
    ux_buf_free(&v);
    ux_buf_free(&text);
}

/* openpyxl keeps the pictures PIL reads; docling adds metafiles through
 * LibreOffice. 1 raster, 2 metafile, 0 neither (skipped). */
static int xl_image_kind(ox_pkg *p, const char *target)
{
    const ux_zip_entry *e = ux_zip_find(&p->zip, target);
    ux_buf b;
    int k = 0;
    const unsigned char *u;
    if (!e) return 0;
    ux_buf_init(&b);
    if (!ux_zip_peek(&p->zip, e, &b, 64) && b.n >= 4) {
        u = (const unsigned char *)b.p;
        if ((b.n >= 8 && !memcmp(u, "\x89PNG\r\n\x1a\n", 8)) || (u[0] == 0xFF && u[1] == 0xD8) || !memcmp(u, "GIF8", 4) ||
            (u[0] == 'B' && u[1] == 'M') || !memcmp(u, "II*\0", 4) || !memcmp(u, "MM\0*", 4) ||
            (b.n >= 12 && !memcmp(u, "RIFF", 4) && !memcmp(u + 8, "WEBP", 4)))
            k = 1;
        else if ((b.n >= 44 && u[0] == 1 && u[1] == 0 && u[2] == 0 && u[3] == 0 && !memcmp(u + 40, " EMF", 4)) ||
                 !memcmp(u, "\xd7\xcd\xc6\x9a", 4) || ((u[0] == 1 || u[0] == 2) && u[1] == 0 && u[2] == 9 && u[3] == 0))
            k = 2;
    }
    ux_buf_free(&b);
    return k;
}

typedef struct {
    int    kind;           /* 0 two-cell, 1 one-cell, 2 absolute anchor */
    size_t l, t, r, b;
    char  *pic_rid;        /* a picture's blip */
    char  *chart_rid;      /* a chart's c:chart */
} xl_anchor;

static void xl_add_item(xl_ctx *c, ux_block *b)
{
    if (b->prov.r > c->page_w) c->page_w = b->prov.r;
    if (b->prov.b > c->page_h) c->page_h = b->prov.b;
}

/* The pictures and charts of a drawing part, as openpyxl lists them: by kind
 * of anchor (two-cell, one-cell, absolute), pictures before metafiles before
 * charts. */
static int xl_drawing(xl_ctx *c, const char *path, size_t page, int layer)
{
    ox_pkg *p = c->p;
    ux_doc *d = p->doc;
    ux_buf b, v;
    ux_xml x;
    ox_rel *rels;
    size_t nr, na = 0, cap = 0, i;
    xl_anchor *an = NULL, *cur = NULL;
    int ev, rc = 0, pass, kind;
    int in_from = 0, in_to = 0, in_pic = 0, in_frame = 0, in_col = 0, in_row = 0, depth = 0, anchor_depth = 0;
    ux_buf_init(&b);
    ux_buf_init(&v);
    if (!ux_zip_find(&p->zip, path) || read_part(p, path, &b)) { ux_buf_free(&b); return 0; }
    nr = read_rels(p, path, &rels);
    ux_xml_init(&x, b.p, b.n, 128);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
        if (ev == UX_XML_START) {
            depth++;
            if (!cur && (ux_xml_is(&x, "twoCellAnchor") || ux_xml_is(&x, "oneCellAnchor") || ux_xml_is(&x, "absoluteAnchor"))) {
                if (na == cap) {
                    size_t nc = cap ? cap * 2 : 16;
                    xl_anchor *nn;
                    if (nc > 100000) break;
                    nn = (xl_anchor *)realloc(an, nc * sizeof *nn);
                    if (!nn) { rc = UX_E_NOMEM; break; }
                    an = nn;
                    cap = nc;
                }
                cur = &an[na++];
                memset(cur, 0, sizeof *cur);
                cur->kind = ux_xml_is(&x, "twoCellAnchor") ? 0 : ux_xml_is(&x, "oneCellAnchor") ? 1 : 2;
                anchor_depth = depth;
            } else if (cur && depth == anchor_depth + 1) {
                in_from = ux_xml_is(&x, "from");
                in_to = ux_xml_is(&x, "to");
                in_pic = ux_xml_is(&x, "pic");
                in_frame = ux_xml_is(&x, "graphicFrame");
            } else if (cur && (in_from || in_to) && depth == anchor_depth + 2) {
                in_col = ux_xml_is(&x, "col");
                in_row = ux_xml_is(&x, "row");
            } else if (cur && in_pic && ux_xml_is(&x, "blip") && !cur->pic_rid && ux_xml_pattr(&x, "embed", &v)) {
                cur->pic_rid = dupn(d, v.p, v.n);
            } else if (cur && in_frame && ux_xml_is(&x, "chart") && !cur->chart_rid && ux_xml_pattr(&x, "id", &v)) {
                cur->chart_rid = dupn(d, v.p, v.n);
            }
            if (x.empty) { /* END follows */ }
        } else if (ev == UX_XML_TEXT) {
            if (cur && (in_col || in_row)) {
                long n = strtol(x.text.p, NULL, 10);
                size_t u = n > 0 && n < 20000000 ? (size_t)n : 0;
                if (in_from && in_col) cur->l = u;
                else if (in_from && in_row) cur->t = u;
                else if (in_to && in_col) cur->r = u;
                else if (in_to && in_row) cur->b = u;
            }
        } else if (ev == UX_XML_END) {
            if (cur && depth == anchor_depth) {
                if (cur->kind == 0) { cur->r += 1; cur->b += 1; }
                else if (cur->kind == 1) { cur->r = cur->l + 1; cur->b = cur->t + 1; }
                else cur->l = cur->t = cur->r = cur->b = 0;
                cur = NULL;
                in_from = in_to = in_pic = in_frame = 0;
            } else if (cur && depth == anchor_depth + 1) {
                in_from = in_to = in_pic = in_frame = 0;
            } else if (cur && depth == anchor_depth + 2) {
                in_col = in_row = 0;
            }
            depth--;
        }
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    /* pictures (raster, then metafiles), then charts; each by anchor kind */
    for (pass = 0; pass < 3 && !rc; pass++)
        for (kind = 0; kind < 3 && !rc; kind++)
            for (i = 0; i < na && !rc; i++) {
                const ox_rel *r;
                ux_block *pic;
                if (an[i].kind != kind) continue;
                if (pass < 2) {
                    if (!an[i].pic_rid || !(r = rel_by_id(rels, nr, an[i].pic_rid)) || r->external) continue;
                    if (xl_image_kind(p, r->target) != pass + 1) continue;
                    if (!(pic = ux_doc_new_block(d, UX_PICTURE))) { rc = UX_E_NOMEM; break; }
                } else {
                    ux_buf cb;
                    if (!an[i].chart_rid || !(r = rel_by_id(rels, nr, an[i].chart_rid)) || r->external ||
                        !ux_zip_find(&p->zip, r->target))
                        continue;
                    if (!(pic = ux_doc_new_block(d, UX_PICTURE))) { rc = UX_E_NOMEM; break; }
                    pic->level = 1; /* the caption is a text before the picture */
                    ux_buf_init(&cb);
                    if (!read_part(p, r->target, &cb)) rc = ux_chart_read(d, cb.p, cb.n, pic);
                    ux_buf_free(&cb);
                    if (rc) break;
                }
                set_prov(pic, page, an[i].l, an[i].t, an[i].r, an[i].b);
                pic->layer = layer;
                xl_add_item(c, pic);
                ux_doc_push(d, pic);
            }
    free(an);
    ux_buf_free(&v);
    return rc;
}

/* ---- xlsx comments, as docling's msexcel_backend writes them */

static void pp_strip(const char **s, size_t *n);
static int pp_comment_group(ux_doc *d, const char *name);

static const char *xl_find(const char *h, size_t hn, const char *nd, size_t nn)
{
    size_t i;
    for (i = 0; i + nn <= hn; i++)
        if (!memcmp(h + i, nd, nn)) return h + i;
    return NULL;
}

typedef struct {
    size_t      idx;
    const char *id, *parent;   /* threaded: the comment's id and its parent's */
    ux_str      author, text;
    int         has_ts;
    double      key;           /* the time in UTC seconds, for ordering */
    char        ts[48];        /* isoformat(timespec="milliseconds") */
} xl_cm;

static int xl_digits(const char *s, int n, int *v)
{
    int i, r = 0;
    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        r = r * 10 + (s[i] - '0');
    }
    *v = r;
    return 1;
}

static long xl_days(int y, int m, int d) /* days since 1970-01-01, proleptic Gregorian */
{
    y -= m <= 2;
    {
        long era = (y >= 0 ? y : y - 399) / 400;
        long yoe = y - era * 400;
        long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
        long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        return era * 146097 + doe - 719468;
    }
}

/* a threaded comment's dT ("2026-06-18T17:12:37.41Z") as docling formats it */
static void xl_timestamp(xl_cm *e, const char *s)
{
    int Y, M, D, h, mi, sec, us = 0, off = 0, tz = 0, k = 0;
    static const int mdays[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const char *p;
    if (strlen(s) < 19 || !xl_digits(s, 4, &Y) || s[4] != '-' || !xl_digits(s + 5, 2, &M) || s[7] != '-' ||
        !xl_digits(s + 8, 2, &D) || (s[10] != 'T' && s[10] != ' ') || !xl_digits(s + 11, 2, &h) || s[13] != ':' ||
        !xl_digits(s + 14, 2, &mi) || s[16] != ':' || !xl_digits(s + 17, 2, &sec))
        return;
    if (Y < 1 || M < 1 || M > 12 || D < 1 || D > mdays[M - 1] ||
        (M == 2 && D == 29 && !((Y % 4 == 0 && Y % 100) || Y % 400 == 0)) || h > 23 || mi > 59 || sec > 59)
        return;
    p = s + 19;
    if (*p == '.') { /* docling pads or cuts the fraction to 6 digits */
        p++;
        for (k = 0; k < 6; k++) {
            us *= 10;
            if (*p >= '0' && *p <= '9') us += *p++ - '0';
        }
        while (*p >= '0' && *p <= '9') p++;
    }
    if (*p == 'Z') { tz = 1; p++; }
    else if (*p == '+' || *p == '-') {
        int oh, om;
        if (!xl_digits(p + 1, 2, &oh) || p[3] != ':' || !xl_digits(p + 4, 2, &om) || oh > 23 || om > 59) return;
        off = (oh * 60 + om) * (*p == '-' ? -1 : 1);
        tz = 1;
        p += 6;
    }
    if (*p) return;
    e->has_ts = 1;
    e->key = (double)xl_days(Y, M, D) * 86400.0 + h * 3600.0 + mi * 60.0 + sec + us / 1e6 - off * 60.0;
    k = snprintf(e->ts, sizeof e->ts, "%04d-%02d-%02dT%02d:%02d:%02d.%03d", Y, M, D, h, mi, sec, us / 1000);
    if (tz && k > 0) snprintf(e->ts + k, sizeof e->ts - (size_t)k, "%c%02d:%02d", off < 0 ? '-' : '+', abs(off) / 60, abs(off) % 60);
}

static int xl_cm_key(const xl_cm *a, const xl_cm *b) /* (no time, time, index) */
{
    if (a->has_ts != b->has_ts) return a->has_ts ? -1 : 1;
    if (a->has_ts && a->key != b->key) return a->key < b->key ? -1 : 1;
    return a->idx < b->idx ? -1 : a->idx > b->idx;
}

/* docling's _order_comment_thread: each comment before its replies, replies
 * by time then document order; comments in a cycle at the end */
static void xl_thread_order(xl_cm *e, size_t n, size_t *out)
{
    size_t *stack = (size_t *)malloc((n ? n : 1) * n * sizeof *stack), sp = 0, no = 0, i, j;
    unsigned char *seen = (unsigned char *)calloc(n ? n : 1, 1);
    if (!stack || !seen) {
        for (i = 0; i < n; i++) out[i] = i;
        free(stack);
        free(seen);
        return;
    }
#define XL_HAS_ID(x) ((x) && *(x))
#define XL_PUSH_SORTED(pred)                                                                      \
    do {                                                                                          \
        size_t base = sp;                                                                         \
        for (j = 0; j < n; j++)                                                                   \
            if (pred) {                                                                           \
                size_t q = sp++;                                                                  \
                while (q > base && xl_cm_key(&e[stack[q - 1]], &e[j]) < 0) { stack[q] = stack[q - 1]; q--; } \
                stack[q] = j;                                                                     \
            }                                                                                     \
    } while (0)
    /* the roots: no parent among the ids */
    {
        int *root = (int *)calloc(n ? n : 1, sizeof *root);
        if (!root) { for (i = 0; i < n; i++) out[i] = i; free(stack); free(seen); return; }
        for (i = 0; i < n; i++) {
            root[i] = 1;
            if (XL_HAS_ID(e[i].parent))
                for (j = 0; j < n; j++)
                    if (XL_HAS_ID(e[j].id) && !strcmp(e[j].id, e[i].parent)) { root[i] = 0; break; }
        }
        XL_PUSH_SORTED(root[j]);
        free(root);
    }
    while (sp) {
        size_t k = stack[--sp];
        if (seen[k]) continue;
        seen[k] = 1;
        out[no++] = k;
        if (sp + n > n * n) continue;
        XL_PUSH_SORTED(XL_HAS_ID(e[k].id) && XL_HAS_ID(e[j].parent) && !strcmp(e[j].parent, e[k].id));
    }
    for (i = 0; i < n; i++)
        if (!seen[i]) out[no++] = i;
#undef XL_PUSH_SORTED
#undef XL_HAS_ID
    free(stack);
    free(seen);
}

static void xl_coord(char *out, size_t cap, size_t row, size_t col)
{
    char letters[16];
    int k = 0, i;
    size_t c = col + 1;
    while (c && k < 15) {
        letters[k++] = (char)('A' + (c - 1) % 26);
        c = (c - 1) / 26;
    }
    for (i = 0; i < k / 2; i++) { char t = letters[i]; letters[i] = letters[k - 1 - i]; letters[k - 1 - i] = t; }
    letters[k] = '\0';
    snprintf(out, cap, "%s%zu", letters, row + 1);
}

typedef struct {
    size_t row, col;
    ux_str author, text;
} xl_note;

static int xl_note_cmp(const void *a, const void *b)
{
    const xl_note *x = (const xl_note *)a, *y = (const xl_note *)b;
    if (x->row != y->row) return x->row < y->row ? -1 : 1;
    return x->col < y->col ? -1 : x->col > y->col;
}

static int xl_put_comment(ux_doc *d, const ux_block *target, const char *author, size_t an, const char *ts, const char *text, size_t tn)
{
    ux_buf o;
    ux_block *b;
    ux_buf_init(&o);
    if (an || (ts && *ts)) {
        ux_buf_putc(&o, '[');
        if (an) { ux_buf_puts(&o, "author: "); ux_buf_put(&o, author, an); }
        if (ts && *ts) { if (an) ux_buf_puts(&o, ", "); ux_buf_puts(&o, "time: "); ux_buf_puts(&o, ts); }
        ux_buf_putc(&o, ']');
        if (tn) ux_buf_puts(&o, ": ");
    }
    ux_buf_put(&o, text, tn);
    b = o.oom ? NULL : ux_doc_add_text(d, UX_PARAGRAPH, 0, o.p ? o.p : "", o.n);
    ux_buf_free(&o);
    if (!b) return UX_E_NOMEM;
    b->layer = UX_LAYER_NOTES;
    b->target = target;
    return 0;
}

/* docling's _find_cell_item: the first body item of the sheet, in the order
 * of the sheet group, whose box (in cells) holds the cell */
static const ux_block *xl_cell_item(const ux_block *mark, size_t page, size_t row, size_t col)
{
    const ux_block *b, *best = NULL;
    for (b = mark->next; b; b = b->next) {
        if (b->layer != UX_LAYER_BODY || !b->prov.has_bbox || b->prov.page != page) continue;
        if (b->prov.l <= (double)col && (double)col < b->prov.r && b->prov.t <= (double)row && (double)row < b->prov.b &&
            (!best || b->prov.t < best->prov.t))
            best = b; /* the sheet lists its items by top, stable */
    }
    return best;
}

/* The comments of a sheet: a notes group per cell with a comment inside the
 * sheet's data bounds, in row-major order. A cell's thread comes from the
 * threaded comments of the sheet when it has one there. */
static int xl_comments(xl_ctx *c, const char *name, const char *path, const ox_grid *g, const xl_merge *merges, size_t n_merges,
                       const ux_block *mark, size_t page)
{
    static const char rel_type[] = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/comments";
    ox_pkg *p = c->p;
    ux_doc *d = p->doc;
    ox_rel *rels;
    size_t nr = read_rels(p, path, &rels), k, n_notes = 0, cap = 0, r0 = (size_t)-1, r1 = 0, c0 = (size_t)-1, c1 = 0, i;
    xl_note *notes = NULL;
    ux_buf raw, v;
    xdom cd, td;
    int rc = 0, have_td = 0;
    const ox_rel *cr = NULL;
    for (k = 0; k < nr; k++)
        if (!rels[k].external && !strcmp(rels[k].type, rel_type) && ux_zip_find(&p->zip, rels[k].target)) cr = &rels[k];
    if (!cr) return 0;
    ux_buf_init(&raw);
    ux_buf_init(&v);
    memset(&td, 0, sizeof td);
    if (read_part(p, cr->target, &raw) || xd_parse(&cd, raw.p ? raw.p : "", raw.n, 1000000)) {
        ux_buf_free(&raw);
        return 0;
    }
    {   /* the legacy comments (openpyxl's cell.comment: the last one of a cell wins) */
        int root = cd.count > 1 ? 1 : -1, list = xd_child(&cd, root, "commentList"), au = xd_child(&cd, root, "authors"), cm;
        for (cm = xd_child(&cd, list, "comment"); cm >= 0; cm = xd_next(&cd, cm, "comment")) {
            size_t row, col;
            long long aid;
            int a = -1, t = xd_child(&cd, cm, "text"), q;
            ux_buf txt;
            if (!xd_attr(&cd, cm, "ref", &v) || !v.p || !col_from_ref(v.p, &col, &row)) continue;
            for (i = 0; i < n_notes; i++)
                if (notes[i].row == row && notes[i].col == col) break;
            if (i == n_notes) {
                if (n_notes == cap) {
                    size_t nc = cap ? cap * 2 : 16;
                    xl_note *nn = (xl_note *)realloc(notes, nc * sizeof *nn);
                    if (!nn) { rc = UX_E_NOMEM; break; }
                    notes = nn;
                    cap = nc;
                }
                n_notes++;
            }
            notes[i].row = row;
            notes[i].col = col;
            notes[i].author.p = "";
            notes[i].author.n = 0;
            if (xd_long(&cd, cm, "authorId", &v, &aid) && aid >= 0)
                for (a = xd_child(&cd, au, "author"); a >= 0 && aid > 0; a = xd_next(&cd, a, "author")) aid--;
            if (a >= 0) {
                size_t an;
                const char *as = xd_text(&cd, a, &an);
                notes[i].author = ux_doc_str(d, as, an);
            }
            ux_buf_init(&txt);
            {   /* openpyxl's Text.content: the plain text, then the runs */
                size_t tn;
                const char *ts = xd_text(&cd, xd_child(&cd, t, "t"), &tn);
                ux_buf_put(&txt, ts, tn);
                for (q = xd_child(&cd, t, "r"); q >= 0; q = xd_next(&cd, q, "r")) {
                    ts = xd_text(&cd, xd_child(&cd, q, "t"), &tn);
                    ux_buf_put(&txt, ts, tn);
                }
            }
            {
                const char *ts = txt.p ? txt.p : "";
                size_t tn = txt.n;
                pp_strip(&ts, &tn);
                notes[i].text = ux_doc_str(d, ts, tn);
            }
            ux_buf_free(&txt);
            if (!notes[i].text.p || !notes[i].author.p) { rc = UX_E_NOMEM; break; }
        }
    }
    if (rc || !n_notes) goto done;
    /* the data bounds: the cells with values and the merged ranges */
    for (i = 0; i < g->rows; i++)
        for (k = 0; k < g->cols; k++)
            if (g->cells[i * g->cap_cols + k].n) {
                if (i < r0) r0 = i;
                if (i > r1) r1 = i;
                if (k < c0) c0 = k;
                if (k > c1) c1 = k;
            }
    for (i = 0; i < n_merges; i++) {
        if (merges[i].r0 < r0) r0 = merges[i].r0;
        if (merges[i].r1 > r1) r1 = merges[i].r1;
        if (merges[i].c0 < c0) c0 = merges[i].c0;
        if (merges[i].c1 > c1) c1 = merges[i].c1;
    }
    if (r0 == (size_t)-1) r0 = r1 = c0 = c1 = 0;
    qsort(notes, n_notes, sizeof *notes, xl_note_cmp);
    {   /* the threaded comments of the sheet and the people */
        char tpath[64];
        snprintf(tpath, sizeof tpath, "xl/threadedComments/threadedComment%zu.xml", c->ws_num);
        if (c->ws_num && ux_zip_find(&p->zip, tpath)) {
            ux_buf_reset(&raw);
            xd_free(&cd);
            memset(&cd, 0, sizeof cd);
            if (!read_part(p, tpath, &raw) && !xd_parse(&td, raw.p ? raw.p : "", raw.n, 1000000)) have_td = 1;
        }
        if (have_td && !c->persons_read) {
            c->persons_read = 1;
            ux_buf_init(&c->persons);
            if (!ux_zip_find(&p->zip, "xl/persons/person.xml") || read_part(p, "xl/persons/person.xml", &c->persons) ||
                xd_parse(&c->pdom, c->persons.p ? c->persons.p : "", c->persons.n, 1000000))
                c->pdom.count = 0;
        }
    }
    for (i = 0; i < n_notes && !rc; i++) {
        xl_note *nt = &notes[i];
        char coord[40], gname[512];
        xl_cm *th = NULL;
        size_t nth = 0, cth = 0, j, *ord;
        const ux_block *target;
        if (nt->row < r0 || nt->row > r1 || nt->col < c0 || nt->col > c1) continue;
        target = xl_cell_item(mark, page, nt->row, nt->col);
        xl_coord(coord, sizeof coord, nt->row, nt->col);
        if (have_td) {
            int tc;
            for (tc = xd_child(&td, td.count > 1 ? 1 : -1, "threadedComment"); tc >= 0; tc = xd_next(&td, tc, "threadedComment")) {
                xl_cm *e;
                int tx = xd_child(&td, tc, "text"), pe;
                if (!xd_attr(&td, tc, "ref", &v) || !v.p || strcmp(v.p, coord) || tx < 0) continue;
                if (nth >= 1000) break; /* the thread order is quadratic */
                if (nth == cth) {
                    size_t nc = cth ? cth * 2 : 8;
                    xl_cm *ne = (xl_cm *)realloc(th, nc * sizeof *ne);
                    if (!ne) { rc = UX_E_NOMEM; break; }
                    th = ne;
                    cth = nc;
                }
                e = &th[nth];
                memset(e, 0, sizeof *e);
                e->idx = nth;
                e->text.p = xd_text(&td, tx, &e->text.n);
                e->id = xd_attr(&td, tc, "id", &v) && v.p ? dupn(d, v.p, v.n) : NULL;
                e->parent = xd_attr(&td, tc, "parentId", &v) && v.p ? dupn(d, v.p, v.n) : NULL;
                e->author.p = "Unknown";
                e->author.n = 7;
                if (xd_attr(&td, tc, "personId", &v) && v.p)
                    for (pe = xd_desc(&c->pdom, 0, "person"); pe >= 0; pe = xd_next(&c->pdom, pe, "person")) {
                        ux_buf id;
                        int m;
                        ux_buf_init(&id);
                        m = xd_attr(&c->pdom, pe, "id", &id) && id.n && !strcmp(id.p, v.p);
                        ux_buf_free(&id);
                        if (m) {
                            ux_buf dn;
                            ux_buf_init(&dn);
                            if (xd_attr(&c->pdom, pe, "displayName", &dn) && dn.n) {
                                e->author.p = dupn(d, dn.p, dn.n);
                                e->author.n = dn.n;
                            }
                            ux_buf_free(&dn);
                            break;
                        }
                    }
                if (xd_attr(&td, tc, "dT", &v) && v.p) xl_timestamp(e, v.p);
                if (!e->author.p) { rc = UX_E_NOMEM; break; }
                nth++;
            }
            if (rc) { free(th); break; }
        }
        snprintf(gname, sizeof gname, "comment-%.400s-%s", name ? name : "", coord);
        if (nth) {
            size_t live = 0;
            ord = (size_t *)malloc(nth * sizeof *ord);
            if (!ord) { free(th); rc = UX_E_NOMEM; break; }
            xl_thread_order(th, nth, ord);
            for (j = 0; j < nth; j++) live += th[ord[j]].text.n > 0;
            if (live && !(rc = pp_comment_group(d, gname)))
                for (j = 0; j < nth && !rc; j++) {
                    const xl_cm *e = &th[ord[j]];
                    if (!e->text.n) continue;
                    rc = xl_put_comment(d, target, e->author.p, e->author.n, e->has_ts ? e->ts : NULL, e->text.p, e->text.n);
                }
            free(ord);
            free(th);
            continue;
        }
        free(th);
        {
            const char *au = nt->author.p, *tx = nt->text.p;
            size_t an = nt->author.n, tn = nt->text.n;
            if (an >= 4 && !memcmp(au, "tc={", 4) && tn && xl_find(tx, tn, "[Threaded comment]", 18)) {
                const char *m = xl_find(tx, tn, "Comment:\n", 9);
                if (m) {
                    tn -= (size_t)(m + 9 - tx);
                    tx = m + 9;
                    pp_strip(&tx, &tn);
                }
                au = "Threaded comment";
                an = strlen(au);
            }
            if (!tn) continue;
            if (!(rc = pp_comment_group(d, gname))) rc = xl_put_comment(d, target, au, an, NULL, tx, tn);
        }
    }
done:
    free(notes);
    xd_free(&cd);
    if (have_td) xd_free(&td);
    ux_buf_free(&raw);
    ux_buf_free(&v);
    return rc;
}

static int xl_sheet(xl_ctx *c, const char *name, const char *path, size_t page, int layer)
{
    ox_pkg *p = c->p;
    ux_doc *d = p->doc;
    ux_buf b, v, val, tval;
    ux_xml x;
    int ev, rc = 0, in_v = 0, in_t = 0, in_rph = 0, in_c = 0, in_is = 0;
    size_t row = 0, col = 0, cells = 0;
    long xf = 0;
    char ctype[16] = "";
    ox_grid g;
    xl_merge *merges = NULL;
    size_t n_merges = 0, cap_merges = 0;
    ux_cellpic *pics = NULL;
    size_t n_pics = 0, cap_pics = 0;
    long vm = 0;
    ux_block *mark, *bl;

    c->page_w = c->page_h = 0;
    memset(&g, 0, sizeof g);
    ux_buf_init(&b);
    ux_buf_init(&v);
    ux_buf_init(&val);
    ux_buf_init(&tval);
    if ((rc = read_part(p, path, &b)) != 0) { ux_buf_free(&b); return rc; }
    ux_xml_init(&x, b.p, b.n, 64);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
        if (ev == UX_XML_START) {
            if (ux_xml_is(&x, "row")) {
                long rr = attr_long(&x, "r", &v, -1);
                row = rr > 0 ? (size_t)rr - 1 : row + (g.rows ? 1 : 0);
                col = 0;
            } else if (ux_xml_is(&x, "c")) {
                size_t cc, rr;
                in_c = 1;
                if (ux_xml_attr(&x, "r", &v) && col_from_ref(v.p, &cc, &rr)) { col = cc; row = rr; }
                ctype[0] = '\0';
                if (ux_xml_attr(&x, "t", &v)) snprintf(ctype, sizeof ctype, "%s", v.p);
                vm = attr_long(&x, "vm", &v, 0);
                xf = attr_long(&x, "s", &v, 0);
                ux_buf_reset(&val);
                ux_buf_reset(&tval);
                if (x.empty) { in_c = 0; col++; ux_xml_next(&x); }
            } else if (in_c && ux_xml_is(&x, "v")) in_v = 1;
            else if (in_c && ux_xml_is(&x, "is")) in_is = 1;
            else if (in_is && ux_xml_is(&x, "rPh")) in_rph = 1;
            else if (in_is && ux_xml_is(&x, "t")) in_t = 1;
            else if (ux_xml_is(&x, "f")) ux_xml_skip(&x);
            else if (ux_xml_is(&x, "mergeCell") && ux_xml_attr(&x, "ref", &v)) {
                const char *colon = strchr(v.p, ':');
                xl_merge m;
                if (colon && col_from_ref(v.p, &m.c0, &m.r0) && col_from_ref(colon + 1, &m.c1, &m.r1) &&
                    m.r1 >= m.r0 && m.c1 >= m.c0) {
                    if (n_merges == cap_merges) {
                        size_t nc = cap_merges ? cap_merges * 2 : 16;
                        xl_merge *nm = (xl_merge *)ux_arena_realloc(&d->arena, merges, cap_merges * sizeof *nm, nc * sizeof *nm);
                        if (!nm) continue;
                        merges = nm;
                        cap_merges = nc;
                    }
                    merges[n_merges++] = m;
                }
            }
        } else if (ev == UX_XML_TEXT) {
            if (in_v) ux_buf_put(&val, x.text.p, x.text.n);
            else if (in_t && !in_rph) ux_buf_put(&tval, x.text.p, x.text.n);
        } else if (ev == UX_XML_END) {
            if (ux_xml_is(&x, "v")) in_v = 0;
            else if (ux_xml_is(&x, "t")) in_t = 0;
            else if (ux_xml_is(&x, "rPh")) in_rph = 0;
            else if (ux_xml_is(&x, "is")) in_is = 0;
            else if (ux_xml_is(&x, "c") && in_c) {
                char num[128];
                const char *s = NULL;
                size_t sn = 0;
                ux_str str = {"", 0};
                in_c = 0;
                if (!strcmp(ctype, "s")) {
                    long idx = val.n ? strtol(val.p, NULL, 10) : -1;
                    if (idx >= 0 && (size_t)idx < c->n_sst) str = c->sst[idx];
                } else if (!strcmp(ctype, "inlineStr")) {
                    s = tval.p; sn = tval.n;
                } else if (!strcmp(ctype, "b")) {
                    s = val.n && val.p[0] == '1' ? "True" : "False"; sn = strlen(s); /* str(bool) */
                    if (!val.n) s = NULL;
                } else if (!strcmp(ctype, "str") || !strcmp(ctype, "e") || !strcmp(ctype, "d")) {
                    s = val.p; sn = val.n;
                } else if (val.n) {
                    char *end;
                    double dv = strtod(val.p, &end);
                    if (end != val.p) {
                        ux_excel_value(num, sizeof num, val.p, val.n, dv, xl_fmt_code(c, xf), c->date1904);
                        s = num; sn = strlen(num);
                    } else { s = val.p; sn = val.n; }
                }
                /* docling keeps the value as it is, white space and all */
                if (s && sn) str = ux_doc_str(d, s, sn);
                /* an image placed in the cell: the error value is only a fallback */
                if (vm > 0 && (size_t)vm <= c->n_vm && c->vm_ok[vm - 1] && !strcmp(ctype, "e") && str.n) {
                    if (n_pics == cap_pics) {
                        size_t nc = cap_pics ? cap_pics * 2 : 16;
                        ux_cellpic *np = (ux_cellpic *)ux_arena_realloc(&d->arena, pics, cap_pics * sizeof *np, nc * sizeof *np);
                        if (!np) { rc = UX_E_NOMEM; break; }
                        pics = np;
                        cap_pics = nc;
                    }
                    pics[n_pics].r = row;
                    pics[n_pics].c = col;
                    pics[n_pics].alt = c->vm_alt[vm - 1];
                    n_pics++;
                }
                if (str.n) {
                    if (++cells > XL_MAX_CELLS) {
                        ux_doc_warn(d, UX_E_CAP, 0, "xlsx: sheet %s truncated at %zu cells", name, XL_MAX_CELLS);
                        break;
                    }
                    if (grid_set(&g, d, row, col, str)) { rc = UX_E_NOMEM; break; }
                }
                col++;
            }
        }
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&v);
    ux_buf_free(&val);
    ux_buf_free(&tval);
    if (rc) return rc;
    /* docling: a "sheet" group named after the sheet, for every sheet */
    if (!(bl = ux_doc_add_text(d, UX_SECTION, UX_SECTION_SHEET, name ? name : "", name ? strlen(name) : 0)))
        return UX_E_NOMEM;
    bl->layer = layer;
    mark = d->tail;
    if (cells && (rc = ux_emit_regions(d, g.cells, g.rows, g.cols, g.cap_cols, merges, n_merges, pics, n_pics, page)) != 0)
        return rc;
    for (bl = mark->next; bl; bl = bl->next) {
        xl_add_item(c, bl);
        if (bl->rich) {
            size_t k;
            for (k = 0; k < bl->rows * bl->cols; k++)
                if (bl->rich[k]) xl_add_item(c, bl->rich[k]);
        }
    }
    {   /* pictures and charts */
        ox_rel *rels;
        size_t nr = read_rels(p, path, &rels), k;
        for (k = 0; k < nr && !rc; k++) {
            size_t tl = strlen(rels[k].type);
            if (!rels[k].external && tl >= 8 && !strcmp(rels[k].type + tl - 8, "/drawing"))
                rc = xl_drawing(c, rels[k].target, page, layer);
        }
        if (rc) return rc;
    }
    for (bl = mark->next; bl; bl = bl->next) bl->layer = layer;
    mark->ordered = 1; /* docling sorts the items of a sheet by their top row */
    return xl_comments(c, name, path, &g, merges, n_merges, mark, page);
}

int ux_parse_xlsx(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ox_pkg p;
    xl_ctx c;
    ox_rel *rels;
    size_t nr, sheets = 0, ws_count = 0;
    const ox_rel *r;
    const char *wb;
    ux_buf b, v, id;
    ux_xml x;
    int ev, rc, hidden;
    double *pw, *ph;
    if ((rc = pkg_open(&p, data, len, o, doc, err)) != 0) return rc;
    memset(&c, 0, sizeof c);
    c.p = &p;
    pw = (double *)calloc(XL_MAX_SHEETS, sizeof *pw);
    ph = (double *)calloc(XL_MAX_SHEETS, sizeof *ph);
    if (!pw || !ph) { free(pw); free(ph); ux_zip_close(&p.zip); return UX_E_NOMEM; }
    wb = main_part(&p, "xl/workbook.xml");
    nr = read_rels(&p, wb, &rels);
    if ((r = rel_by_type(rels, nr, "/sharedStrings")) != NULL && ux_zip_find(&p.zip, r->target)) xl_read_sst(&c, r->target);
    if ((r = rel_by_type(rels, nr, "/styles")) != NULL && ux_zip_find(&p.zip, r->target)) xl_read_styles(&c, r->target);
    xl_read_richdata(&c, rels, nr);
    ux_buf_init(&b);
    ux_buf_init(&v);
    ux_buf_init(&id);
    if ((rc = read_part(&p, wb, &b)) != 0) { ux_zip_close(&p.zip); ux_buf_free(&b); free(pw); free(ph); return rc; }
    /* first pass for workbookPr/date1904, which precedes <sheets> anyway */
    ux_xml_init(&x, b.p, b.n, 64);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR && !rc) {
        if (ev != UX_XML_START) continue;
        if (ux_xml_is(&x, "workbookPr")) c.date1904 = attr_bool(&x, "date1904", &v, 0);
        else if (ux_xml_is(&x, "sheet") && ux_xml_pattr(&x, "id", &id)) {
            char *name = ux_xml_attr(&x, "name", &v) ? dupn(doc, v.p, v.n) : NULL;
            const ox_rel *sr = rel_by_id(rels, nr, id.p);
            if (!sr || sr->external || !ux_zip_find(&p.zip, sr->target)) {
                ux_doc_warn(doc, UX_E_FMT, sheets + 1, "xlsx: sheet %s has no part", name ? name : "?");
                continue;
            }
            if (sheets) {
                ux_block *pb = ux_doc_new_block(doc, UX_PAGEBREAK);
                if (pb) ux_doc_push(doc, pb);
            }
            sheets++;
            hidden = ux_xml_attr(&x, "state", &v) && (!strcmp(v.p, "hidden") || !strcmp(v.p, "veryHidden"));
            {   /* openpyxl numbers the worksheets (not the chart sheets) */
                size_t tl = strlen(sr->type);
                c.ws_num = tl >= 10 && !strcmp(sr->type + tl - 10, "/worksheet") ? ++ws_count : 0;
            }
            rc = xl_sheet(&c, name, sr->target, sheets, hidden ? UX_LAYER_INVISIBLE : UX_LAYER_BODY);
            if (!rc && sheets <= XL_MAX_SHEETS) {
                pw[sheets - 1] = c.page_w;
                ph[sheets - 1] = c.page_h;
            }
            if (rc && rc != UX_E_NOMEM) { /* one bad sheet does not lose the others */
                ux_doc_warn(doc, (ux_code)rc, sheets, "xlsx: sheet %s: %s", name ? name : "?", err->detail);
                rc = 0;
            }
        }
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&v);
    ux_buf_free(&id);
    ux_zip_close(&p.zip);
    /* docling: a page per sheet, as large as its items in cells */
    if (!rc && sheets && sheets <= XL_MAX_SHEETS) {
        doc->page_w = (double *)ux_arena_alloc(&doc->arena, sheets * sizeof(double));
        doc->page_h = (double *)ux_arena_alloc(&doc->arena, sheets * sizeof(double));
        if (doc->page_w && doc->page_h) {
            memcpy(doc->page_w, pw, sheets * sizeof(double));
            memcpy(doc->page_h, ph, sheets * sizeof(double));
            doc->n_pages = sheets;
        } else {
            doc->page_w = doc->page_h = NULL;
        }
    }
    free(pw);
    free(ph);
    if (c.persons_read) {
        xd_free(&c.pdom);
        ux_buf_free(&c.persons);
    }
    return rc;
}

/* ------------------------------------------------------------------- pptx */
/* As docling's mspowerpoint_backend: a "slide-N" chapter group and a page
 * per slide; shapes in visual order (rows of tops within 45720 EMU, then
 * left to right), groups recursed; every paragraph of a text shape is an
 * item with the shape's box (titles for title placeholders, list items by
 * the bullet that applies: the paragraph's, the shape's list style, the
 * layout placeholder's, the master's text styles, else level > 0); footer,
 * date and slide-number placeholders are furniture; hidden shapes and
 * slides are invisible; speaker notes are in the notes layer. */

#define PP_ROW_TOL  45720
#define PP_MAX_NODES 4000000
#define PP_MAX_OPEN 64

typedef struct {
    char   *path;
    ux_buf  raw;
    xdom    dom;
    int     ok;
    int     master;  /* layouts: the part index of their master, -1 */
} pp_part;

typedef struct {
    ox_pkg  *p;
    pp_part *parts;
    size_t   n_parts, cap_parts;
    double   sw, sh;     /* slide size, EMU */
    xdom    *d;          /* the current slide */
    ox_rel  *rels;
    size_t   nr;
    int      layout;     /* part index, -1 */
    size_t   page;
    ux_buf   v, t;       /* scratch */
    int      types;      /* the part index of [Content_Types].xml, -1 */
    int      authors;    /* the part index of the comment authors, -1 */
} pp_ctx;

static int pp_load(pp_ctx *c, const char *path)
{
    size_t i;
    pp_part *pt;
    for (i = 0; i < c->n_parts; i++)
        if (!strcmp(c->parts[i].path, path)) return c->parts[i].ok ? (int)i : -1;
    if (c->n_parts == c->cap_parts) {
        size_t nc = c->cap_parts ? c->cap_parts * 2 : 8;
        pp_part *np = (pp_part *)realloc(c->parts, nc * sizeof *np);
        if (!np) return -1;
        c->parts = np;
        c->cap_parts = nc;
    }
    pt = &c->parts[c->n_parts];
    memset(pt, 0, sizeof *pt);
    pt->master = -1;
    pt->path = dupn(c->p->doc, path, strlen(path));
    if (!pt->path) return -1;
    c->n_parts++;
    ux_buf_init(&pt->raw);
    if (!ux_zip_find(&c->p->zip, path) || read_part(c->p, path, &pt->raw)) return -1;
    if (xd_parse(&pt->dom, pt->raw.p ? pt->raw.p : "", pt->raw.n, PP_MAX_NODES)) return -1;
    pt->ok = 1;
    return (int)(c->n_parts - 1);
}

static void pp_free_parts(pp_ctx *c)
{
    size_t i;
    for (i = 0; i < c->n_parts; i++) {
        xd_free(&c->parts[i].dom);
        ux_buf_free(&c->parts[i].raw);
    }
    free(c->parts);
}

/* Python's str.isspace() for the code point at s */
static int pp_space(const char *s, size_t n, size_t *len)
{
    uint32_t u;
    *len = ux_utf8_next((const uint8_t *)s, n, &u);
    return (u >= 9 && u <= 13) || (u >= 0x1c && u <= 0x20) || u == 0x85 || u == 0xA0 || u == 0x1680 ||
           (u >= 0x2000 && u <= 0x200A) || u == 0x2028 || u == 0x2029 || u == 0x202F || u == 0x205F || u == 0x3000;
}

static int pp_blank(const char *s, size_t n)
{
    size_t i = 0, l;
    while (i < n) {
        if (!pp_space(s + i, n - i, &l)) return 0;
        i += l;
    }
    return 1;
}

/* str.strip(): the bounds of s without leading and trailing white space */
static void pp_strip(const char **s, size_t *n)
{
    size_t i = 0, l, end;
    while (i < *n && pp_space(*s + i, *n - i, &l)) i += l;
    end = i;
    {
        size_t k = i;
        while (k < *n) {
            int sp = pp_space(*s + k, *n - k, &l);
            k += l;
            if (!sp) end = k;
        }
    }
    *s += i;
    *n = end - i;
}

/* the p:nvXxPr child of a shape */
static int pp_nv(const xdom *d, int sh)
{
    int k;
    for (k = d->n[sh].child; k >= 0; k = d->n[k].next)
        if (d->n[k].nl > 2 && !memcmp(d->n[k].name, "nv", 2)) return k;
    return -1;
}

/* A placeholder's type ("obj" when absent) and idx (0). 0 if none. */
static int pp_ph(const xdom *d, int sh, char *type, size_t cap, long long *idx, ux_buf *v)
{
    int ph = xd_path(d, pp_nv(d, sh), "nvPr/ph");
    if (ph < 0) return 0;
    if (xd_attr(d, ph, "type", v) && v->p) snprintf(type, cap, "%s", v->p);
    else snprintf(type, cap, "obj");
    if (!xd_long(d, ph, "idx", v, idx)) *idx = 0;
    return 1;
}

static int pp_is_shape(const xdom *d, int k)
{
    return xd_is(d, k, "sp") || xd_is(d, k, "grpSp") || xd_is(d, k, "graphicFrame") || xd_is(d, k, "cxnSp") ||
           xd_is(d, k, "pic") || xd_is(d, k, "contentPart");
}

/* the placeholder of a layout with this idx, or of a master with this type */
static int pp_find_ph(const xdom *d, const char *type, long long idx, ux_buf *v)
{
    int tree, k;
    char t[32];
    long long i;
    if (d->count < 2) return -1;
    tree = xd_path(d, 1, "cSld/spTree");
    for (k = xd_child(d, tree, NULL); k >= 0; k = d->n[k].next) {
        if (!pp_is_shape(d, k) || !pp_ph(d, k, t, sizeof t, &i, v)) continue;
        if (type ? !strcmp(t, type) : i == idx) return k;
    }
    return -1;
}

/* the master placeholder type a layout placeholder inherits from */
static const char *pp_base_type(const char *t)
{
    static const char *const map[][2] = {
        {"body", "body"}, {"chart", "body"}, {"clipArt", "body"}, {"ctrTitle", "title"}, {"dgm", "body"},
        {"dt", "dt"}, {"ftr", "ftr"}, {"media", "body"}, {"obj", "body"}, {"pic", "body"},
        {"sldNum", "sldNum"}, {"subTitle", "body"}, {"tbl", "body"}, {"title", "title"}};
    size_t i;
    for (i = 0; i < sizeof map / sizeof map[0]; i++)
        if (!strcmp(t, map[i][0])) return map[i][1];
    return NULL;
}

typedef struct {
    int       has[4];
    long long v[4]; /* x, y, cx, cy */
} pp_xf;

static void pp_own_xf(const xdom *d, int sh, pp_xf *f, ux_buf *v)
{
    int xf, off, ext;
    memset(f, 0, sizeof *f);
    if (xd_is(d, sh, "graphicFrame")) xf = xd_child(d, sh, "xfrm");
    else if (xd_is(d, sh, "grpSp")) xf = xd_path(d, sh, "grpSpPr/xfrm");
    else xf = xd_path(d, sh, "spPr/xfrm");
    if (xf < 0) return;
    off = xd_child(d, xf, "off");
    ext = xd_child(d, xf, "ext");
    if (off >= 0) {
        f->has[0] = xd_long(d, off, "x", v, &f->v[0]);
        f->has[1] = xd_long(d, off, "y", v, &f->v[1]);
    }
    if (ext >= 0) {
        f->has[2] = xd_long(d, ext, "cx", v, &f->v[2]);
        f->has[3] = xd_long(d, ext, "cy", v, &f->v[3]);
    }
}

/* the layout and master parts of the current slide */
static const pp_part *pp_layout(pp_ctx *c) { return c->layout >= 0 ? &c->parts[c->layout] : NULL; }
static const pp_part *pp_master(pp_ctx *c)
{
    const pp_part *l = pp_layout(c);
    return l && l->master >= 0 ? &c->parts[l->master] : NULL;
}

/* A shape's position: its own, then (for a placeholder outside a group)
 * the layout placeholder's with its idx, then the master's. */
static void pp_pos(pp_ctx *c, int sh, int in_group, pp_xf *f)
{
    char type[32];
    long long idx;
    const pp_part *l = pp_layout(c), *m = pp_master(c);
    int k, j;
    pp_own_xf(c->d, sh, f, &c->v);
    if (in_group || (f->has[0] && f->has[1] && f->has[2] && f->has[3])) return;
    if (!pp_ph(c->d, sh, type, sizeof type, &idx, &c->v) || !l) return;
    if ((k = pp_find_ph(&l->dom, NULL, idx, &c->v)) < 0) return;
    {
        pp_xf g, h;
        const char *bt;
        char lt[32];
        long long li;
        pp_own_xf(&l->dom, k, &g, &c->v);
        if (!(g.has[0] && g.has[1] && g.has[2] && g.has[3]) && m && pp_ph(&l->dom, k, lt, sizeof lt, &li, &c->v) &&
            (bt = pp_base_type(lt)) != NULL && (k = pp_find_ph(&m->dom, bt, 0, &c->v)) >= 0) {
            pp_own_xf(&m->dom, k, &h, &c->v);
            for (j = 0; j < 4; j++)
                if (!g.has[j] && h.has[j]) { g.has[j] = 1; g.v[j] = h.v[j]; }
        }
        for (j = 0; j < 4; j++)
            if (!f->has[j] && g.has[j]) { f->has[j] = 1; f->v[j] = g.v[j]; }
    }
}

/* the parent of a shape past mc:AlternateContent and mc:Choice */
static int pp_parent(const xdom *d, int k)
{
    k = d->n[k].parent;
    while (k > 0 && (xd_is(d, k, "Choice") || xd_is(d, k, "AlternateContent"))) k = d->n[k].parent;
    return k;
}

static void pp_prov(pp_ctx *c, int sh, int in_group, ux_block *b)
{
    pp_xf f;
    double l, t, r, bt;
    pp_pos(c, sh, in_group, &f);
    if (f.has[0] && f.has[1] && f.has[2] && f.has[3]) {
        int p;
        l = (double)f.v[0];
        t = (double)f.v[1];
        r = (double)f.v[0] + (double)f.v[2];
        bt = (double)f.v[1] + (double)f.v[3];
        /* docling maps a box in a group's child space onto the slide */
        for (p = pp_parent(c->d, sh); p > 0 && xd_is(c->d, p, "grpSp"); p = pp_parent(c->d, p)) {
            int xf = xd_path(c->d, p, "grpSpPr/xfrm"), o, e, co, ce;
            long long ox, oy, ex, ey, cx, cy, ccx, ccy;
            double sx, sy, nl, nr, nt, nb;
            if (xf < 0) continue;
            o = xd_child(c->d, xf, "off");
            e = xd_child(c->d, xf, "ext");
            co = xd_child(c->d, xf, "chOff");
            ce = xd_child(c->d, xf, "chExt");
            if (o < 0 || e < 0 || co < 0 || ce < 0) continue;
            if (!xd_long(c->d, o, "x", &c->v, &ox) || !xd_long(c->d, o, "y", &c->v, &oy) ||
                !xd_long(c->d, e, "cx", &c->v, &ex) || !xd_long(c->d, e, "cy", &c->v, &ey) ||
                !xd_long(c->d, co, "x", &c->v, &cx) || !xd_long(c->d, co, "y", &c->v, &cy) ||
                !xd_long(c->d, ce, "cx", &c->v, &ccx) || !xd_long(c->d, ce, "cy", &c->v, &ccy))
                continue;
            sx = ccx ? (double)ex / (double)ccx : 1.0;
            sy = ccy ? (double)ey / (double)ccy : 1.0;
            nl = (double)ox + (l - (double)cx) * sx;
            nr = (double)ox + (r - (double)cx) * sx;
            nt = (double)oy + (t - (double)cy) * sy;
            nb = (double)oy + (bt - (double)cy) * sy;
            l = nl; r = nr; t = nt; bt = nb;
            if (xd_attr(c->d, xf, "flipH", &c->v) && c->v.p && (!strcmp(c->v.p, "1") || !strcmp(c->v.p, "true"))) {
                nl = 2.0 * (double)ox + (double)ex - r;
                nr = 2.0 * (double)ox + (double)ex - l;
                l = nl; r = nr;
            }
            if (xd_attr(c->d, xf, "flipV", &c->v) && c->v.p && (!strcmp(c->v.p, "1") || !strcmp(c->v.p, "true"))) {
                nt = 2.0 * (double)oy + (double)ey - bt;
                nb = 2.0 * (double)oy + (double)ey - t;
                t = nt; bt = nb;
            }
        }
    } else {
        l = t = 0;
        r = c->sw;
        bt = c->sh;
    }
    b->prov.page = c->page;
    b->prov.has_bbox = 1;
    b->prov.topleft = 2;
    b->prov.l = l;
    b->prov.t = t;
    b->prov.r = r;
    b->prov.b = bt;
}

/* the shapes of a slide's spTree or a group, in docling's reading order */
typedef struct {
    int       node;
    long long top, left;
    size_t    idx;
} pp_ent;

static int pp_ent_top(const void *a, const void *b)
{
    const pp_ent *x = (const pp_ent *)a, *y = (const pp_ent *)b;
    if (x->top != y->top) return x->top < y->top ? -1 : 1;
    return x->idx < y->idx ? -1 : x->idx > y->idx;
}

static int pp_ent_left(const void *a, const void *b)
{
    const pp_ent *x = (const pp_ent *)a, *y = (const pp_ent *)b;
    if (x->left != y->left) return x->left < y->left ? -1 : 1;
    return x->idx < y->idx ? -1 : x->idx > y->idx;
}

/* the graphic frame of an Office 2016 chart in mc:AlternateContent, -1 */
static int pp_chartex_frame(pp_ctx *c, int ac)
{
    int ch, fr;
    for (ch = xd_child(c->d, ac, "Choice"); ch >= 0; ch = xd_next(c->d, ch, "Choice"))
        for (fr = xd_child(c->d, ch, "graphicFrame"); fr >= 0; fr = xd_next(c->d, fr, "graphicFrame")) {
            int gd = xd_path(c->d, fr, "graphic/graphicData");
            if (gd >= 0 && xd_attr(c->d, gd, "uri", &c->v) && c->v.p && strstr(c->v.p, "chartex") &&
                xd_child(c->d, gd, "chart") >= 0)
                return fr;
        }
    return -1;
}

static size_t pp_order(pp_ctx *c, int container, int in_group, pp_ent **out)
{
    size_t n = 0, cap = 0, i, start;
    pp_ent *e = NULL;
    int k;
    for (k = xd_child(c->d, container, NULL); k >= 0; k = c->d->n[k].next) {
        int node = -1;
        if (pp_is_shape(c->d, k)) node = k;
        else if (xd_is(c->d, k, "AlternateContent")) node = pp_chartex_frame(c, k);
        if (node < 0) continue;
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 16;
            pp_ent *ne = (pp_ent *)realloc(e, nc * sizeof *ne);
            if (!ne) break;
            e = ne;
            cap = nc;
        }
        e[n].node = node;
        e[n].idx = n;
        e[n].top = e[n].left = LLONG_MAX;
        if (!xd_is(c->d, node, "contentPart")) {
            pp_xf f;
            pp_pos(c, node, in_group, &f);
            if (f.has[1]) e[n].top = f.v[1];
            if (f.has[0]) e[n].left = f.v[0];
        }
        n++;
    }
    if (!n) { free(e); *out = NULL; return 0; }
    qsort(e, n, sizeof *e, pp_ent_top);
    /* rows: each top within the tolerance of the one before */
    for (start = 0, i = 1; i <= n; i++) {
        /* sorted, so the difference is >= 0 and exact in unsigned arithmetic */
        if (i < n && (unsigned long long)e[i].top - (unsigned long long)e[i - 1].top <= PP_ROW_TOL) continue;
        qsort(e + start, i - start, sizeof *e, pp_ent_left);
        start = i;
    }
    *out = e;
    return n;
}

/* The text of a paragraph as docling reads it: runs and fields, a space
 * for a line break, one branch of mc:AlternateContent; equations (which
 * docling writes as LaTeX formulas) are left out and counted in *math. */
static void pp_frag(pp_ctx *c, int el, ux_buf *out, int *math, int depth)
{
    const xdom *d = c->d;
    int k;
    if (depth > 32) return;
    for (k = xd_child(d, el, NULL); k >= 0; k = d->n[k].next) {
        if (xd_is(d, k, "AlternateContent")) {
            int br = xd_child(d, k, "Fallback"), ch;
            for (ch = xd_child(d, k, "Choice"); ch >= 0; ch = xd_next(d, ch, "Choice")) {
                /* a choice that needs only math or a14 */
                const char *s;
                int ok = 0, all = 1;
                if (!xd_attr(d, ch, "Requires", &c->t) || !c->t.p) continue;
                for (s = c->t.p; *s;) {
                    size_t l;
                    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
                    if (!*s) break;
                    l = strcspn(s, " \t\r\n");
                    ok = 1;
                    if (!((l == 1 && *s == 'm') || (l == 3 && !memcmp(s, "a14", 3)))) all = 0;
                    s += l;
                }
                if (ok && all) { br = ch; break; }
            }
            if (br >= 0) pp_frag(c, br, out, math, depth + 1);
        } else if (xd_is(d, k, "m") || xd_is(d, k, "oMathPara")) {
            pp_frag(c, k, out, math, depth + 1);
        } else if (xd_is(d, k, "oMath")) {
            (*math)++;
        } else if (xd_is(d, k, "br")) {
            ux_buf_putc(out, ' ');
        } else if (xd_is(d, k, "r") || xd_is(d, k, "fld")) {
            size_t n;
            const char *s = xd_text(d, xd_child(d, k, "t"), &n);
            ux_buf_put(out, s, n);
        }
    }
}

/* python-pptx's text of a text frame: paragraphs joined by "\n", a line
 * break is "\v" */
static void pp_frame_text(const xdom *d, int txb, ux_buf *out)
{
    int p, k, first = 1;
    for (p = xd_child(d, txb, "p"); p >= 0; p = xd_next(d, p, "p")) {
        if (!first) ux_buf_putc(out, '\n');
        first = 0;
        for (k = xd_child(d, p, NULL); k >= 0; k = d->n[k].next) {
            size_t n;
            const char *s;
            if (xd_is(d, k, "br")) ux_buf_putc(out, '\v');
            else if (xd_is(d, k, "r") || xd_is(d, k, "fld")) {
                s = xd_text(d, xd_child(d, k, "t"), &n);
                ux_buf_put(out, s, n);
            }
        }
    }
}

/* bullet information of a:pPr or a:lvlNpPr */
enum { PP_BU_NONE = 1, PP_BU_CHAR, PP_BU_AUTO, PP_BU_BLIP };
typedef struct {
    int  is_list; /* -1 unknown, 0, 1 */
    int  kind;
    char scheme[40];
} pp_bu;

static void pp_bu_of(const xdom *d, int ppr, pp_bu *b, ux_buf *v)
{
    int k;
    b->is_list = -1;
    b->kind = 0;
    b->scheme[0] = '\0';
    if (ppr < 0) return;
    if (xd_child(d, ppr, "buNone") >= 0) { b->is_list = 0; b->kind = PP_BU_NONE; return; }
    if (xd_child(d, ppr, "buChar") >= 0) { b->is_list = 1; b->kind = PP_BU_CHAR; return; }
    if ((k = xd_child(d, ppr, "buAutoNum")) >= 0) {
        b->is_list = 1;
        b->kind = PP_BU_AUTO;
        if (xd_attr(d, k, "type", v) && v->p) snprintf(b->scheme, sizeof b->scheme, "%s", v->p);
        return;
    }
    if (xd_child(d, ppr, "buBlip") >= 0) { b->is_list = 1; b->kind = PP_BU_BLIP; }
}

static int pp_lvl_ppr(const xdom *d, int lst, long long lvl, int desc)
{
    char tag[32];
    if (lst < 0 || lvl + 1 < 0 || lvl > 1000) return -1;
    snprintf(tag, sizeof tag, "lvl%lldpPr", lvl + 1);
    return desc ? xd_desc(d, lst, tag) : xd_child(d, lst, tag);
}

/* docling's _get_effective_list_marker */
static void pp_list_marker(pp_ctx *c, int sh, int para, long long lvl, pp_bu *b)
{
    char type[32];
    long long idx;
    const pp_part *l = pp_layout(c), *m = pp_master(c);
    int k;
    pp_bu_of(c->d, xd_child(c->d, para, "pPr"), b, &c->v);
    if (b->is_list >= 0) return;
    pp_bu_of(c->d, pp_lvl_ppr(c->d, xd_child(c->d, xd_desc(c->d, sh, "txBody"), "lstStyle"), lvl, 0), b, &c->v);
    if (b->is_list >= 0) return;
    if (!pp_ph(c->d, sh, type, sizeof type, &idx, &c->v) || !l || (k = pp_find_ph(&l->dom, NULL, idx, &c->v)) < 0)
        return;
    pp_bu_of(&l->dom, pp_lvl_ppr(&l->dom, xd_child(&l->dom, xd_desc(&l->dom, k, "txBody"), "lstStyle"), lvl, 0), b, &c->v);
    if (b->is_list >= 0) return;
    if (m) {
        int ts = xd_desc(&m->dom, 0, "txStyles"), st;
        const char *which = (!strcmp(type, "body") || !strcmp(type, "obj")) ? "bodyStyle"
                          : !strcmp(type, "title") ? "titleStyle" : "otherStyle";
        st = xd_child(&m->dom, ts, which);
        pp_bu_of(&m->dom, pp_lvl_ppr(&m->dom, st, lvl, 1), b, &c->v);
        if (b->kind == PP_BU_CHAR || b->kind == PP_BU_AUTO || b->kind == PP_BU_BLIP) b->is_list = 1;
    }
}

/* docling's _auto_number_marker */
static void pp_auto_marker(char *out, size_t cap, long n, const char *scheme)
{
    static const char *const counters[] = {"alphaLc", "alphaUc", "romanLc", "romanUc"};
    static const char *const puncts[][3] = {{"ParenBoth", "(", ")"}, {"ParenR", "", ")"}, {"Period", "", "."}};
    size_t i, j;
    for (i = 0; i < 4; i++) {
        size_t cl = strlen(counters[i]);
        if (strncmp(scheme, counters[i], cl)) continue;
        for (j = 0; j < 3; j++)
            if (!strcmp(scheme + cl, puncts[j][0])) {
                char num[160];
                size_t k = 0;
                if (n <= 0) snprintf(num, sizeof num, "%ld", n);
                else if (i < 2) { /* a..z, aa..zz, ... */
                    long rep = (n - 1) / 26 + 1;
                    char ch = (char)((i ? 'A' : 'a') + (n - 1) % 26);
                    for (k = 0; k < (size_t)rep && k + 1 < sizeof num; k++) num[k] = ch;
                    num[k] = '\0';
                } else {
                    static const struct { long v; const char *s; } rn[] = {
                        {1000, "M"}, {900, "CM"}, {500, "D"}, {400, "CD"}, {100, "C"}, {90, "XC"}, {50, "L"},
                        {40, "XL"}, {10, "X"}, {9, "IX"}, {5, "V"}, {4, "IV"}, {1, "I"}};
                    long r = n;
                    size_t q;
                    num[0] = '\0';
                    for (q = 0; q < sizeof rn / sizeof rn[0]; q++)
                        while (r >= rn[q].v && k + 3 < sizeof num) {
                            size_t sl = strlen(rn[q].s);
                            memcpy(num + k, rn[q].s, sl);
                            k += sl;
                            num[k] = '\0';
                            r -= rn[q].v;
                        }
                    if (i == 2)
                        for (q = 0; num[q]; q++) num[q] = (char)tolower((unsigned char)num[q]);
                }
                snprintf(out, cap, "%s%s%s", puncts[j][1], num, puncts[j][2]);
                return;
            }
    }
    snprintf(out, cap, "%ld.", n);
}

/* a link on the whole shape (p:cNvPr/a:hlinkClick) to a URL or a file */
static int pp_shape_link(pp_ctx *c, int sh, ux_buf *href)
{
    int h = xd_path(c->d, pp_nv(c->d, sh), "cNvPr/hlinkClick");
    const ox_rel *r;
    if (h < 0) return 0;
    if (xd_attr(c->d, h, "action", &c->v) && c->v.p) {
        const char *a = strstr(c->v.p, "://");
        size_t l;
        if (!a) return 0;
        a += 3;
        l = strcspn(a, "?");
        if (!(l == 9 && !memcmp(a, "hlinkfile", 9))) return 0;
    }
    if (!xd_pattr(c->d, h, "id", &c->v) || !c->v.p || !(r = rel_by_id(c->rels, c->nr, c->v.p))) return 0;
    if (!r->target || !*r->target) return 0;
    ux_buf_reset(href);
    ux_url_normalize(href, r->target, strlen(r->target));
    return href->n > 0;
}

static ux_block *pp_add(pp_ctx *c, ux_kind kind, int level, const char *s, size_t n, const ux_buf *href)
{
    ux_block *b = ux_doc_add_text(c->p->doc, kind, level, s ? s : "", n);
    if (b && href && href->n && n) {
        ux_span *sp = (ux_span *)ux_arena_alloc(&c->p->doc->arena, sizeof *sp);
        if (sp) {
            memset(sp, 0, sizeof *sp);
            sp->len = n;
            sp->href = ux_doc_str(c->p->doc, href->p, href->n);
            b->spans = sp;
            b->n_spans = 1;
        }
    }
    return b;
}

static int pp_text_shape(pp_ctx *c, int sh, int in_group)
{
    const xdom *d = c->d;
    ux_doc *doc = c->p->doc;
    int txb = xd_child(d, sh, "txBody"), para, is_ph, math = 0, layer = UX_LAYER_BODY, title = 0, any = 0;
    char type[32];
    long long idx;
    ux_buf text, href;
    ux_block proto;
    struct { long long level; unsigned id; long counter; } ol[PP_MAX_OPEN];
    int nol = 0, rc = 0;
    if (txb < 0) return 0;
    ux_buf_init(&text);
    ux_buf_init(&href);
    /* a shape without visible text adds nothing */
    for (para = xd_child(d, txb, "p"); para >= 0 && !any; para = xd_next(d, para, "p")) {
        ux_buf_reset(&text);
        pp_frag(c, para, &text, &math, 0);
        any = math || !pp_blank(text.p ? text.p : "", text.n);
    }
    if (!any) goto done;
    is_ph = pp_ph(d, sh, type, sizeof type, &idx, &c->v);
    if (is_ph && (!strcmp(type, "ftr") || !strcmp(type, "dt") || !strcmp(type, "sldNum"))) layer = UX_LAYER_FURNITURE;
    if (is_ph && (!strcmp(type, "title") || !strcmp(type, "ctrTitle"))) title = 1;
    pp_shape_link(c, sh, &href);
    memset(&proto, 0, sizeof proto);
    pp_prov(c, sh, in_group, &proto);
    for (para = xd_child(d, txb, "p"); para >= 0; para = xd_next(d, para, "p")) {
        long long lvl = 0;
        int ppr = xd_child(d, para, "pPr");
        pp_bu bu;
        ux_block *b;
        int list, numbered;
        if (ppr >= 0 && !xd_long(d, ppr, "lvl", &c->v, &lvl)) lvl = 0;
        pp_list_marker(c, sh, para, lvl, &bu);
        list = bu.is_list == 1 || bu.kind == PP_BU_CHAR || bu.kind == PP_BU_AUTO || bu.kind == PP_BU_BLIP;
        if (!list && bu.is_list != 0 && lvl > 0) { list = 1; bu.kind = 0; }
        numbered = list && bu.kind == PP_BU_AUTO;
        ux_buf_reset(&text);
        math = 0;
        pp_frag(c, para, &text, &math, 0);
        if (list) {
            char marker[200] = "";
            while (nol > 1 && ol[nol - 1].level > lvl) nol--;
            if (!nol || (lvl > ol[nol - 1].level && nol < PP_MAX_OPEN)) {
                ol[nol].level = lvl;
                ol[nol].id = ux_doc_new_list(doc);
                ol[nol].counter = 0;
                nol++;
            }
            if (numbered) {
                if (ol[nol - 1].counter == 0) {
                    long long st = 1;
                    int ba = xd_child(d, ppr, "buAutoNum");
                    if (ba < 0 || !xd_long(d, ba, "startAt", &c->v, &st) || st < 1 || st > 32767) st = 1;
                    ol[nol - 1].counter = (long)st - 1;
                }
                if (ol[nol - 1].counter < 0x7fffffffL) ol[nol - 1].counter++;
                pp_auto_marker(marker, sizeof marker, ol[nol - 1].counter, bu.scheme);
            }
            if (!(b = pp_add(c, UX_LIST_ITEM, nol - 1, text.p, text.n, &href))) { rc = UX_E_NOMEM; break; }
            b->list_id = ol[nol - 1].id;
            b->ordered = numbered;
            b->marker = ux_doc_str(doc, marker, strlen(marker));
            if (!b->marker.p) { rc = UX_E_NOMEM; break; }
        } else {
            nol = 0;
            if (!(b = pp_add(c, title ? UX_HEADING : UX_PARAGRAPH, 1, text.p, text.n, &href))) {
                rc = UX_E_NOMEM;
                break;
            }
        }
        b->prov = proto.prov;
        b->layer = layer;
    }
done:
    ux_buf_free(&text);
    ux_buf_free(&href);
    return rc;
}

static int pp_icase(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 1;
    return *a != *b;
}

/* python-pptx reads a part as an image when its content type is image/... */
static int pp_image_type(pp_ctx *c, const char *path)
{
    const xdom *d;
    int k, root, def = -1;
    const char *ext = strrchr(path, '.');
    if (c->types < 0) return 1;
    d = &c->parts[c->types].dom;
    root = d->count > 1 ? 1 : -1;
    for (k = xd_child(d, root, NULL); k >= 0; k = d->n[k].next) {
        if (xd_is(d, k, "Override") && xd_attr(d, k, "PartName", &c->v) && c->v.p && c->v.p[0] == '/' &&
            !pp_icase(c->v.p + 1, path))
            break;
        if (def < 0 && ext && xd_is(d, k, "Default") && xd_attr(d, k, "Extension", &c->v) && c->v.p &&
            !pp_icase(c->v.p, ext + 1))
            def = k;
    }
    if (k < 0) k = def;
    return k >= 0 && xd_attr(d, k, "ContentType", &c->v) && c->v.p && !strncmp(c->v.p, "image/", 6);
}

/* a picture from a blip: kept when its part is an image (raster or metafile) */
static int pp_picture(pp_ctx *c, int sh, int in_group, const char *rid)
{
    const ox_rel *r = rel_by_id(c->rels, c->nr, rid);
    ux_block *b;
    if (!r || r->external || !xl_image_kind(c->p, r->target) || !pp_image_type(c, r->target)) {
        ux_doc_warn(c->p->doc, UX_E_FMT, c->page, "pptx: slide %zu: skipping a malformed picture", c->page);
        return 0;
    }
    if (!(b = ux_doc_new_block(c->p->doc, UX_PICTURE))) return UX_E_NOMEM;
    pp_prov(c, sh, in_group, b);
    ux_doc_push(c->p->doc, b);
    return 0;
}

static int pp_table(pp_ctx *c, int sh, int in_group, int tbl)
{
    const xdom *d = c->d;
    ux_doc *doc = c->p->doc;
    size_t rows = 0, cols = 0, r, k, filled = 0, n_m = 0, cap_m = 0;
    ux_range *m = NULL;
    int tr, tc;
    ux_block *b;
    ux_buf cell;
    for (tr = xd_child(d, tbl, "tr"); tr >= 0; tr = xd_next(d, tr, "tr")) {
        size_t n = 0;
        for (tc = xd_child(d, tr, "tc"); tc >= 0; tc = xd_next(d, tc, "tc")) n++;
        if (n > cols) cols = n;
        rows++;
    }
    if (!rows || !cols) return 0;
    if (!(b = ux_doc_new_block(doc, UX_TABLE))) return UX_E_NOMEM;
    if (!ux_doc_table_alloc(b, doc, rows, cols)) return UX_E_NOMEM;
    ux_buf_init(&cell);
    for (r = 0, tr = xd_child(d, tbl, "tr"); tr >= 0; tr = xd_next(d, tr, "tr"), r++) {
        for (k = 0, tc = xd_child(d, tr, "tc"); tc >= 0; tc = xd_next(d, tc, "tc"), k++) {
            const char *s;
            size_t n, rs = 1, cs = 1, i, j;
            long long v;
            ux_str str;
            ux_buf_reset(&cell);
            pp_frame_text(d, xd_child(d, tc, "txBody"), &cell);
            s = cell.p ? cell.p : "";
            n = cell.n;
            pp_strip(&s, &n);
            if (!n) continue;
            if (xd_long(d, tc, "rowSpan", &c->v, &v) && v > 1) rs = (size_t)(v < (long long)(rows - r) ? v : (long long)(rows - r));
            if (xd_long(d, tc, "gridSpan", &c->v, &v) && v > 1) cs = (size_t)(v < (long long)(cols - k) ? v : (long long)(cols - k));
            if (rs > 65534) rs = 65534;
            if (cs > 1000) cs = 1000;
            str = ux_doc_str(doc, s, n);
            if (!str.p) { ux_buf_free(&cell); return UX_E_NOMEM; }
            for (i = r; i < r + rs; i++)
                for (j = k; j < k + cs; j++) b->cells[i * cols + j] = str;
            if (rs > 1 || cs > 1) {
                if (n_m == cap_m) {
                    size_t nc = cap_m ? cap_m * 2 : 8;
                    ux_range *nm = (ux_range *)realloc(m, nc * sizeof *nm);
                    if (!nm) { free(m); ux_buf_free(&cell); return UX_E_NOMEM; }
                    m = nm;
                    cap_m = nc;
                }
                m[n_m].r0 = r;
                m[n_m].c0 = k;
                m[n_m].r1 = r + rs - 1;
                m[n_m].c1 = k + cs - 1;
                n_m++;
            }
            filled++;
        }
    }
    ux_buf_free(&cell);
    if (n_m && filled) {
        b->merges = (ux_range *)ux_arena_alloc(&doc->arena, n_m * sizeof *m);
        if (!b->merges) { free(m); return UX_E_NOMEM; }
        memcpy(b->merges, m, n_m * sizeof *m);
        b->n_merges = n_m;
    }
    free(m);
    if (!filled) return 0; /* docling leaves out a table without text */
    b->header_rows = 1;
    b->sparse = 1;
    pp_prov(c, sh, in_group, b);
    ux_doc_push(doc, b);
    return 0;
}

static int pp_chart(pp_ctx *c, int sh, int in_group, int chart, int ex)
{
    const ox_rel *r;
    ux_block *b;
    ux_buf x;
    int rc;
    if (!xd_pattr(c->d, chart, "id", &c->v) || !c->v.p || !(r = rel_by_id(c->rels, c->nr, c->v.p)) || r->external ||
        !ux_zip_find(&c->p->zip, r->target)) {
        if (!ex) {
            ux_doc_warn(c->p->doc, UX_E_FMT, c->page, "pptx: slide %zu: skipping a malformed chart", c->page);
            return 0;
        }
        r = NULL;
    }
    if (!(b = ux_doc_new_block(c->p->doc, UX_PICTURE))) return UX_E_NOMEM;
    b->level = 1; /* the title is a caption before it */
    b->cls = "other_chart";
    ux_buf_init(&x);
    if (r && !read_part(c->p, r->target, &x) && (rc = ux_chart_read(c->p->doc, x.p ? x.p : "", x.n, b)) != 0) {
        ux_buf_free(&x);
        return rc;
    }
    ux_buf_free(&x);
    pp_prov(c, sh, in_group, b);
    ux_doc_push(c->p->doc, b);
    return 0;
}

static int pp_shape(pp_ctx *c, int sh, int in_group, int depth)
{
    const xdom *d = c->d;
    ux_block *mark = c->p->doc->tail, *bl;
    int rc = 0, nv = pp_nv(d, sh), hidden = 0, k;
    if (depth > 64) return 0;
    if (nv >= 0 && (k = xd_child(d, nv, "cNvPr")) >= 0 && xd_attr(d, k, "hidden", &c->v) && c->v.p)
        hidden = !strcmp(c->v.p, "1") || !strcmp(c->v.p, "true");
    if (xd_is(d, sh, "grpSp")) {
        pp_ent *e;
        size_t n = pp_order(c, sh, 1, &e), i;
        for (i = 0; i < n && !rc; i++) rc = pp_shape(c, e[i].node, 1, depth + 1);
        free(e);
    } else if (xd_is(d, sh, "graphicFrame")) {
        int gd = xd_path(d, sh, "graphic/graphicData"), t;
        if ((t = xd_child(d, gd, "tbl")) >= 0) rc = pp_table(c, sh, in_group, t);
        else if ((t = xd_child(d, gd, "chart")) >= 0) {
            int ex = xd_attr(d, gd, "uri", &c->v) && c->v.p && strstr(c->v.p, "chartex");
            rc = pp_chart(c, sh, in_group, t, ex);
        }
    } else if (xd_is(d, sh, "pic")) {
        int blip = xd_path(d, sh, "blipFill/blip");
        if (blip >= 0 && xd_pattr(d, blip, "embed", &c->v) && c->v.p) {
            char rid[128];
            snprintf(rid, sizeof rid, "%s", c->v.p);
            rc = pp_picture(c, sh, in_group, rid);
        } else {
            ux_doc_warn(c->p->doc, UX_E_FMT, c->page, "pptx: slide %zu: skipping a malformed picture", c->page);
        }
    } else if (xd_is(d, sh, "sp")) {
        int blip = xd_path(d, sh, "spPr/blipFill/blip");
        if (blip >= 0) { /* a shape filled with a picture */
            if (xd_pattr(d, blip, "embed", &c->v) && c->v.p && *c->v.p) {
                char rid[128];
                snprintf(rid, sizeof rid, "%s", c->v.p);
                rc = pp_picture(c, sh, in_group, rid);
            } else {
                ux_doc_warn(c->p->doc, UX_E_FMT, c->page, "pptx: slide %zu: skipping a picture fill without an embedded image", c->page);
            }
        }
        if (!rc) rc = pp_text_shape(c, sh, in_group);
    }
    if (hidden) /* docling: the body items of a hidden shape are invisible */
        for (bl = mark ? mark->next : c->p->doc->head; bl; bl = bl->next)
            if (bl->layer == UX_LAYER_BODY) bl->layer = UX_LAYER_INVISIBLE;
    return rc;
}

/* the speaker notes: the text of the notes slide's body placeholder */
static int pp_notes(pp_ctx *c, const char *path)
{
    int pi = pp_load(c, path), tree, k, rc = 0;
    xdom *d;
    char type[32];
    long long idx;
    if (pi < 0) return 0;
    d = &c->parts[pi].dom;
    if (d->count < 2) return 0;
    tree = xd_path(d, 1, "cSld/spTree");
    for (k = xd_child(d, tree, NULL); k >= 0; k = d->n[k].next) {
        if (!pp_is_shape(d, k) || !pp_ph(d, k, type, sizeof type, &idx, &c->v) || strcmp(type, "body")) continue;
        {
            ux_buf text;
            const char *s;
            size_t n;
            ux_block *b;
            ux_buf_init(&text);
            pp_frame_text(d, xd_child(d, k, "txBody"), &text);
            s = text.p ? text.p : "";
            n = text.n;
            pp_strip(&s, &n);
            if (n) {
                if (!(b = ux_doc_add_text(c->p->doc, UX_PARAGRAPH, 0, s, n))) rc = UX_E_NOMEM;
                else {
                    b->layer = UX_LAYER_NOTES;
                    b->prov.page = c->page;
                    b->prov.has_bbox = 1;
                    b->prov.topleft = 2;
                }
            }
            ux_buf_free(&text);
        }
        break;
    }
    return rc;
}

/* A comment group (docling's comment_section) and its texts: the blocks
 * go to the notes layer, without provenance. */
static int pp_comment_group(ux_doc *d, const char *name)
{
    ux_block *b = ux_doc_add_text(d, UX_SECTION, UX_SECTION_COMMENT, name, strlen(name));
    if (!b) return UX_E_NOMEM;
    b->layer = UX_LAYER_NOTES;
    return 0;
}

static int pp_comment_text(ux_doc *d, const char *s, size_t n)
{
    ux_block *b = ux_doc_add_text(d, UX_PARAGRAPH, 0, s, n);
    if (!b) return UX_E_NOMEM;
    b->layer = UX_LAYER_NOTES;
    return 0;
}

/* the legacy comments of a slide (p:cmLst), as docling writes them */
static int pp_comments(pp_ctx *c, size_t slide_ind)
{
    static const char rel_type[] = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/comments";
    size_t i;
    int rc = 0;
    for (i = 0; i < c->nr && !rc; i++) {
        int pi, cm;
        const xdom *d;
        if (c->rels[i].external || strcmp(c->rels[i].type, rel_type) || (pi = pp_load(c, c->rels[i].target)) < 0) continue;
        d = &c->parts[pi].dom;
        for (cm = xd_child(d, d->count > 1 ? 1 : -1, "cm"); cm >= 0 && !rc; cm = xd_next(d, cm, "cm")) {
            ux_buf text, name;
            const char *t;
            size_t tn;
            char gname[96];
            ux_buf_init(&text);
            ux_buf_init(&name);
            t = xd_text(d, xd_child(d, cm, "text"), &tn);
            pp_strip(&t, &tn);
            if (tn) {
                int au = -1;
                const xdom *ad = c->authors >= 0 ? &c->parts[c->authors].dom : NULL;
                if (ad && xd_attr(d, cm, "authorId", &c->t) && c->t.p)
                    for (au = xd_child(ad, ad->count > 1 ? 1 : -1, "cmAuthor"); au >= 0; au = xd_next(ad, au, "cmAuthor"))
                        if (xd_attr(ad, au, "id", &c->v) && c->v.p && !strcmp(c->v.p, c->t.p)) break;
                if (au >= 0 && xd_attr(ad, au, "name", &c->v) && c->v.n) {
                    ux_buf_puts(&name, "author: ");
                    ux_buf_put(&name, c->v.p, c->v.n);
                    if (xd_attr(ad, au, "initials", &c->v) && c->v.n) {
                        ux_buf_puts(&name, " (");
                        ux_buf_put(&name, c->v.p, c->v.n);
                        ux_buf_putc(&name, ')');
                    }
                }
                if (xd_attr(d, cm, "dt", &c->v) && c->v.n) {
                    if (name.n) ux_buf_puts(&name, ", ");
                    ux_buf_puts(&name, "time: ");
                    ux_buf_put(&name, c->v.p, c->v.n);
                }
                if (name.n) {
                    ux_buf_putc(&text, '[');
                    ux_buf_put(&text, name.p, name.n);
                    ux_buf_puts(&text, "]: ");
                }
                ux_buf_put(&text, t, tn);
                if (xd_attr(d, cm, "idx", &c->v) && c->v.p)
                    snprintf(gname, sizeof gname, "comment-slide%zu-%.48s", slide_ind + 1, c->v.p);
                else
                    snprintf(gname, sizeof gname, "comment-slide%zu-%zu", slide_ind + 1, slide_ind);
                rc = pp_comment_group(c->p->doc, gname);
                if (!rc) rc = pp_comment_text(c->p->doc, text.p, text.n);
                if (!rc && (text.oom || name.oom)) rc = UX_E_NOMEM;
            }
            ux_buf_free(&text);
            ux_buf_free(&name);
        }
    }
    return rc;
}

static int pp_slide(pp_ctx *c, const char *path, size_t slide_ind)
{
    ox_pkg *p = c->p;
    ux_doc *d = p->doc;
    ux_buf raw;
    xdom dom;
    char name[32];
    ux_block *sec, *bl;
    const ox_rel *r;
    pp_ent *e;
    size_t n, i;
    int rc = 0, tree, hidden = 0;
    ux_buf_init(&raw);
    if ((rc = read_part(p, path, &raw)) != 0) { ux_buf_free(&raw); return rc; }
    if ((rc = xd_parse(&dom, raw.p ? raw.p : "", raw.n, PP_MAX_NODES)) != 0) {
        xd_free(&dom);
        ux_buf_free(&raw);
        return rc;
    }
    c->d = &dom;
    c->nr = read_rels(p, path, &c->rels);
    c->layout = -1;
    if ((r = rel_by_type(c->rels, c->nr, "/slideLayout")) != NULL && !r->external) {
        c->layout = pp_load(c, r->target);
        if (c->layout >= 0 && c->parts[c->layout].master < 0) {
            ox_rel *lr;
            size_t ln = read_rels(p, r->target, &lr);
            const ox_rel *mr = rel_by_type(lr, ln, "/slideMaster");
            if (mr && !mr->external) {
                int mi = pp_load(c, mr->target);
                c->parts[c->layout].master = mi; /* the array may have moved */
            }
        }
    }
    snprintf(name, sizeof name, "slide-%zu", slide_ind);
    if (!(sec = ux_doc_add_text(d, UX_SECTION, UX_SECTION_SLIDE, name, strlen(name)))) rc = UX_E_NOMEM;
    if (dom.count > 1 && xd_attr(&dom, 1, "show", &c->v) && c->v.p) hidden = !strcmp(c->v.p, "0") || !strcmp(c->v.p, "false");
    tree = dom.count > 1 ? xd_path(&dom, 1, "cSld/spTree") : -1;
    if (!rc && tree >= 0) {
        n = pp_order(c, tree, 0, &e);
        for (i = 0; i < n && !rc; i++) rc = pp_shape(c, e[i].node, 0, 0);
        free(e);
    }
    if (!rc && (r = rel_by_type(c->rels, c->nr, "/notesSlide")) != NULL && !r->external) rc = pp_notes(c, r->target);
    if (!rc) rc = pp_comments(c, slide_ind);
    if (!rc && hidden) { /* docling: a hidden slide is invisible, its notes stay notes */
        sec->layer = UX_LAYER_INVISIBLE;
        for (bl = sec->next; bl; bl = bl->next)
            if (bl->layer == UX_LAYER_BODY || bl->layer == UX_LAYER_FURNITURE) bl->layer = UX_LAYER_INVISIBLE;
    }
    c->d = NULL;
    xd_free(&dom);
    ux_buf_free(&raw);
    return rc;
}

int ux_parse_pptx(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ox_pkg p;
    pp_ctx c;
    ox_rel *rels;
    size_t nr, slides = 0;
    const char *pres;
    ux_buf b, id;
    ux_xml x;
    int ev, rc;
    if ((rc = pkg_open(&p, data, len, o, doc, err)) != 0) return rc;
    memset(&c, 0, sizeof c);
    c.p = &p;
    ux_buf_init(&c.v);
    ux_buf_init(&c.t);
    c.types = pp_load(&c, "[Content_Types].xml");
    pres = main_part(&p, "ppt/presentation.xml");
    nr = read_rels(&p, pres, &rels);
    {
        const ox_rel *ar = rel_by_type(rels, nr, "/commentAuthors");
        c.authors = ar && !ar->external ? pp_load(&c, ar->target) : -1;
    }
    ux_buf_init(&b);
    ux_buf_init(&id);
    if ((rc = read_part(&p, pres, &b)) != 0) { pp_free_parts(&c); ux_zip_close(&p.zip); ux_buf_free(&b); return rc; }
    /* the slide size follows the slide list */
    ux_xml_init(&x, b.p, b.n, 64);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR)
        if (ev == UX_XML_START && ux_xml_is(&x, "sldSz")) {
            c.sw = (double)attr_long(&x, "cx", &id, 0);
            c.sh = (double)attr_long(&x, "cy", &id, 0);
            break;
        }
    ux_xml_free(&x);
    ux_xml_init(&x, b.p, b.n, 64);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR && !rc) {
        const ox_rel *sr;
        if (ev != UX_XML_START || !ux_xml_is(&x, "sldId")) continue;
        if (!ux_xml_pattr(&x, "id", &id)) continue;
        sr = rel_by_id(rels, nr, id.p);
        if (!sr || sr->external || !ux_zip_find(&p.zip, sr->target)) continue;
        if (slides) {
            ux_block *pb = ux_doc_new_block(doc, UX_PAGEBREAK);
            if (pb) ux_doc_push(doc, pb);
        }
        slides++;
        c.page = slides;
        rc = pp_slide(&c, sr->target, slides - 1);
        if (rc && rc != UX_E_NOMEM) {
            ux_doc_warn(doc, (ux_code)rc, slides, "pptx: slide %zu: %s", slides, err->detail);
            rc = 0;
        }
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&id);
    ux_buf_free(&c.v);
    ux_buf_free(&c.t);
    pp_free_parts(&c);
    ux_zip_close(&p.zip);
    /* docling: a page per slide, the size of the slide */
    if (!rc && slides) {
        doc->page_w = (double *)ux_arena_alloc(&doc->arena, slides * sizeof(double));
        doc->page_h = (double *)ux_arena_alloc(&doc->arena, slides * sizeof(double));
        if (doc->page_w && doc->page_h) {
            for (nr = 0; nr < slides; nr++) {
                doc->page_w[nr] = c.sw;
                doc->page_h[nr] = c.sh;
            }
            doc->n_pages = slides;
        } else {
            doc->page_w = doc->page_h = NULL;
        }
    }
    return rc;
}
