/* hdom.h - an HTML element tree as Beautiful Soup's "html.parser" builder
 * makes it (internal).
 *
 * The tokenizer follows Python's html.parser.HTMLParser with
 * convert_charrefs=False (as bs4 runs it), the tree follows bs4: no
 * implied end tags, an end tag closes the most recent open element of
 * that name (or nothing), void elements close at once, white-space-only
 * strings outside <pre>/<textarea> shrink to "\n" or " ". Strings are
 * UTF-8; the tree is mutable as docling mutates its soup. */
#ifndef EXTRACT_PARSERS_HDOM_H
#define EXTRACT_PARSERS_HDOM_H

#include <stddef.h>
#include "extract/arena.h"

enum { HN_ROOT, HN_TAG, HN_TEXT, HN_PRE /* a comment, doctype, CDATA, declaration or PI */ };

typedef struct {
    const char *name, *val;
    size_t      nl, vl;
} hattr;

typedef struct hnode hnode;
struct hnode {
    int         type;
    const char *name;  /* tag: lowercase, NUL-terminated */
    size_t      nl;
    hattr      *attrs; /* tag */
    size_t      na;
    const char *text;  /* string: NUL-terminated */
    size_t      tn;
    hnode      *parent, *first, *last, *prev, *next;
    unsigned    id;    /* creation order */
    unsigned    flags; /* free for the caller, 0 when made */
};

typedef struct {
    ux_arena a;
    hnode   *root;
    unsigned next_id;
    size_t   max_nodes, n_nodes;
    int      max_depth; /* elements deeper than this are empty: their content goes to the deepest one kept */
    int      oom, truncated;
} hdom;

/* parse UTF-8 text; 0 or -1 when memory runs out (what was made is kept).
 * max_nodes and max_depth 0: no limit (but for a fixed stack depth) */
int    hd_parse(hdom *d, const char *s, size_t n, size_t max_nodes, int max_depth);
void   hd_free(hdom *d);

hnode *hd_new_tag(hdom *d, const char *name);
hnode *hd_new_text(hdom *d, const char *s, size_t n);
/* take x out of the tree (with its subtree) */
void   hd_extract(hnode *x);
void   hd_append(hnode *parent, hnode *x);
void   hd_insert_after(hnode *ref, hnode *x);
void   hd_insert_before(hnode *ref, hnode *x);
/* bs4 Tag.insert(i, x) */
void   hd_insert_at(hnode *parent, size_t i, hnode *x);
/* replace x with its children */
void   hd_unwrap(hnode *x);
void   hd_replace(hnode *x, hnode *with);

int    hd_is(const hnode *x, const char *name);
/* the value of an attribute (NULL when absent); n its length */
const char *hd_attr(const hnode *x, const char *name, size_t *n);
int    hd_has_attr(const hnode *x, const char *name);
/* the class attribute holds this class (split at white space) */
int    hd_has_class(const hnode *x, const char *cls);
/* the next node after x in document order inside root's subtree; NULL */
hnode *hd_walk(const hnode *root, const hnode *x);
/* the nearest ancestor (not x) named one of names (NULL-terminated); NULL */
hnode *hd_find_parent(const hnode *x, const char *const *names);
/* the first descendant tag named one of names (NULL: any tag) */
hnode *hd_find(const hnode *x, const char *const *names);
size_t hd_index(const hnode *x);

#endif
