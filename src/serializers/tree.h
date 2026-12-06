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
    int             cap_used;     /* captions: some table or picture names it */
    int             layer;        /* docling's content layer (UX_LAYER_*) */
    int             has_content_group; /* texts: text is the first child, an inline group */
    int             rich_cell;    /* groups: the content of a table cell */
    size_t          cell_r, cell_c; /* rich_cell: the cell's first slot */
    size_t          cell_rs, cell_cs; /* rich_cell: the rows and columns it spans */
    size_t          cell_tables;  /* rich_cell: tables made so far, its own and those in earlier cells included */
    long           *cell_groups;  /* tables with rich cells: rows*cols group nodes, -1 for plain cells */
    size_t         *comments;     /* the comment texts about this item */
    size_t          n_comments, cap_comments;
    long           *merge_of;     /* tables with merges: rows*cols indexes into b->merges, -1 */
    size_t          cap_node;     /* tables: their caption's node + 1, 0 for none */
    const ux_block *section;      /* groups: the UX_SECTION block of a sheet or slide group */
    int             field;        /* groups: 1 a field region, 2 a field item (their own arrays) */
} ux_node;

typedef struct {
    ux_node *nodes;
    size_t   n, cap;
    size_t  *body;
    size_t   n_body, cap_body;
    size_t   n_texts, n_tables, n_groups, n_pictures, n_fregions, n_fitems;
    /* doc->tree: the node of each block, a hash by block address */
    int      explicit_tree;
    struct ux_tree_slot { const ux_block *b; long node; } *map;
    size_t   map_n, map_cap;
} ux_tree;

/* a list group (docling's "list") */
int ux_node_is_list(const ux_node *nd);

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
/* the caption node of a table or picture, NULL for none */
const ux_node *ux_node_caption(const ux_tree *t, const ux_node *nd);
ux_str ux_node_href(const ux_node *nd);


/* Map a code fence info string to docling's CodeLanguageLabel value, or
 * NULL when unknown. */
const char *ux_code_language(const char *info, size_t n);
/* The cell at a table slot: its first slot and its span (a rich cell or a
 * merged range). 1 when (r, c) is that first slot. */
int ux_table_cell(const ux_tree *t, size_t table, size_t r, size_t c, size_t *r0, size_t *c0, size_t *rs, size_t *cs);
/* A table slot's rich-cell group node, or -1 for a plain cell. */
long ux_tree_cell_group(const ux_tree *t, size_t table, size_t r, size_t c);
#endif
