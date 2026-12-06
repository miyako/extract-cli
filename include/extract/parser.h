/* parser.h - parser interface and format registry */
#ifndef EXTRACT_PARSER_H
#define EXTRACT_PARSER_H

#include <stddef.h>
#include <stdint.h>
#include "doc.h"
#include "utf.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *password;  /* encrypted formats (unused by P0 parsers) */
    ux_charset  charset;   /* override for text formats; UNKNOWN = auto */
    size_t      max_bytes; /* reject larger input; 0 = unlimited */
    int         max_depth; /* nesting cap for containers/markup */
    int         html_fragment; /* HTML inside another document (an e-mail
                                  body): no <title>, no furniture layer */
} ux_parse_opts;

void ux_parse_opts_default(ux_parse_opts *o);

typedef int (*ux_parse_fn)(const uint8_t *data, size_t len,
                           const ux_parse_opts *o, ux_doc *doc, ux_err *err);

typedef struct {
    const char        *name;     /* "html"                         */
    const char        *mimetype; /* "text/html"                    */
    const char *const *exts;     /* {"html","htm",NULL}            */
    ux_parse_fn        parse;    /* NULL = detected, not supported */
    const char        *summary;
} ux_format;

/* All known formats, terminated by a {NULL} entry. */
const ux_format *ux_formats(void);
const ux_format *ux_format_by_name(const char *name);

/* Detect the format of data. ext (without dot, may be NULL) is used only
 * as a tiebreaker for text formats. Never returns NULL for len > 0 text;
 * returns NULL for unrecognized binary data. */
const ux_format *ux_detect(const uint8_t *data, size_t len, const char *ext);

/* Detect (unless forced) and parse. Sets doc->format/mimetype. */
int ux_parse(const uint8_t *data, size_t len, const char *ext,
             const ux_format *forced, const ux_parse_opts *o,
             ux_doc *doc, ux_err *err);

/* Parser entry points */
int ux_parse_txt(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_md(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_html(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_csv(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_docx(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_xlsx(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_pptx(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_pdf(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_doc(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_xls(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_ppt(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_msg(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_eml(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_rtf(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);
int ux_parse_mhtml(const uint8_t *, size_t, const ux_parse_opts *, ux_doc *, ux_err *);

#ifdef __cplusplus
}
#endif
#endif
