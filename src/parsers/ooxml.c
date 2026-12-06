/* ooxml.c - Office Open XML: docx, xlsx, pptx.
 *
 * Shared: ZIP package, relationship resolution, expansion budget.
 * docx: heading levels from styles (Title, Heading N, outlineLvl), lists from
 *       numbering (bullet vs numbered, ilvl depth), tables with gridSpan and
 *       vMerge, tabs and breaks, mc:AlternateContent read once (Choice).
 * xlsx: sheets in workbook order, shared strings with runs in document order
 *       and phonetic runs (rPh) skipped, real cell positions from "r", dates
 *       from number formats, merged cells.
 * pptx: slides in sldIdLst order, title placeholders as headings, bullets as
 *       list items with their level, tables.
 */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"
#include "office.h"
#include "extract/xml.h"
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

/* 0 = not a date, 1 = date, 2 = time, 3 = date and time */
static int fmt_kind_code(const char *code)
{
    int date = 0, time = 0;
    const char *s = code;
    if (!code) return 0;
    while (*s) {
        if (*s == '"') { s++; while (*s && *s != '"') s++; if (*s) s++; continue; }
        if (*s == '\\' || *s == '_' || *s == '*') { s++; if (*s) s++; continue; }
        if (*s == '[') {
            /* [h], [mm], [ss] are elapsed time; [Red], [$-409] etc. are not */
            if ((s[1] | 0x20) == 'h' || (s[1] | 0x20) == 's') time = 1;
            while (*s && *s != ']') s++;
            if (*s) s++;
            continue;
        }
        if (*s == ';') break; /* the first section decides */
        switch (*s | 0x20) {
        case 'y': case 'd': date = 1; break;
        case 'h': case 's': time = 1; break;
        case 'g': case 'e': break;
        default: break;
        }
        s++;
    }
    return (date ? 1 : 0) | (time ? 2 : 0);
}

int ux_xlsx_fmt_kind(int id, const char *code)
{
    if (code) return fmt_kind_code(code);
    if ((id >= 14 && id <= 17) || (id >= 27 && id <= 31) || (id >= 34 && id <= 36) || (id >= 50 && id <= 58)) return 1;
    if ((id >= 18 && id <= 21) || (id >= 32 && id <= 33) || (id >= 45 && id <= 47)) return 2;
    if (id == 22) return 3;
    return 0;
}

static int xl_fmt_kind(const xl_ctx *c, long xf)
{
    int id;
    size_t i;
    if (xf < 0 || (size_t)xf >= c->n_xf) return 0;
    id = c->xf_fmt[xf];
    for (i = 0; i < c->n_fmt; i++)
        if (c->fmt_ids[i] == id) return ux_xlsx_fmt_kind(id, c->fmt_codes[i]);
    return ux_xlsx_fmt_kind(id, NULL);
}

/* Excel serial date to text. kind: 1 date, 2 time, 3 both. */
void ux_excel_date(char *out, size_t cap, double serial, int kind, int date1904)
{
    long days;
    double frac;
    long secs;
    long z, era, doe, yoe, y, doy, mp, d, m;
    if (serial < 0 || serial > 2958465.0) { snprintf(out, cap, "%.15g", serial); return; }
    days = (long)floor(serial);
    frac = serial - (double)days;
    secs = (long)floor(frac * 86400.0 + 0.5);
    if (secs >= 86400) { secs -= 86400; days++; }
    if (date1904) days += 1462;
    else if (days < 60) days += 1; /* 1900 leap-year bug: serial 60 is 1900-02-29 */
    /* days since 1899-12-30 -> civil date (H. Hinnant's algorithm) */
    z = days - 25569 + 719468; /* 25569 = 1970-01-01 */
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    if (!date1904 && serial >= 60 && serial < 61) { y = 1900; m = 2; d = 29; }
    if (kind == 2 || (kind != 1 && serial < 1 && !date1904))
        snprintf(out, cap, "%02ld:%02ld:%02ld", secs / 3600, secs / 60 % 60, secs % 60);
    else if (kind == 1 || (secs == 0 && kind != 3))
        snprintf(out, cap, "%04ld-%02ld-%02ld", y, m, d);
    else
        snprintf(out, cap, "%04ld-%02ld-%02ld %02ld:%02ld:%02ld", y, m, d, secs / 3600, secs / 60 % 60, secs % 60);
}

/* Shortest round-trip-ish rendering: 15 significant digits like Excel. */
void ux_format_number(char *out, size_t cap, double v)
{
    if (v == floor(v) && fabs(v) < 1e15) snprintf(out, cap, "%.0f", v);
    else snprintf(out, cap, "%.15g", v);
    if (!strcmp(out, "-0")) snprintf(out, cap, "0");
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

typedef struct {
    size_t r0, c0, r1, c1;
} xl_merge;

/* Emit each connected region of non-empty cells (4-neighbourhood) as its
 * own table, in reading order, like docling's spreadsheet backend: a title
 * cell above a table, or two tables side by side, come out separately. */
typedef struct {
    size_t r0, c0, r1, c1;
} xl_box;

int ux_emit_regions(ux_doc *d, const ux_str *cells, size_t rows, size_t cols, size_t stride)
{
    unsigned char *seen;
    size_t *stack, r, c, k, nb = 0, capb = 16;
    xl_box *boxes;
    int changed;
    if (!rows || !cols) return 0;
    if (rows > ((size_t)-1) / cols) return UX_E_NOMEM;
    seen = (unsigned char *)calloc(rows * cols, 1);
    stack = (size_t *)malloc(rows * cols * sizeof(size_t));
    boxes = (xl_box *)malloc(capb * sizeof(xl_box));
    if (!seen || !stack || !boxes) { free(seen); free(stack); free(boxes); return UX_E_NOMEM; }
#define FILLED(rr, cc) (cells[(rr) * stride + (cc)].n != 0)
    for (r = 0; r < rows; r++)
        for (c = 0; c < cols; c++) {
            size_t sp = 0;
            xl_box b;
            if (seen[r * cols + c] || !FILLED(r, c)) continue;
            b.r0 = b.r1 = r;
            b.c0 = b.c1 = c;
            seen[r * cols + c] = 1;
            stack[sp++] = r * cols + c;
            while (sp) {
                size_t cur = stack[--sp], rr = cur / cols, cc = cur % cols;
                size_t nr[4], nc[4];
                int m = 0, q;
                if (rr < b.r0) b.r0 = rr;
                if (rr > b.r1) b.r1 = rr;
                if (cc < b.c0) b.c0 = cc;
                if (cc > b.c1) b.c1 = cc;
                if (rr > 0) { nr[m] = rr - 1; nc[m++] = cc; }
                if (rr + 1 < rows) { nr[m] = rr + 1; nc[m++] = cc; }
                if (cc > 0) { nr[m] = rr; nc[m++] = cc - 1; }
                if (cc + 1 < cols) { nr[m] = rr; nc[m++] = cc + 1; }
                for (q = 0; q < m; q++) {
                    size_t id = nr[q] * cols + nc[q];
                    if (!seen[id] && FILLED(nr[q], nc[q])) {
                        seen[id] = 1;
                        stack[sp++] = id;
                    }
                }
            }
            if (nb == capb) {
                xl_box *nbx = (xl_box *)realloc(boxes, capb * 2 * sizeof(xl_box));
                if (!nbx) { free(seen); free(stack); free(boxes); return UX_E_NOMEM; }
                boxes = nbx;
                capb *= 2;
            }
            boxes[nb++] = b;
        }
#undef FILLED
    free(seen);
    free(stack);
    /* merge overlapping bounding boxes (L-shaped or interleaved regions) */
    do {
        size_t i, j;
        changed = 0;
        for (i = 0; i < nb && !changed; i++)
            for (j = i + 1; j < nb; j++) {
                xl_box *a = &boxes[i], *b2 = &boxes[j];
                if (a->r0 <= b2->r1 && b2->r0 <= a->r1 && a->c0 <= b2->c1 && b2->c0 <= a->c1) {
                    if (b2->r0 < a->r0) a->r0 = b2->r0;
                    if (b2->r1 > a->r1) a->r1 = b2->r1;
                    if (b2->c0 < a->c0) a->c0 = b2->c0;
                    if (b2->c1 > a->c1) a->c1 = b2->c1;
                    boxes[j] = boxes[--nb];
                    changed = 1;
                    break;
                }
            }
    } while (changed);
    /* reading order: top row, then left column (insertion sort; few boxes) */
    for (k = 1; k < nb; k++) {
        xl_box t = boxes[k];
        size_t j = k;
        while (j > 0 && (boxes[j - 1].r0 > t.r0 || (boxes[j - 1].r0 == t.r0 && boxes[j - 1].c0 > t.c0))) {
            boxes[j] = boxes[j - 1];
            j--;
        }
        boxes[j] = t;
    }
    for (k = 0; k < nb; k++) {
        size_t h = boxes[k].r1 - boxes[k].r0 + 1, w = boxes[k].c1 - boxes[k].c0 + 1;
        ux_block *b = ux_doc_new_block(d, UX_TABLE);
        if (!b || !ux_doc_table_alloc(b, d, h, w)) { free(boxes); return UX_E_NOMEM; }
        for (r = 0; r < h; r++)
            for (c = 0; c < w; c++) b->cells[r * w + c] = cells[(boxes[k].r0 + r) * stride + boxes[k].c0 + c];
        b->header_rows = 1;
        ux_doc_push(d, b);
    }
    free(boxes);
    return 0;
}

#define XL_MAX_CELLS ((size_t)4000000)

static int xl_sheet(xl_ctx *c, const char *name, const char *path)
{
    ox_pkg *p = c->p;
    ux_doc *d = p->doc;
    ux_buf b, v, val, tval;
    ux_xml x;
    int ev, rc = 0, in_v = 0, in_t = 0, in_rph = 0, in_c = 0, in_is = 0;
    size_t row = 0, col = 0, cells = 0, k;
    long xf = 0;
    char ctype[16] = "";
    ox_grid g;
    xl_merge *merges = NULL;
    size_t n_merges = 0, cap_merges = 0;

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
                char num[64];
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
                    s = val.n && val.p[0] == '1' ? "TRUE" : "FALSE"; sn = strlen(s);
                    if (!val.n) s = NULL;
                } else if (!strcmp(ctype, "str") || !strcmp(ctype, "e") || !strcmp(ctype, "d")) {
                    s = val.p; sn = val.n;
                } else if (val.n) {
                    char *end;
                    double dv = strtod(val.p, &end);
                    int kind = xl_fmt_kind(c, xf);
                    if (end != val.p) {
                        if (kind) ux_excel_date(num, sizeof num, dv, kind, c->date1904);
                        else ux_format_number(num, sizeof num, dv);
                        s = num; sn = strlen(num);
                    } else { s = val.p; sn = val.n; }
                }
                if (s && sn) {
                    while (sn && ux_is_space((unsigned char)*s)) { s++; sn--; }
                    while (sn && ux_is_space((unsigned char)s[sn - 1])) sn--;
                    if (sn) str = ux_doc_str(d, s, sn);
                } else if (str.n) { /* shared string: trim in place of a copy */
                    const char *q = str.p;
                    size_t qn = str.n;
                    while (qn && ux_is_space((unsigned char)*q)) { q++; qn--; }
                    while (qn && ux_is_space((unsigned char)q[qn - 1])) qn--;
                    if (qn != str.n) str = ux_doc_str(d, q, qn);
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
    if (rc || !cells) return rc;
    /* merged ranges repeat the top-left value, as docling's grid does */
    for (k = 0; k < n_merges; k++) {
        ux_str s = grid_get(&g, merges[k].r0, merges[k].c0);
        size_t rr, cc;
        if (!s.n || (merges[k].r1 - merges[k].r0 + 1) * (merges[k].c1 - merges[k].c0 + 1) > 100000) continue;
        for (rr = merges[k].r0; rr <= merges[k].r1 && rr < g.rows; rr++)
            for (cc = merges[k].c0; cc <= merges[k].c1 && cc < g.cols; cc++)
                g.cells[rr * g.cap_cols + cc] = s;
    }
    if (name && *name) ux_doc_add_text(d, UX_HEADING, 2, name, strlen(name));
    return ux_emit_regions(d, g.cells, g.rows, g.cols, g.cap_cols);
}

int ux_parse_xlsx(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ox_pkg p;
    xl_ctx c;
    ox_rel *rels;
    size_t nr, sheets = 0;
    const ox_rel *r;
    const char *wb;
    ux_buf b, v, id;
    ux_xml x;
    int ev, rc;
    if ((rc = pkg_open(&p, data, len, o, doc, err)) != 0) return rc;
    memset(&c, 0, sizeof c);
    c.p = &p;
    wb = main_part(&p, "xl/workbook.xml");
    nr = read_rels(&p, wb, &rels);
    if ((r = rel_by_type(rels, nr, "/sharedStrings")) != NULL && ux_zip_find(&p.zip, r->target)) xl_read_sst(&c, r->target);
    if ((r = rel_by_type(rels, nr, "/styles")) != NULL && ux_zip_find(&p.zip, r->target)) xl_read_styles(&c, r->target);
    ux_buf_init(&b);
    ux_buf_init(&v);
    ux_buf_init(&id);
    if ((rc = read_part(&p, wb, &b)) != 0) { ux_zip_close(&p.zip); ux_buf_free(&b); return rc; }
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
            rc = xl_sheet(&c, name, sr->target);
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
    return rc;
}

/* ------------------------------------------------------------------- pptx */

typedef struct {
    ox_pkg  *p;
    int      seen_title;
    unsigned list_id;
    int      last_list; /* 1 if the previous block was a list item of this shape */
} pp_ctx;

/* Parse one slide. Shapes in document order. */
static int pp_slide(pp_ctx *c, const char *path, int slide_no)
{
    ox_pkg *p = c->p;
    ux_doc *d = p->doc;
    ux_buf b, v, para;
    ux_xml x;
    int ev, rc = 0;
    /* shape state */
    int sp_depth = 0;           /* depth of the current p:sp element, 0 = none */
    char ph[16] = "";
    int has_ph = 0;
    ux_buf title;
    /* paragraph state */
    int in_para = 0, in_t = 0, lvl = 0, bullet = 0; /* bullet: 0 inherit, 1 none, 2 char, 3 autonum */
    /* table state */
    int in_tbl = 0, tbl_depth = 0, in_tc = 0;
    ox_grid g;
    size_t trow = 0, tcol = 0;
    int hmerge = 0, vmerge = 0;
    ux_buf cell;

    ux_buf_init(&b);
    ux_buf_init(&v);
    ux_buf_init(&para);
    ux_buf_init(&title);
    ux_buf_init(&cell);
    memset(&g, 0, sizeof g);
    if ((rc = read_part(p, path, &b)) != 0) { ux_buf_free(&b); return rc; }
    ux_xml_init(&x, b.p, b.n, 256);
    while ((ev = ux_xml_next(&x)) != UX_XML_EOF && ev != UX_XML_ERROR) {
        if (ev == UX_XML_START) {
            if (ux_xml_is(&x, "Fallback") || ux_xml_is(&x, "rPr") || ux_xml_is(&x, "endParaRPr") ||
                ux_xml_is(&x, "spPr") || ux_xml_is(&x, "extLst")) {
                ux_xml_skip(&x);
                continue;
            }
            if (ux_xml_is(&x, "sp") && !sp_depth && !in_tbl) {
                sp_depth = x.depth;
                ph[0] = '\0';
                has_ph = 0;
                ux_buf_reset(&title);
                c->last_list = 0;
                c->list_id = 0;
            } else if (ux_xml_is(&x, "ph") && sp_depth) {
                has_ph = 1;
                if (ux_xml_attr(&x, "type", &v)) snprintf(ph, sizeof ph, "%s", v.p);
            } else if (ux_xml_is(&x, "tbl")) {
                in_tbl = 1;
                tbl_depth = x.depth;
                memset(&g, 0, sizeof g);
                trow = (size_t)-1;
            } else if (in_tbl && ux_xml_is(&x, "tr")) {
                trow++;
                tcol = 0;
            } else if (in_tbl && ux_xml_is(&x, "tc")) {
                in_tc = 1;
                ux_buf_reset(&cell);
                hmerge = attr_bool(&x, "hMerge", &v, 0);
                vmerge = attr_bool(&x, "vMerge", &v, 0);
            } else if (ux_xml_is(&x, "p") && (sp_depth || in_tc)) {
                in_para = 1;
                lvl = 0;
                bullet = 0;
                ux_buf_reset(&para);
            } else if (in_para && ux_xml_is(&x, "pPr")) {
                lvl = (int)attr_long(&x, "lvl", &v, 0);
            } else if (in_para && ux_xml_is(&x, "buNone")) bullet = 1;
            else if (in_para && ux_xml_is(&x, "buChar")) bullet = 2;
            else if (in_para && ux_xml_is(&x, "buAutoNum")) bullet = 3;
            else if (in_para && ux_xml_is(&x, "t")) in_t = !x.empty;
            else if (in_para && ux_xml_is(&x, "br")) ux_buf_putc(&para, '\n');
            continue;
        }
        if (ev == UX_XML_TEXT) {
            if (in_t) ux_buf_put(&para, x.text.p, x.text.n);
            continue;
        }
        /* END */
        if (ux_xml_is(&x, "t")) { in_t = 0; continue; }
        if (ux_xml_is(&x, "p") && in_para) {
            in_para = 0;
            if (in_tc) {
                if (para.n) {
                    if (cell.n) ux_buf_putc(&cell, ' ');
                    ux_buf_put(&cell, para.p, para.n);
                }
                continue;
            }
            if (has_ph && (!strcmp(ph, "title") || !strcmp(ph, "ctrTitle"))) {
                if (para.n) {
                    if (title.n) ux_buf_putc(&title, ' ');
                    ux_buf_put(&title, para.p, para.n);
                }
                continue;
            }
            {
                int is_body = has_ph && (ph[0] == '\0' || !strcmp(ph, "body") || !strcmp(ph, "obj"));
                int list = bullet >= 2 || (is_body && bullet == 0);
                ux_block *blk;
                if (list) {
                    char *q;
                    size_t i;
                    blk = add_trimmed(d, UX_LIST_ITEM, lvl < 0 ? 0 : (lvl > 8 ? 8 : lvl), para.p ? para.p : "", para.n);
                    if (blk) {
                        if (!c->last_list) c->list_id = ux_doc_new_list(d);
                        c->last_list = 1;
                        blk->list_id = c->list_id;
                        blk->ordered = bullet == 3;
                        q = (char *)blk->text.p;
                        for (i = 0; i < blk->text.n; i++)
                            if (q[i] == '\n' || q[i] == '\t') q[i] = ' ';
                    }
                } else {
                    blk = add_trimmed(d, UX_PARAGRAPH, 0, para.p ? para.p : "", para.n);
                    if (blk) c->last_list = 0;
                }
            }
            continue;
        }
        if (ux_xml_is(&x, "tc") && in_tc) {
            ux_buf clean;
            ux_str s;
            in_tc = 0;
            ux_buf_init(&clean);
            ux_collapse_ws(&clean, cell.p ? cell.p : "", cell.n);
            if (hmerge && tcol > 0) s = grid_get(&g, trow, tcol - 1);
            else if (vmerge && trow > 0) s = grid_get(&g, trow - 1, tcol);
            else s = ux_doc_str(d, clean.p ? clean.p : "", clean.n);
            ux_buf_free(&clean);
            /* a gridSpan/rowSpan origin is followed by hMerge/vMerge placeholder
             * cells, which copy its text into their own slots */
            grid_set(&g, d, trow, tcol, s);
            tcol++;
            continue;
        }
        if (ux_xml_is(&x, "tbl") && in_tbl && x.depth < tbl_depth) {
            in_tbl = 0;
            g.header_rows = 1;
            if (grid_emit(&g, d)) { rc = UX_E_NOMEM; break; }
            continue;
        }
        if (sp_depth && x.depth < sp_depth) {
            sp_depth = 0;
            if (title.n) {
                ux_buf clean;
                ux_buf_init(&clean);
                ux_collapse_ws(&clean, title.p, title.n);
                if (clean.n) {
                    int level = (!strcmp(ph, "ctrTitle") && !c->seen_title) ? 1 : 2;
                    ux_doc_add_text(d, UX_HEADING, level, clean.p, clean.n);
                    c->seen_title = 1;
                }
                ux_buf_free(&clean);
            }
        }
    }
    (void)slide_no;
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&v);
    ux_buf_free(&para);
    ux_buf_free(&title);
    ux_buf_free(&cell);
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
    pres = main_part(&p, "ppt/presentation.xml");
    nr = read_rels(&p, pres, &rels);
    ux_buf_init(&b);
    ux_buf_init(&id);
    if ((rc = read_part(&p, pres, &b)) != 0) { ux_zip_close(&p.zip); ux_buf_free(&b); return rc; }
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
        rc = pp_slide(&c, sr->target, (int)slides);
        if (rc && rc != UX_E_NOMEM) {
            ux_doc_warn(doc, (ux_code)rc, slides, "pptx: slide %zu: %s", slides, err->detail);
            rc = 0;
        }
    }
    ux_xml_free(&x);
    ux_buf_free(&b);
    ux_buf_free(&id);
    ux_zip_close(&p.zip);
    return rc;
}
