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


/* Map a code fence info string to docling's CodeLanguageLabel value, or
 * NULL when unknown. */
const char *ux_code_language(const char *info, size_t n);
#endif
