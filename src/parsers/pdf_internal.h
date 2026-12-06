/* pdf_internal.h - shared declarations of the PDF parser (internal)
 *
 * pdf_obj.c    lexer, objects, xref (tables, streams, repair), filters,
 *              standard security handler
 * pdf_font.c   fonts: encodings, ToUnicode and embedded CMaps, widths
 * pdf_text.c   content-stream interpreter producing positioned glyph runs
 * pdf.c        page tree, layout analysis (lines, blocks, reading order),
 *              headings, lists, furniture removal, the parser entry point
 * pdf_tables.c generated data (glyph list, encodings, standard 14 widths)
 */
#ifndef EXTRACT_PDF_INTERNAL_H
#define EXTRACT_PDF_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "extract/arena.h"
#include "extract/buf.h"
#include "extract/doc.h"
#include "extract/parser.h"

/* ------------------------------------------------------------ tables */

typedef struct {
    const char *name;
    uint32_t    cp;
} ux_pdf_glyph;

typedef struct {
    const char *name;
    const uint16_t (*w)[2]; /* (unicode, width) sorted by unicode */
    size_t n;
    int    ascent, descent;
} ux_pdf_std_font;

extern const ux_pdf_glyph    ux_pdf_agl[];
extern const size_t          ux_pdf_agl_n;
extern const uint16_t        ux_pdf_enc_std[256], ux_pdf_enc_mac[256], ux_pdf_enc_win[256],
                             ux_pdf_enc_pdf[256], ux_pdf_enc_symbol[256], ux_pdf_enc_zapf[256];
extern const ux_pdf_std_font ux_pdf_std_fonts[];

/* ----------------------------------------------------------- objects */

typedef enum {
    PO_NULL,
    PO_BOOL,
    PO_INT,
    PO_REAL,
    PO_STR,
    PO_NAME,
    PO_ARR,
    PO_DICT,
    PO_REF,
    PO_STREAM /* a dictionary plus data */
} pdf_type;

typedef struct pdf_obj pdf_obj;
struct pdf_obj {
    pdf_type t;
    union {
        int       b;
        long long i;
        double    r;
        struct {
            uint8_t *p; /* NUL-terminated (names and strings) */
            size_t   n;
        } s;
        struct {
            pdf_obj **v;
            size_t    n;
        } a;
        struct {
            char    **k; /* keys without the slash */
            pdf_obj **v;
            size_t    n;
        } d;
        struct {
            uint32_t num;
            uint32_t gen;
        } ref;
    } u;
    /* PO_STREAM: u.d is the dictionary */
    size_t   soff, slen; /* raw data in the file */
    uint32_t onum, ogen; /* owning object, for decryption */
};

typedef struct {
    uint8_t  type; /* 0 free/unknown, 1 at offset, 2 in object stream */
    uint32_t gen;  /* type 2: index in the stream */
    uint64_t off;  /* type 1: byte offset; type 2: stream object number */
} pdf_xent;

enum { PDF_CRYPT_NONE, PDF_CRYPT_RC4, PDF_CRYPT_AESV2, PDF_CRYPT_AESV3 };

typedef struct pdf {
    const uint8_t *data;
    size_t         len;
    ux_arena       arena; /* objects; freed with the parser */
    pdf_xent      *x;
    size_t         nx;
    pdf_obj      **cache;
    uint8_t       *busy;   /* object being loaded: cycle guard */
    pdf_obj       *trailer;
    int            repaired;
    int            max_depth;
    size_t         budget; /* remaining bytes stream decoding may produce */
    /* standard security handler */
    int            crypt_r;
    int            stm_method, str_method;
    uint8_t        key[32];
    size_t         keylen;
    uint32_t       encrypt_num; /* the Encrypt dictionary is never decrypted */
    /* fonts loaded so far, keyed by their dictionary */
    struct pdf_fcache {
        pdf_obj         *dict;
        struct pdf_font *font;
    } *fonts;
    size_t         nfonts, capfonts;
} pdf;

int      pdf_open(pdf *p, const uint8_t *data, size_t len, const ux_parse_opts *o, ux_err *err);
void     pdf_close(pdf *p);
pdf_obj *pdf_get(pdf *p, uint32_t num);           /* NULL if absent */
pdf_obj *pdf_res(pdf *p, pdf_obj *o);             /* follow references */
pdf_obj *pdf_dget(pdf *p, pdf_obj *dict, const char *key); /* resolved */
pdf_obj *pdf_dget_raw(pdf_obj *dict, const char *key);     /* unresolved */
int      pdf_is_name(const pdf_obj *o, const char *name);
int      pdf_num(const pdf_obj *o, double *v);   /* 1 if a number */
long long pdf_int_or(pdf *p, pdf_obj *o, long long dflt);
double   pdf_num_or(pdf *p, pdf_obj *o, double dflt);
/* Decode a stream through its filters (and decryption). Returns 0, or an
 * error code with whatever could be decoded left in out. */
int      pdf_stream(pdf *p, pdf_obj *stream, ux_buf *out);

/* lexer, also used for content streams and CMaps */
typedef struct {
    const uint8_t *s;
    size_t         n, pos;
} pdf_lex;

enum { PT_EOF, PT_OBJ, PT_KW };
typedef struct {
    int         kind;
    pdf_obj    *obj; /* PT_OBJ */
    const char *kw;  /* PT_KW, not NUL-terminated */
    size_t      kwn;
} pdf_tok;

/* refs: recognise "n g R" (object syntax); off in content streams */
int  pdf_lex_next(pdf_lex *l, ux_arena *a, int depth, int refs, pdf_tok *t);
void pdf_lex_skip_ws(pdf_lex *l);
/* Skip inline image data after the ID operator. */
void pdf_lex_skip_inline_image(pdf_lex *l);

/* ------------------------------------------------------------- fonts */

typedef struct {
    uint32_t lo, hi;   /* source code range */
    uint8_t  nbytes;   /* code length */
} pdf_cspace;

typedef struct {
    uint32_t lo, hi;   /* code range */
    uint32_t dst;      /* first destination (CID or code point) */
    uint32_t *seq;     /* bfchar with several code points, else NULL */
    uint8_t  nseq;
} pdf_cmap_range;

typedef struct {
    pdf_cspace     *cs;
    size_t          ncs;
    pdf_cmap_range *r;  /* sorted by lo after loading */
    size_t          nr, cap;
} pdf_cmap;

typedef struct {
    uint32_t lo, hi;
    double   w;
} pdf_wrange;

typedef struct pdf_font {
    int        composite;   /* Type0 */
    int        type3;
    int        vertical;
    double     fm[6];       /* glyph space -> text space (FontMatrix) */
    /* simple fonts */
    uint32_t   uni[256];    /* code -> unicode, 0 = unknown */
    double     w[256];      /* widths in glyph units, < 0 = missing */
    double     missing_w;
    /* composite fonts */
    pdf_cmap   enc;         /* code -> CID (empty: Identity, 2 bytes) */
    int        enc_identity;
    int        enc_unicode; /* UCS-2/UTF-16 predefined CMap: code is unicode */
    pdf_wrange *cw;
    size_t     ncw;
    double     dw;
    /* both */
    pdf_cmap   tounicode;
    int        has_tounicode;
    double     ascent, descent; /* glyph units */
    int        bold, italic, mono;
    char       name[64];
} pdf_font;

/* Load (or return the cached) font for a font dictionary. Never NULL
 * unless out of memory; broken fonts fall back to Helvetica. */
pdf_font *pdf_font_load(pdf *p, pdf_obj *fontdict);
/* Read the next character code from s; returns bytes consumed (>= 1). */
size_t    pdf_font_code(const pdf_font *f, const uint8_t *s, size_t n, uint32_t *code);
/* Append the code's text (UTF-8) to out; returns 0 if it has none. */
int       pdf_font_text(const pdf_font *f, uint32_t code, ux_buf *out);
double    pdf_font_width(const pdf_font *f, uint32_t code); /* glyph units / 1000 */
uint32_t  pdf_glyph_unicode(const char *name);

/* --------------------------------------------------------- text runs */

typedef struct {
    double   x0, y0, x1, y1; /* bounding box in page space (PDF units) */
    double   size;           /* effective font size */
    double   base;           /* baseline y (x for vertical text) */
    double   dir_x, dir_y;   /* writing direction, unit vector */
    size_t   off, n;         /* UTF-8 text in the run buffer */
    int      bold, italic, mono;
    int      sp;             /* an explicit space preceded this run */
    int      form;           /* form XObject invocation (0 = page content) */
    int      seq;            /* order in the content stream */
    int      table;          /* taken by a table (1 + its index on the page) */
} pdf_run;

typedef struct {
    pdf_run *v;
    size_t   n, cap;
    ux_buf   text;
    double  (*img)[4];       /* boxes of images drawn (x0, y0, x1, y1) */
    size_t   nimg, capimg;
    double  (*form)[4];      /* box of each form invocation, index = run.form */
    size_t   nform, capform;
    size_t   dropped;        /* glyphs outside the page or not horizontal */
    double  (*rule)[4];      /* horizontal or vertical lines drawn (x0, y0, x1, y1), x0 <= x1, y0 <= y1 */
    size_t   nrule, caprule;
} pdf_runs;

typedef struct {
    double llx, lly, urx, ury; /* crop box */
    int    rotate;             /* 0, 90, 180, 270 */
} pdf_pagebox;

/* --------------------------------------------------------- tables */

typedef struct {
    size_t    page;
    double    x0, y0, x1, y1;  /* page space */
    size_t    rows, cols, header_rows;
    size_t   *off, *len;       /* rows*cols: cell text in the list's buffer */
    ux_range *merges;
    size_t    n_merges;
} pdf_table;

typedef struct {
    pdf_table *v;
    size_t     n, cap;
    ux_buf     text;
} pdf_tablelist;

/* Text from off to the end in visual order: put a mostly right-to-left
 * line in logical order (pdf.c). Returns 1 if it was converted. */
int  pdf_bidi_line(ux_buf *text, size_t off);

/* Find tables drawn with rules on one page: their cells take the runs
 * inside them (run.table is set). Returns -1 when memory runs out. */
int  pdf_find_tables(pdf_runs *R, size_t page, pdf_tablelist *out);
void pdf_tables_free(pdf_tablelist *t);

/* --------------------------------------------------------- annotations */

enum { PDF_FIELD_TEXT = 1, PDF_FIELD_CHECK = 2 };

typedef struct {
    size_t page;
    double x0, y0, x1, y1;   /* page space, as runs */
    int    type;             /* PDF_FIELD_* */
    int    on;               /* a check box or radio button that is selected */
    size_t off, len;         /* the value (text fields), in pdf_annots.text */
    size_t ooff, olen;       /* docling's orig: the value, or "/" and the state name */
    size_t key;              /* the line that names it, (size_t)-1 for none */
} pdf_widget;

typedef struct {
    size_t page;
    double x0, y0, x1, y1;
    size_t off, len;         /* the URI, in pdf_annots.text */
} pdf_link;

typedef struct {
    pdf_widget *w;
    size_t      nw, capw;
    pdf_link   *l;
    size_t      nl, capl;
    ux_buf      text;
} pdf_annots;

/* The form field widgets (text, check box, radio button, choice) and URI
 * links of a page, in the space pdf_page_runs gives the page's text.
 * 0, or UX_E_NOMEM. */
int  pdf_page_annots(pdf *p, pdf_obj *page, const pdf_pagebox *box, size_t pageno, pdf_annots *out);
void pdf_annots_free(pdf_annots *a);
/* A PDF text string (PDFDocEncoding, UTF-16BE or UTF-8 with a BOM) as UTF-8. */
void pdf_text_string(const pdf_obj *s, ux_buf *out);

/* Interpret a page's content streams (and form XObjects) into runs:
 * one run per glyph or per space-free fragment. */
int pdf_page_runs(pdf *p, pdf_obj *page, pdf_obj *resources, const pdf_pagebox *box,
                  pdf_runs *out, ux_doc *doc, size_t pageno);

#endif
