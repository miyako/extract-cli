#include "tree.h"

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
    nd->idx = kind == N_TEXT ? t->n_texts++ : kind == N_TABLE ? t->n_tables++ : kind == N_PICTURE ? t->n_pictures++ : t->n_groups++;
    if (parent < 0) {
        if (push_idx(&t->body, &t->n_body, &t->cap_body, id)) return -2;
    } else {
        ux_node *p = &t->nodes[parent];
        if (push_idx(&p->children, &p->n_children, &p->cap_children, id)) return -2;
    }
    return (long)id;
}

int ux_tree_build(const ux_doc *d, ux_tree *t)
{
    const ux_block *b;
    long grp[MAX_DEPTH], last_item[MAX_DEPTH];
    unsigned grp_list[MAX_DEPTH];
    int depth = -1; /* deepest open list level */

    memset(t, 0, sizeof *t);
    for (b = d->head; b; b = b->next) {
        long id;
        if (b->kind == UX_PAGEBREAK) continue;
        if (b->kind != UX_LIST_ITEM) {
            depth = -1;
            id = new_node(t, b->kind == UX_TABLE ? N_TABLE : b->kind == UX_PICTURE ? N_PICTURE : N_TEXT, b, -1);
            if (id < -1) return -1;
            continue;
        }
        {
            int lv = b->level < 0 ? 0 : (b->level >= MAX_DEPTH ? MAX_DEPTH - 1 : b->level);
            /* a jump of several levels attaches to the deepest open one */
            if (lv > depth + 1) lv = depth + 1;
            if (lv <= depth && (grp_list[lv] != b->list_id || t->nodes[grp[lv]].ordered != b->ordered))
                depth = lv - 1; /* new list at lv (other list, or bullets <-> numbers) */
            if (lv > depth) {
                long parent = lv == 0 ? -1 : (last_item[lv - 1] >= 0 ? last_item[lv - 1] : grp[lv - 1]);
                long g = new_node(t, N_GROUP, NULL, parent);
                if (g < -1) return -1;
                t->nodes[g].ordered = b->ordered;
                grp[lv] = g;
                grp_list[lv] = b->list_id;
                last_item[lv] = -1;
            }
            depth = lv;
            id = new_node(t, N_TEXT, b, grp[lv]);
            if (id < -1) return -1;
            t->nodes[id].ordinal = t->nodes[grp[lv]].n_children;
            last_item[lv] = id;
        }
    }
    return 0;
}

void ux_tree_free(ux_tree *t)
{
    size_t i;
    for (i = 0; i < t->n; i++) free(t->nodes[i].children);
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
    if (nd->kind == N_GROUP) return "list"; /* enumerated lives on the items */
    if (nd->kind == N_TABLE) return "table";
    if (nd->kind == N_PICTURE) return "picture";
    switch (nd->b->kind) {
    case UX_HEADING: return nd->b->level <= 1 ? "title" : "section_header";
    case UX_LIST_ITEM: return "list_item";
    case UX_CODE: return "code";
    default: return "text";
    }
}

#include <ctype.h>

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
