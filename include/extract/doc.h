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
#include "buf.h"
#include "diag.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UX_NOPOS ((size_t)-1)

typedef enum {
    UX_HEADING,   /* level 1..6; level 1 maps to docling "title"       */
    UX_PARAGRAPH, /* level 1: docling's "paragraph" label (slides), 2 an unchecked
                   * and 3 a checked checkbox, 4 a footnote, 5 a caption (with
                   * doc->tree: of the picture it is under, or of the table
                   * naming it), 6 a form field's key ("field_key"), 7 its value
                   * ("field_value"; ordered: kind "fillable"), else "text" */
    UX_LIST_ITEM, /* level = depth (0-based), ordered, list_id groups  */
    UX_TABLE,
    UX_CODE,
    UX_QUOTE,
    UX_PAGEBREAK, /* page / slide / sheet boundary                     */
    UX_PICTURE,   /* an image or figure; text is its caption, a child text,
                   * or with level 1 a text just before it (charts); level 2:
                   * alone in a rich cell, the cell refers to it directly */
    UX_SECTION,   /* starts docling's group for a sheet (level 0) or a slide
                   * (level 1, "chapter"): text is its name; the blocks up to
                   * the next section are in it. ordered: the group lists its
                   * items by their provenance top (stable), as docling sorts
                   * a sheet; the blocks stay in the order they were added */
    UX_GROUP,     /* with doc->tree: a docling group, level its label
                   * (UX_GROUP_*), text its name */
    UX_FORMULA,   /* an equation (LaTeX) */
    UX_KIND_COUNT
} ux_kind;

/* table cell flags (ux_block.cell_flags) */
#define UX_CELL_COL_HEADER  1
#define UX_CELL_ROW_HEADER  2
#define UX_CELL_ROW_SECTION 4

/* docling's content layers */
#define UX_LAYER_BODY      0
#define UX_LAYER_FURNITURE 1 /* page chrome: HTML before the first heading, slide footers */
#define UX_LAYER_NOTES     2 /* speaker notes, comments */
#define UX_LAYER_INVISIBLE 3 /* hidden slides, sheets and shapes */

#define UX_SECTION_SHEET 0
#define UX_SECTION_SLIDE 1
#define UX_SECTION_COMMENT 2
/* UX_GROUP labels */
#define UX_GROUP_SECTION 0
#define UX_GROUP_LIST    1
#define UX_GROUP_INLINE  2
#define UX_GROUP_COMMENT 3 /* "comment_section" */
#define UX_GROUP_PICTURE 4 /* "picture_area" */
#define UX_GROUP_OTHER   5 /* "unspecified" */
#define UX_GROUP_FIELD_REGION 6 /* "field_region": form fields (docling's field_regions) */
#define UX_GROUP_FIELD_ITEM   7 /* "field_item": one field, its key and value (field_items) */ /* docling's "comment_section": the comments on one cell or of one slide comment */

typedef struct {
    size_t page;       /* 1-based page/slide/sheet, 0 = unknown */
    size_t char_start; /* byte offset into the decoded source, UX_NOPOS */
    size_t char_len;
    int    has_bbox;   /* l, t, r, b are set (paged formats) */
    double l, t, r, b; /* bounding box, PDF units, origin bottom-left */
    int    topleft;    /* the box has its origin top-left: 1 sheet cell units
                        * (only a chart caption has a charspan), 2 slide EMU */
} ux_prov;

typedef struct {
    const char *p; /* UTF-8, NUL-terminated for convenience */
    size_t      n;
} ux_str;

/* a range of table slots, 0-based and inclusive */
typedef struct {
    size_t r0, c0, r1, c1;
} ux_range;

/* inline formatting of a run of text (docling's Formatting, plus code) */
enum {
    UX_F_BOLD      = 1,
    UX_F_ITALIC    = 2,
    UX_F_UNDERLINE = 4,
    UX_F_STRIKE    = 8,
    UX_F_SUB       = 16,
    UX_F_SUP       = 32,
    UX_F_CODE      = 64, /* inline code */
    UX_F_FMT       = 128 /* docling stores a formatting, even with nothing set */
};

/* A run of a block's text with one formatting and link. When a block has
 * spans they cover its text exactly, in order, and differ from their
 * neighbours; a block without spans is plain text. */
typedef struct {
    size_t   start, len; /* bytes of the block text */
    unsigned fmt;        /* UX_F_* */
    ux_str   href;       /* normalized link target, n == 0 for none */
} ux_span;

typedef struct ux_block {
    ux_kind  kind;
    int      level;
    int      ordered;     /* list item: 1 = numbered            */
    unsigned list_id;     /* list item: items sharing an id form one list */
    ux_str   marker;      /* list item: its marker as the source shows it ("a)",
                           * "" for a bullet); p NULL: "-" or the number. An
                           * item with a marker stays in its list when it
                           * switches between bullets and numbers. */
    ux_str   text;        /* heading/paragraph/list item/code/quote */
    ux_span *spans;       /* inline formatting, NULL when plain */
    size_t   n_spans;
    ux_str   lang;        /* code block info string, may be empty */
    ux_str  *cells;       /* table: rows*cols, row-major; empty = {"",0} */
    size_t   rows, cols;
    size_t   header_rows; /* table: leading rows that are column headers */
    size_t   header_cols; /* table: leading columns that are row headers (below header_rows) */
    /* table: merged cells, one cell spanning its slots (cells repeat its
     * text in every slot). Ranges that overlap an earlier one are ignored. */
    ux_range *merges;
    size_t   n_merges;
    int      sparse;      /* table: docling lists no empty plain cell in table_cells */
    unsigned char *absent; /* table: rows*cols or NULL, 1 where no cell covers the
                            * slot (docling-core fills it with an empty cell) */
    /* picture: docling's meta. desc is its description (alt text), cls its
     * classification (a class_name such as "bar_chart", NULL for none), and
     * cells/rows/cols/header_* the data of a chart (tabular_chart). */
    ux_str   desc;
    const char *cls;
    /* table: rows*cols, the blocks of a cell with more than plain text
     * (docling's rich cell), NULL for a plain cell; NULL when there are none.
     * A merged cell repeats the same chain in every slot it covers. */
    struct ux_block **rich;
    /* table: rows*cols or NULL, the UX_CELL_* flags of the cell at each slot
     * (NULL: header_rows and header_cols say) */
    unsigned char *cell_flags;
    /* table: rows*cols or NULL, the name of a rich cell's group at its slots
     * (p NULL: docling's default from where the cell is) */
    ux_str  *rich_names;
    /* with doc->tree: a table's caption, a caption block (UX_PARAGRAPH level 5) */
    const struct ux_block *caption;
    /* docling's orig when it differs from the text (p NULL: the text) */
    ux_str   orig;
    ux_prov  prov;
    int      layer;       /* docling's content layer, UX_LAYER_*: only the body is in md/text/html */
    const struct ux_block *target; /* a comment: the item it is about (its first node:
                                    * a chart's caption before the chart) */
    /* with doc->tree, a comment group: the items it is about (their text nodes) */
    const struct ux_block **targets;
    size_t   n_targets;
    /* with doc->tree: the block whose node this one's goes under (a group,
     * heading, title, text or list item), NULL for the body or the cell.
     * Without doc->tree only groups (UX_GROUP) and blocks naming a parent
     * are placed this way: form fields in an otherwise flat document. */
    const struct ux_block *parent;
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
    int         tree;     /* blocks name their parent (docling's hierarchy as is):
                           * no lists, sections or captions are inferred */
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

/* Rich text under construction: text plus formatted runs. */
typedef struct {
    char    *text;
    size_t   n, cap;
    struct ux_rich_run {
        size_t   start, len, href_off, href_len;
        unsigned fmt;
    } *runs;
    size_t   n_runs, cap_runs;
    char    *hrefs;          /* link targets, as given */
    size_t   n_hrefs, cap_hrefs;
    int      oom;
} ux_rich;

void ux_rich_init(ux_rich *r);
void ux_rich_free(ux_rich *r);
void ux_rich_reset(ux_rich *r);
/* Append text with a formatting and an optional link (href NULL or hn 0). */
void ux_rich_put(ux_rich *r, const char *s, size_t n, unsigned fmt, const char *href, size_t hn);
/* Append everything of another builder. */
void ux_rich_append(ux_rich *r, const ux_rich *src);

/* Whitespace handling of ux_doc_add_rich (ASCII white space): */
#define UX_RICH_TRIM     1 /* trim both ends */
#define UX_RICH_COLLAPSE 2 /* runs of white space become one space (implies trim) */
#define UX_RICH_FLAT     4 /* tabs and line breaks become spaces */
#define UX_RICH_UNIFORM  8 /* keep formatting only where it is the same for all the text */
#define UX_RICH_KEEP_NL 16 /* with COLLAPSE: line breaks stay, white space around them goes */
/* Push a block from rich text; links are normalized as docling stores
 * them. Returns NULL when the text is empty after the white space rules
 * (nothing is pushed) or on OOM. */
ux_block *ux_doc_add_rich(ux_doc *d, ux_kind kind, int level, const ux_rich *r, int ws);
/* replace the text of b with r (same white-space rules); -1 if r is empty or memory runs out */
int ux_block_set_rich(ux_doc *d, ux_block *b, const ux_rich *r, int ws);
/* Normalize a link target the way docling-core's AnyUrl | Path field does. */
void ux_url_normalize(ux_buf *out, const char *s, size_t n);
int       ux_doc_table_alloc(ux_block *b, ux_doc *d, size_t rows, size_t cols);
/* allocate b->rich, all NULL; 0 on OOM */
int       ux_doc_table_rich(ux_block *b, ux_doc *d);
/* Detach the blocks pushed after mark (NULL: all of them) and return them
 * as a chain linked by next, NULL if there are none. */
ux_block *ux_doc_cut(ux_doc *d, ux_block *mark);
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
