#include "tree.h"

#include <ctype.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DEPTH 32

static int push_idx(size_t **arr, size_t *n, size_t *cap, size_t v)
{
    if (*n == *cap) {
        size_t nc = *cap ? *cap * 2 : 8;
        size_t *na = (size_t *)realloc(*arr, nc * sizeof(size_t));
        if (!na) return -1;
        *arr = na;
        *cap = nc;
    }
    (*arr)[(*n)++] = v;
    return 0;
}

static long new_node(ux_tree *t, ux_node_kind kind, const ux_block *b, long parent)
{
    ux_node *nd;
    size_t id;
    if (t->n == t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 64;
        ux_node *nn = (ux_node *)realloc(t->nodes, nc * sizeof(ux_node));
        if (!nn) return -2;
        t->nodes = nn;
        t->cap = nc;
    }
    id = t->n++;
    nd = &t->nodes[id];
    memset(nd, 0, sizeof *nd);
    nd->kind = kind;
    nd->b = b;
    nd->parent = parent;
    nd->layer = b && b->layer ? b->layer : parent >= 0 ? t->nodes[parent].layer : UX_LAYER_BODY;
    nd->idx = kind == N_TEXT ? t->n_texts++ : kind == N_TABLE ? t->n_tables++ : kind == N_PICTURE ? t->n_pictures++ : t->n_groups++;
    if (parent < 0) {
        if (push_idx(&t->body, &t->n_body, &t->cap_body, id)) return -2;
    } else {
        ux_node *p = &t->nodes[parent];
        if (push_idx(&p->children, &p->n_children, &p->cap_children, id)) return -2;
    }
    return (long)id;
}

int ux_block_mixed(const ux_block *b)
{
    if (!b || b->kind == UX_CODE || b->kind == UX_TABLE) return 0;
    /* a paragraph of inline code alone is an inline group of one code item, as in docling */
    return b->n_spans >= 2 ||
           (b->n_spans == 1 && (b->spans[0].fmt & UX_F_CODE) && (b->kind == UX_PARAGRAPH || b->kind == UX_QUOTE));
}

ux_str ux_node_text(const ux_node *nd)
{
    ux_str r;
    if (nd->span) {
        r.p = nd->b->text.p + nd->span->start;
        r.n = nd->span->len;
        return r;
    }
    if (nd->has_content_group || !nd->b) {
        r.p = "";
        r.n = 0;
        return r;
    }
    return nd->b->text;
}

unsigned ux_node_fmt(const ux_node *nd)
{
    if (nd->span) return nd->span->fmt;
    if (nd->b && nd->b->n_spans == 1) return nd->b->spans[0].fmt & ~(unsigned)UX_F_CODE;
    return 0;
}

ux_str ux_node_href(const ux_node *nd)
{
    ux_str r = {"", 0};
    if (nd->span) return nd->span->href;
    if (nd->b && nd->b->n_spans == 1) return nd->b->spans[0].href;
    return r;
}

const ux_node *ux_node_caption(const ux_tree *t, const ux_node *nd)
{
    if (nd->cap_node) return &t->nodes[nd->cap_node - 1];
    if (nd->kind == N_PICTURE && nd->n_children && t->nodes[nd->children[0]].caption) return &t->nodes[nd->children[0]];
    return NULL;
}

/* the inline group of a mixed block under parent, with one text per run */
static int add_runs(ux_tree *t, const ux_block *b, long parent)
{
    long g = new_node(t, N_GROUP, NULL, parent);
    size_t k;
    if (g < -1) return -1;
    t->nodes[g].inline_group = 1;
    if (b->layer) t->nodes[g].layer = b->layer;
    for (k = 0; k < b->n_spans; k++) {
        long r = new_node(t, N_TEXT, b, g);
        if (r < -1) return -1;
        t->nodes[r].span = &b->spans[k];
    }
    return 0;
}

#define MAX_NEST 16 /* rich cells inside rich cells: deeper ones stay plain */

static int build_chain(ux_tree *t, const ux_block *first, long base, int nest);
static long map_get(const ux_tree *t, const ux_block *b);

/* a group per rich cell, under the table, with the cell's blocks */
static int add_rich_cells(ux_tree *t, const ux_block *b, long id, int nest)
{
    size_t r, c, cols = b->cols;
    long *cg;
    if (!b->rich || !b->rows || !cols || nest >= MAX_NEST) return 0;
    cg = (long *)malloc(b->rows * cols * sizeof(long));
    if (!cg) return -1;
    t->nodes[id].cell_groups = cg;
    for (r = 0; r < b->rows; r++)
        for (c = 0; c < cols; c++) {
            const ux_block *ch = b->rich[r * cols + c];
            long g;
            if (!ch) { cg[r * cols + c] = -1; continue; }
            /* a merged cell repeats its chain: one group, at its first slot */
            if (c > 0 && b->rich[r * cols + c - 1] == ch) { cg[r * cols + c] = cg[r * cols + c - 1]; continue; }
            if (r > 0 && b->rich[(r - 1) * cols + c] == ch) { cg[r * cols + c] = cg[(r - 1) * cols + c]; continue; }
            if (ch->kind == UX_PICTURE && ch->level == 2 && !ch->next) /* the cell refers to its picture */
                g = new_node(t, N_PICTURE, ch, id);
            else
                g = new_node(t, N_GROUP, NULL, id);
            if (g < -1) return -1;
            t->nodes[g].rich_cell = 1;
            t->nodes[g].cell_tables = t->n_tables;
            t->nodes[g].cell_r = r;
            t->nodes[g].cell_c = c;
            {
                size_t rs = 1, cs = 1;
                while (c + cs < cols && b->rich[r * cols + c + cs] == ch) cs++;
                while (r + rs < b->rows && b->rich[(r + rs) * cols + c] == ch) rs++;
                t->nodes[g].cell_rs = rs;
                t->nodes[g].cell_cs = cs;
            }
            cg[r * cols + c] = g;
            if (t->nodes[g].kind == N_PICTURE) {
                if (ch->text.n) { /* its caption */
                    long cid = new_node(t, N_TEXT, ch, g);
                    if (cid < -1) return -1;
                    t->nodes[cid].caption = 1;
                }
                continue;
            }
            if (t->explicit_tree) t->n_groups--; /* docling adds the group after the cell's items */
            if (build_chain(t, ch, g, nest + 1)) return -1;
            if (t->explicit_tree) { /* named with the tables made in the cell counted */
                t->nodes[g].idx = t->n_groups++;
                t->nodes[g].cell_tables = t->n_tables;
            }
        }
    return 0;
}

/* which merged range covers each slot of a table */
static int add_merges(ux_tree *t, const ux_block *b, long id)
{
    size_t k, r, c, cols = b->cols;
    long *mo;
    if (!b->n_merges || !b->rows || !cols) return 0;
    mo = (long *)malloc(b->rows * cols * sizeof *mo);
    if (!mo) return -1;
    for (k = 0; k < b->rows * cols; k++) mo[k] = -1;
    for (k = 0; k < b->n_merges; k++) {
        const ux_range *m = &b->merges[k];
        int free_ = 1;
        if (m->r0 > m->r1 || m->c0 > m->c1 || m->r1 >= b->rows || m->c1 >= cols) continue;
        for (r = m->r0; r <= m->r1 && free_; r++)
            for (c = m->c0; c <= m->c1 && free_; c++) free_ = mo[r * cols + c] < 0;
        if (!free_) continue;
        for (r = m->r0; r <= m->r1; r++)
            for (c = m->c0; c <= m->c1; c++) mo[r * cols + c] = (long)k;
    }
    t->nodes[id].merge_of = mo;
    return 0;
}

int ux_table_cell(const ux_tree *t, size_t table, size_t r, size_t c, size_t *r0, size_t *c0, size_t *rs, size_t *cs)
{
    const ux_node *nd = &t->nodes[table];
    long g = ux_tree_cell_group(t, table, r, c), m;
    if (g >= 0) {
        const ux_node *gn = &t->nodes[g];
        *r0 = gn->cell_r;
        *c0 = gn->cell_c;
        *rs = gn->cell_rs;
        *cs = gn->cell_cs;
    } else if (nd->merge_of && (m = nd->merge_of[r * nd->b->cols + c]) >= 0) {
        const ux_range *mr = &nd->b->merges[m];
        *r0 = mr->r0;
        *c0 = mr->c0;
        *rs = mr->r1 - mr->r0 + 1;
        *cs = mr->c1 - mr->c0 + 1;
    } else {
        *r0 = r;
        *c0 = c;
        *rs = *cs = 1;
    }
    return *r0 == r && *c0 == c;
}

long ux_tree_cell_group(const ux_tree *t, size_t table, size_t r, size_t c)
{
    const ux_node *nd = &t->nodes[table];
    if (!nd->cell_groups || r >= nd->b->rows || c >= nd->b->cols) return -1;
    return nd->cell_groups[r * nd->b->cols + c];
}

typedef struct {
    const ux_block *b;
    size_t          node;
} tree_bref;

static int bref_cmp(const void *x, const void *y)
{
    const tree_bref *a = (const tree_bref *)x, *c = (const tree_bref *)y;
    if (a->b != c->b) return (uintptr_t)a->b < (uintptr_t)c->b ? -1 : 1;
    return a->node < c->node ? -1 : a->node > c->node;
}

int ux_tree_build(const ux_doc *d, ux_tree *t)
{
    size_t i;
    memset(t, 0, sizeof *t);
    t->explicit_tree = d->tree;
    if (build_chain(t, d->head, -1, 0)) return -1;
    if (t->explicit_tree) /* a table's caption, wherever it was made */
        for (i = 0; i < t->n; i++)
            if (t->nodes[i].kind == N_TABLE && t->nodes[i].b->caption && !t->nodes[i].cap_node) {
                long c = map_get(t, t->nodes[i].b->caption);
                if (c >= 0) t->nodes[i].cap_node = (size_t)c + 1;
            }
    for (i = 0; i < t->n; i++) { /* captions that some table or picture names */
        const ux_node *cn = ux_node_caption(t, &t->nodes[i]);
        if (cn) t->nodes[cn - t->nodes].cap_used = 1;
    }
    /* comments: listed on the item they are about (its first node) */
    for (i = 0; i < t->n; i++) {
        const ux_block *cb = t->nodes[i].b ? t->nodes[i].b : t->nodes[i].section;
        if (cb && (cb->target || cb->n_targets)) break;
    }
    if (i < t->n) {
        tree_bref *ix = (tree_bref *)malloc(t->n * sizeof *ix);
        size_t m = 0;
        if (!ix) return -1;
        for (i = 0; i < t->n; i++)
            if (t->nodes[i].b) { ix[m].b = t->nodes[i].b; ix[m].node = i; m++; }
        qsort(ix, m, sizeof *ix, bref_cmp);
        for (i = 0; i < t->n; i++) {
            const ux_block *cb = t->nodes[i].b, *tg;
            size_t k, nt;
            if (t->nodes[i].kind == N_GROUP && t->nodes[i].section && t->nodes[i].section->n_targets) {
                cb = t->nodes[i].section; /* doc->tree: the group is the comment */
                nt = cb->n_targets;
            } else {
                if (!cb || !cb->target || t->nodes[i].kind != N_TEXT || t->nodes[i].span) continue;
                nt = 1;
            }
            for (k = 0; k < nt; k++) {
                size_t lo = 0, hi = m;
                tg = cb->n_targets ? cb->targets[k] : cb->target;
                while (lo < hi) { /* the first entry for tg */
                    size_t mid = lo + (hi - lo) / 2;
                    if (bref_cmp(&ix[mid], &(tree_bref){tg, 0}) < 0) lo = mid + 1;
                    else hi = mid;
                }
                for (; lo < m && ix[lo].b == tg; lo++) {
                    ux_node *nd = &t->nodes[ix[lo].node];
                    if (cb->n_targets && (nd->kind == N_GROUP || nd->caption)) continue; /* docling: items only */
                    if (nd->n_comments == nd->cap_comments) {
                        size_t nc = nd->cap_comments ? nd->cap_comments * 2 : 4;
                        size_t *np = (size_t *)realloc(nd->comments, nc * sizeof *np);
                        if (!np) { free(ix); return -1; }
                        nd->comments = np;
                        nd->cap_comments = nc;
                    }
                    nd->comments[nd->n_comments++] = i;
                    if (!cb->n_targets) break; /* its first node */
                }
            }
        }
        free(ix);
    }
    /* a sheet whose items docling sorts by their top (stable): the children
     * move, the arrays keep the order the items were added in */
    for (i = 0; i < t->n; i++) {
        ux_node *nd = &t->nodes[i];
        size_t a, k;
        if (!nd->section || !nd->section->ordered) continue;
        for (a = 1; a < nd->n_children; a++) {
            size_t v = nd->children[a];
            double key = t->nodes[v].b ? t->nodes[v].b->prov.t : 0;
            for (k = a; k > 0; k--) {
                const ux_node *p = &t->nodes[nd->children[k - 1]];
                if ((p->b ? p->b->prov.t : 0) <= key) break;
                nd->children[k] = nd->children[k - 1];
            }
            nd->children[k] = v;
        }
    }
    return 0;
}

static size_t map_hash(const ux_block *b, size_t cap)
{
    uintptr_t v = (uintptr_t)b;
    v ^= v >> 17;
    v *= (uintptr_t)0x9E3779B97F4A7C15ULL;
    return (size_t)(v ^ (v >> 29)) & (cap - 1);
}

static int map_put(ux_tree *t, const ux_block *b, long node)
{
    size_t h;
    if ((t->map_n + 1) * 2 > t->map_cap) {
        size_t nc = t->map_cap ? t->map_cap * 2 : 256, i;
        struct ux_tree_slot *nm = (struct ux_tree_slot *)calloc(nc, sizeof *nm);
        if (!nm) return -1;
        for (i = 0; i < t->map_cap; i++)
            if (t->map[i].b) {
                for (h = map_hash(t->map[i].b, nc); nm[h].b; h = (h + 1) & (nc - 1)) {}
                nm[h] = t->map[i];
            }
        free(t->map);
        t->map = nm;
        t->map_cap = nc;
    }
    for (h = map_hash(b, t->map_cap); t->map[h].b && t->map[h].b != b; h = (h + 1) & (t->map_cap - 1)) {}
    if (!t->map[h].b) t->map_n++;
    t->map[h].b = b;
    t->map[h].node = node;
    return 0;
}

static long map_get(const ux_tree *t, const ux_block *b)
{
    size_t h;
    if (!b || !t->map_cap) return -2;
    for (h = map_hash(b, t->map_cap); t->map[h].b; h = (h + 1) & (t->map_cap - 1))
        if (t->map[h].b == b) return t->map[h].node;
    return -2;
}

int ux_node_is_list(const ux_node *nd)
{
    if (nd->kind != N_GROUP || nd->inline_group || nd->rich_cell) return 0;
    return !nd->section || (nd->section->kind == UX_GROUP && nd->section->level == UX_GROUP_LIST);
}

/* doc->tree: a block under the node of its parent */
static int build_explicit(ux_tree *t, const ux_block *b, long base, int nest)
{
    long parent = base, id;
    if (b->parent) {
        long p = map_get(t, b->parent);
        if (p >= -1) parent = p;
    }
    if (b->kind == UX_PAGEBREAK || b->kind == UX_SECTION) return 0;
    if (b->kind == UX_GROUP) {
        /* the content of a list item without text of its own */
        int content = b->level == UX_GROUP_INLINE && parent >= 0 && t->nodes[parent].kind == N_TEXT &&
                      t->nodes[parent].b->kind == UX_LIST_ITEM && !t->nodes[parent].n_children &&
                      !t->nodes[parent].b->text.n;
        id = new_node(t, N_GROUP, NULL, parent);
        if (id < -1) return -1;
        if (content) t->nodes[parent].has_content_group = 1;
        t->nodes[id].section = b;
        t->nodes[id].inline_group = b->level == UX_GROUP_INLINE;
        if (b->level == UX_GROUP_FIELD_REGION || b->level == UX_GROUP_FIELD_ITEM) { /* arrays of their own */
            t->n_groups--;
            t->nodes[id].field = b->level == UX_GROUP_FIELD_REGION ? 1 : 2;
            t->nodes[id].idx = t->nodes[id].field == 1 ? t->n_fregions++ : t->n_fitems++;
        }
        if (b->layer) t->nodes[id].layer = b->layer;
        return map_put(t, b, id);
    }
    if (b->kind == UX_LIST_ITEM) {
        id = new_node(t, N_TEXT, b, parent);
        if (id < -1) return -1;
        if (parent >= 0) {
            ux_node *g = &t->nodes[parent];
            t->nodes[id].ordinal = g->n_children;
            if (g->n_children == 1) g->ordered = b->ordered;
        }
    } else if (b->kind == UX_TABLE || b->kind == UX_PICTURE) {
        long cid = -1;
        if (b->kind == UX_PICTURE && b->level == 1 && b->text.n) { /* its caption, a text just before it */
            cid = new_node(t, N_TEXT, b, parent);
            if (cid < -1) return -1;
            t->nodes[cid].caption = 1;
        }
        id = new_node(t, b->kind == UX_TABLE ? N_TABLE : N_PICTURE, b, parent);
        if (id < -1) return -1;
        if (cid >= 0) {
            t->nodes[id].cap_node = (size_t)cid + 1;
            return map_put(t, b, id);
        }
        if (b->kind == UX_TABLE && (add_merges(t, b, id) || add_rich_cells(t, b, id, nest))) return -1;
        if (b->kind == UX_PICTURE && b->text.n) { /* its caption, a child text */
            cid = new_node(t, N_TEXT, b, id);
            if (cid < -1) return -1;
            t->nodes[cid].caption = 1;
        }
        return map_put(t, b, id);
    } else {
        if (ux_block_mixed(b) && b->kind != UX_HEADING && b->kind != UX_LIST_ITEM) {
            /* a paragraph of runs: the inline group alone */
            long before = (long)t->n;
            if (add_runs(t, b, parent)) return -1;
            return map_put(t, b, before);
        }
        id = new_node(t, N_TEXT, b, parent);
        if (id < -1) return -1;
        if (b->kind == UX_PARAGRAPH && b->level == 5) t->nodes[id].caption = 1;
    }
    if (ux_block_mixed(b)) {
        t->nodes[id].has_content_group = 1;
        if (add_runs(t, b, id)) return -1;
    }
    return map_put(t, b, id);
}

/* the blocks from first on, under base (-1: the body) */
static int build_chain(ux_tree *t, const ux_block *first, long base, int nest)
{
    const ux_block *b;
    long grp[MAX_DEPTH], last_item[MAX_DEPTH];
    unsigned grp_list[MAX_DEPTH];
    int depth = -1; /* deepest open list level */

    for (b = first; b; b = b->next) {
        long id;
        if (t->explicit_tree || b->kind == UX_GROUP || b->parent) { /* placed as named (form fields) */
            if (!t->explicit_tree) depth = -1;
            if (build_explicit(t, b, base, nest)) return -1;
            continue;
        }
        if (b->kind == UX_PAGEBREAK) continue;
        if (b->kind == UX_SECTION) { /* a sheet or slide: a group for what follows (top level only) */
            long g;
            if (nest) continue;
            g = new_node(t, N_GROUP, NULL, -1);
            if (g < -1) return -1;
            t->nodes[g].section = b;
            if (b->layer) t->nodes[g].layer = b->layer;
            base = g;
            depth = -1;
            continue;
        }
        if (b->kind != UX_LIST_ITEM) {
            depth = -1;
            if (ux_block_mixed(b) && b->kind != UX_HEADING) { /* a paragraph of runs: the group alone */
                if (add_runs(t, b, base)) return -1;
                continue;
            }
            if ((b->kind == UX_TABLE || (b->kind == UX_PICTURE && b->level == 1)) && b->text.n) {
                /* its caption: a text just before it, as in docling */
                long cid = new_node(t, N_TEXT, b, base);
                if (cid < -1) return -1;
                t->nodes[cid].caption = 1;
                id = new_node(t, b->kind == UX_TABLE ? N_TABLE : N_PICTURE, b, base);
                if (id < -1) return -1;
                t->nodes[id].cap_node = (size_t)cid + 1;
            } else {
                id = new_node(t, b->kind == UX_TABLE ? N_TABLE : b->kind == UX_PICTURE ? N_PICTURE : N_TEXT, b, base);
                if (id < -1) return -1;
            }
            if (b->kind == UX_TABLE) {
                if (add_merges(t, b, id) || add_rich_cells(t, b, id, nest)) return -1;
                continue;
            }
            if (b->kind == UX_PICTURE) {
                if (b->text.n && !t->nodes[id].cap_node) { /* its caption, a child text */
                    long cid = new_node(t, N_TEXT, b, id);
                    if (cid < -1) return -1;
                    t->nodes[cid].caption = 1;
                }
                continue;
            }
            if (ux_block_mixed(b)) {
                t->nodes[id].has_content_group = 1;
                if (add_runs(t, b, id)) return -1;
            }
            continue;
        }
        {
            int lv = b->level < 0 ? 0 : (b->level >= MAX_DEPTH ? MAX_DEPTH - 1 : b->level);
            /* a jump of several levels attaches to the deepest open one */
            if (lv > depth + 1) lv = depth + 1;
            if (lv <= depth && (grp_list[lv] != b->list_id || (!b->marker.p && t->nodes[grp[lv]].ordered != b->ordered)))
                depth = lv - 1; /* new list at lv (other list, or bullets <-> numbers) */
            if (lv > depth) {
                long parent = lv == 0 ? base : (last_item[lv - 1] >= 0 ? last_item[lv - 1] : grp[lv - 1]);
                long g = new_node(t, N_GROUP, NULL, parent);
                if (g < -1) return -1;
                t->nodes[g].ordered = b->ordered;
                if (b->layer) t->nodes[g].layer = b->layer;
                grp[lv] = g;
                grp_list[lv] = b->list_id;
                last_item[lv] = -1;
            }
            depth = lv;
            id = new_node(t, N_TEXT, b, grp[lv]);
            if (id < -1) return -1;
            t->nodes[id].ordinal = t->nodes[grp[lv]].n_children;
            if (ux_block_mixed(b)) {
                t->nodes[id].has_content_group = 1;
                if (add_runs(t, b, id)) return -1;
            }
            last_item[lv] = id;
        }
    }
    return 0;
}

void ux_tree_free(ux_tree *t)
{
    size_t i;
    for (i = 0; i < t->n; i++) {
        free(t->nodes[i].children);
        free(t->nodes[i].cell_groups);
        free(t->nodes[i].merge_of);
        free(t->nodes[i].comments);
    }
    free(t->map);
    free(t->nodes);
    free(t->body);
    memset(t, 0, sizeof *t);
}

void ux_tree_ref(const ux_tree *t, size_t node, char *buf, size_t cap)
{
    const ux_node *nd = &t->nodes[node];
    const char *arr = nd->kind == N_TEXT ? "texts" : nd->kind == N_TABLE ? "tables" : nd->kind == N_PICTURE ? "pictures"
                    : nd->field == 1 ? "field_regions" : nd->field == 2 ? "field_items" : "groups";
    snprintf(buf, cap, "#/%s/%zu", arr, nd->idx);
}

const char *ux_tree_label(const ux_node *nd)
{
    if (nd->kind == N_GROUP) {
        if (nd->section && nd->section->kind == UX_GROUP)
            switch (nd->section->level) {
            case UX_GROUP_LIST: return "list";
            case UX_GROUP_INLINE: return "inline";
            case UX_GROUP_COMMENT: return "comment_section";
            case UX_GROUP_PICTURE: return "picture_area";
            case UX_GROUP_OTHER: return "unspecified";
            case UX_GROUP_FIELD_REGION: return "field_region";
            case UX_GROUP_FIELD_ITEM: return "field_item";
            default: return "section";
            }
        if (nd->section)
            return nd->section->level == UX_SECTION_SLIDE ? "chapter"
                 : nd->section->level == UX_SECTION_COMMENT ? "comment_section" : "sheet";
        return nd->inline_group ? "inline" : nd->rich_cell ? "unspecified" : "list";
    } /* enumerated lives on the items */
    if (nd->span) return (nd->span->fmt & UX_F_CODE) ? "code" : "text";
    if (nd->caption) return "caption";
    if (nd->kind == N_TABLE) return "table";
    if (nd->kind == N_PICTURE) return "picture";
    switch (nd->b->kind) {
    case UX_HEADING: return nd->b->level <= 1 ? "title" : "section_header";
    case UX_LIST_ITEM: return "list_item";
    case UX_CODE: return "code";
    case UX_FORMULA: return "formula";
    case UX_PARAGRAPH:
        return nd->b->level == 1 ? "paragraph" : nd->b->level == 2 ? "checkbox_unselected"
             : nd->b->level == 3 ? "checkbox_selected" : nd->b->level == 4 ? "footnote"
             : nd->b->level == 6 ? "field_key" : nd->b->level == 7 ? "field_value" : "text";
    default: return "text";
    }
}

const char *ux_code_language(const char *info, size_t n)
{
    static const char *const labels[] = {
        "Ada", "Awk", "Bash", "bc", "C", "C#", "C++", "CMake", "COBOL", "CSS", "Ceylon", "Clojure", "Crystal",
        "Cuda", "Cython", "D", "Dart", "dc", "Dockerfile", "Elixir", "Erlang", "FORTRAN", "Forth", "Go", "HTML",
        "Haskell", "Haxe", "Java", "JavaScript", "JSON", "Julia", "Kotlin", "Latex", "Lisp", "Lua", "Matlab",
        "MoonScript", "Nim", "OCaml", "ObjectiveC", "Octave", "PHP", "Pascal", "Perl", "Prolog", "Python",
        "Racket", "Ruby", "Rust", "SML", "SQL", "Scala", "Scheme", "Swift", "Tikz", "TypeScript", "VisualBasic",
        "XML", "YAML", NULL};
    static const struct { const char *alias, *label; } aliases[] = {
        {"py", "Python"}, {"python3", "Python"}, {"js", "JavaScript"}, {"jsx", "JavaScript"},
        {"node", "JavaScript"}, {"ts", "TypeScript"}, {"tsx", "TypeScript"}, {"sh", "Bash"},
        {"shell", "Bash"}, {"zsh", "Bash"}, {"console", "Bash"}, {"cpp", "C++"}, {"cxx", "C++"},
        {"cc", "C++"}, {"hpp", "C++"}, {"h", "C"}, {"cs", "C#"}, {"csharp", "C#"}, {"golang", "Go"},
        {"rb", "Ruby"}, {"rs", "Rust"}, {"yml", "YAML"}, {"objc", "ObjectiveC"},
        {"objective-c", "ObjectiveC"}, {"tex", "Latex"}, {"docker", "Dockerfile"}, {"vb", "VisualBasic"},
        {"vbnet", "VisualBasic"}, {"kt", "Kotlin"}, {"ml", "OCaml"}, {"f90", "FORTRAN"},
        {"fortran", "FORTRAN"}, {"cu", "Cuda"}, {"jl", "Julia"}, {"pl", "Perl"}, {"hs", "Haskell"},
        {"clj", "Clojure"}, {"ex", "Elixir"}, {"exs", "Elixir"}, {"erl", "Erlang"}, {"htm", "HTML"},
        {"xhtml", "HTML"}, {"svg", "XML"}, {NULL, NULL}};
    char low[32];
    size_t i, k;
    if (n == 0 || n >= sizeof low) return NULL;
    for (i = 0; i < n; i++) low[i] = (char)tolower((unsigned char)info[i]);
    low[n] = '\0';
    for (k = 0; labels[k]; k++) {
        const char *l = labels[k];
        for (i = 0; i < n && l[i] && tolower((unsigned char)l[i]) == low[i]; i++)
            ;
        if (i == n && l[i] == '\0') return l;
    }
    for (k = 0; aliases[k].alias; k++)
        if (strcmp(aliases[k].alias, low) == 0) return aliases[k].label;
    return NULL;
}

/* docling-core's is_safe_hyperlink: relative, a drive letter, or an allowed scheme */
int ux_link_safe(const ux_str *h)
{
    static const char *const ok[] = {"http", "https", "ftp", "ftps", "sftp", "mailto", "tel", "file", NULL};
    char sc[16];
    size_t i = 0, k = 0;
    while (i < h->n && (unsigned char)h->p[i] <= 0x20) i++;
    if (i >= h->n || !isalpha((unsigned char)h->p[i])) return 1;
    while (i < h->n && (isalnum((unsigned char)h->p[i]) || h->p[i] == '+' || h->p[i] == '.' || h->p[i] == '-' ||
                        h->p[i] == '\t' || h->p[i] == '\r' || h->p[i] == '\n')) {
        if (h->p[i] != '\t' && h->p[i] != '\r' && h->p[i] != '\n') {
            if (k + 1 >= sizeof sc) return 0;
            sc[k++] = (char)tolower((unsigned char)h->p[i]);
        }
        i++;
    }
    if (i >= h->n || h->p[i] != ':') return 1;
    sc[k] = '\0';
    if (k == 1) return 1;
    for (i = 0; ok[i]; i++)
        if (!strcmp(sc, ok[i])) return 1;
    return 0;
}

