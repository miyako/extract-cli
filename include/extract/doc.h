/* doc.h - the intermediate document representation (IR)
 *
 * A flat list of blocks in reading order. Serializers rebuild the
 * DoclingDocument hierarchy (groups for lists, $ref pointers) from it.
 * Every pointer inside a ux_doc is owned by the document's arena.
 */
#ifndef EXTRACT_DOC_H
#define EXTRACT_DOC_H

#include <stddef.h>
#include <stdint.h>
#include "arena.h"
#include "diag.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UX_NOPOS ((size_t)-1)

typedef enum {
    UX_HEADING,   /* level 1..6; level 1 maps to docling "title"       */
    UX_PARAGRAPH,
    UX_LIST_ITEM, /* level = depth (0-based), ordered, list_id groups  */
    UX_TABLE,
    UX_CODE,
    UX_QUOTE,
    UX_PAGEBREAK, /* page / slide / sheet boundary                     */
    UX_PICTURE    /* an image or figure; no text of its own            */
} ux_kind;

typedef struct {
    size_t page;       /* 1-based page/slide/sheet, 0 = unknown */
    size_t char_start; /* byte offset into the decoded source, UX_NOPOS */
    size_t char_len;
    int    has_bbox;   /* l, t, r, b are set (paged formats) */
    double l, t, r, b; /* bounding box, PDF units, origin bottom-left */
} ux_prov;

typedef struct {
    const char *p; /* UTF-8, NUL-terminated for convenience */
    size_t      n;
} ux_str;

typedef struct ux_block {
    ux_kind  kind;
    int      level;
    int      ordered;     /* list item: 1 = numbered            */
    unsigned list_id;     /* list item: items sharing an id form one list */
    ux_str   text;        /* heading/paragraph/list item/code/quote */
    ux_str   lang;        /* code block info string, may be empty */
    ux_str  *cells;       /* table: rows*cols, row-major; empty = {"",0} */
    size_t   rows, cols;
    size_t   header_rows; /* table: leading rows that are column headers */
    ux_prov  prov;
    struct ux_block *next;
} ux_block;

typedef struct {
    const char *format;   /* registry name: "txt", "md", ... */
    const char *mimetype;
    const char *charset;  /* charset used to decode, NULL if n/a */
    ux_block   *head, *tail;
    size_t      n_blocks;
    size_t      n_pages;  /* 0 if the format has no pages */
    double     *page_w, *page_h; /* n_pages sizes in PDF units, or NULL */
    ux_warning *warnings;
    size_t      n_warnings, cap_warnings;
    unsigned    next_list_id;
    ux_arena    arena;
} ux_doc;

void      ux_doc_init(ux_doc *d, size_t arena_limit);
void      ux_doc_free(ux_doc *d);
ux_block *ux_doc_new_block(ux_doc *d, ux_kind kind); /* zeroed, prov unknown */
void      ux_doc_push(ux_doc *d, ux_block *b);
/* Allocate a block holding a copy of text and push it. NULL on OOM. */
ux_block *ux_doc_add_text(ux_doc *d, ux_kind kind, int level,
                          const char *text, size_t n);
ux_str    ux_doc_str(ux_doc *d, const char *s, size_t n);
int       ux_doc_table_alloc(ux_block *b, ux_doc *d, size_t rows, size_t cols);
unsigned  ux_doc_new_list(ux_doc *d);
void      ux_doc_warn(ux_doc *d, ux_code code, size_t page, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 4, 5)))
#endif
    ;

#ifdef __cplusplus
}
#endif
#endif
