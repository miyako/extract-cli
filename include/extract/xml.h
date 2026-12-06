/* xml.h - small non-validating XML pull parser.
 * DTDs are skipped and never expanded (no external or custom entities), so
 * entity-expansion and XXE attacks do not apply. Names are matched by local
 * name; namespace prefixes are available but not resolved. */
#ifndef EXTRACT_XML_H
#define EXTRACT_XML_H

#include <stddef.h>
#include "buf.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { UX_XML_EOF = 0, UX_XML_START, UX_XML_END, UX_XML_TEXT, UX_XML_ERROR };

typedef struct {
    const char *s;
    size_t      n, pos;
    int         depth, max_depth;
    /* current event */
    const char *name;   /* local name (after any prefix) */
    size_t      name_len;
    const char *qname;  /* full name with prefix */
    size_t      qname_len;
    const char *attrs;  /* raw attribute text of a start tag */
    size_t      attrs_len;
    int         empty;  /* start tag was self-closing; END follows */
    ux_buf      text;   /* decoded character data of a TEXT event */
    int         pending_end;
    ux_buf      decoded; /* backing store when the input was not UTF-8 */
} ux_xml;

/* Input is converted to UTF-8 if it carries a UTF-16 BOM or declaration. */
void ux_xml_init(ux_xml *x, const char *s, size_t n, int max_depth);
void ux_xml_free(ux_xml *x);
int  ux_xml_next(ux_xml *x);
/* Local-name test for the current START/END event. */
int  ux_xml_is(const ux_xml *x, const char *local);
/* Attribute lookup by local name; the decoded value is written to out
 * (reset first). Returns 1 if present. */
int  ux_xml_attr(const ux_xml *x, const char *local, ux_buf *out);
/* Like ux_xml_attr but matches the qualified name exactly (e.g. "r:id"). */
int  ux_xml_qattr(const ux_xml *x, const char *qname, ux_buf *out);
/* Attribute with this local name that carries a namespace prefix (r:id). */
int  ux_xml_pattr(const ux_xml *x, const char *local, ux_buf *out);
/* Skip the subtree of the current START element (no-op if it was empty). */
void ux_xml_skip(ux_xml *x);

#ifdef __cplusplus
}
#endif
#endif
