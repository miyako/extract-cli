/* tree.h - DoclingDocument-style hierarchy rebuilt from the flat IR (internal) */
#ifndef EXTRACT_SER_TREE_H
#define EXTRACT_SER_TREE_H

#include <stddef.h>
#include "extract/doc.h"

typedef enum { N_TEXT, N_TABLE, N_GROUP, N_PICTURE } ux_node_kind;

typedef struct {
    ux_node_kind    kind;
    const ux_block *b;       /* NULL for groups */
    size_t          idx;     /* index in texts[] / tables[] / groups[] */
    long            parent;  /* node index, -1 = body */
    size_t         *children;
    size_t          n_children, cap_children;
    int             ordered; /* groups: ordered list */
    size_t          ordinal; /* list items: 1-based position in their list */
    int             inline_group; /* groups: an inline group (formatted runs) */
    const ux_span  *span;    /* texts: a run of b's text (inside an inline group) */
    int             caption;      /* texts: the caption of its parent picture */
    int             furniture;    /* in docling's furniture layer */
    int             has_content_group; /* texts: text is the first child, an inline group */
} ux_node;

typedef struct {
    ux_node *nodes;
    size_t   n, cap;
    size_t  *body;
    size_t   n_body, cap_body;
    size_t   n_texts, n_tables, n_groups, n_pictures;
} ux_tree;

int  ux_tree_build(const ux_doc *d, ux_tree *t); /* 0 ok, -1 OOM */
void ux_tree_free(ux_tree *t);
/* "#/texts/3" etc. into buf (>= 32 bytes) */
void ux_tree_ref(const ux_tree *t, size_t node, char *buf, size_t cap);
const char *ux_tree_label(const ux_node *nd);
/* A block whose runs differ: written as an inline group of runs. */
int ux_block_mixed(const ux_block *b);
/* The text, formatting and link of a text node: a run, an item whose
 * content is an inline group (empty text), or a whole block. */
ux_str ux_node_text(const ux_node *nd);
unsigned ux_node_fmt(const ux_node *nd);
int ux_link_safe(const ux_str *h);
ux_str ux_node_href(const ux_node *nd);


/* Map a code fence info string to docling's CodeLanguageLabel value, or
 * NULL when unknown. */
const char *ux_code_language(const char *info, size_t n);
#endif
