#include "tree.h"

#include <ctype.h>
#include <stdio.h>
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
    if (nd->b && nd->b->n_spans == 1 && nd->b->kind != UX_CODE) return nd->b->spans[0].fmt & ~(unsigned)UX_F_CODE;
    return 0;
}

ux_str ux_node_href(const ux_node *nd)
{
    ux_str r = {"", 0};
    if (nd->span) return nd->span->href;
    if (nd->b && nd->b->n_spans == 1 && nd->b->kind != UX_CODE) return nd->b->spans[0].href;
    return r;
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
            if (build_chain(t, ch, g, nest + 1)) return -1;
        }
    return 0;
}

long ux_tree_cell_group(const ux_tree *t, size_t table, size_t r, size_t c)
{
    const ux_node *nd = &t->nodes[table];
    if (!nd->cell_groups || r >= nd->b->rows || c >= nd->b->cols) return -1;
    return nd->cell_groups[r * nd->b->cols + c];
}

int ux_tree_build(const ux_doc *d, ux_tree *t)
{
    memset(t, 0, sizeof *t);
    return build_chain(t, d->head, -1, 0);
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
                if (add_rich_cells(t, b, id, nest)) return -1;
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
            if (lv <= depth && (grp_list[lv] != b->list_id || t->nodes[grp[lv]].ordered != b->ordered))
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
    }
    free(t->nodes);
    free(t->body);
    memset(t, 0, sizeof *t);
}

void ux_tree_ref(const ux_tree *t, size_t node, char *buf, size_t cap)
{
    const ux_node *nd = &t->nodes[node];
    const char *arr = nd->kind == N_TEXT ? "texts" : nd->kind == N_TABLE ? "tables" : nd->kind == N_PICTURE ? "pictures" : "groups";
    snprintf(buf, cap, "#/%s/%zu", arr, nd->idx);
}

const char *ux_tree_label(const ux_node *nd)
{
    if (nd->kind == N_GROUP) {
        if (nd->section) return nd->section->level == UX_SECTION_SLIDE ? "chapter" : "sheet";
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

