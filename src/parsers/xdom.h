/* xdom.h - a read-only element tree over the XML pull parser (internal).
 *
 * Node 0 is the document; elements follow in document order. Names and
 * attributes point into the parsed text, which the tree keeps until
 * xd_free. Each element keeps the character data directly inside it,
 * concatenated (what an a:t or c:v holds). */
#ifndef EXTRACT_PARSERS_XDOM_H
#define EXTRACT_PARSERS_XDOM_H

#include <stddef.h>
#include "extract/buf.h"
#include "extract/xml.h"

typedef struct {
    const char *name, *qname, *attrs;
    size_t      nl, qnl, al;
    size_t      text, tn;  /* character data: offset and length in xdom.text */
    int         parent, child, last, next; /* -1 for none */
} xd_node;

typedef struct {
    ux_xml   x;
    xd_node *n;
    size_t   count, cap;
    ux_buf   text;
    int      oom, truncated;
} xdom;

/* 0, or UX_E_NOMEM. Stops at max_nodes elements (truncated is set) and at
 * the first malformed markup (what came before is kept). */
int  xd_parse(xdom *d, const char *s, size_t n, size_t max_nodes);
void xd_free(xdom *d);
int  xd_is(const xdom *d, int i, const char *local);
/* the first child (next sibling) with this local name, any with NULL; -1 */
int  xd_child(const xdom *d, int i, const char *local);
int  xd_next(const xdom *d, int i, const char *local);
/* follow child steps "a/b/c" by local name; -1 if one is missing */
int  xd_path(const xdom *d, int i, const char *path);
/* the first descendant with this local name, in document order; -1 */
int  xd_desc(const xdom *d, int i, const char *local);
/* the next element after i in document order inside root's subtree; -1 */
int  xd_walk(const xdom *d, int root, int i);
int  xd_attr(const xdom *d, int i, const char *local, ux_buf *out);
int  xd_pattr(const xdom *d, int i, const char *local, ux_buf *out);
/* an attribute by its qualified name ("xmlns:w") */
int  xd_qattr(const xdom *d, int i, const char *qname, ux_buf *out);
/* an integer attribute: 1 and *v when present and a valid integer */
int  xd_long(const xdom *d, int i, const char *local, ux_buf *tmp, long long *v);
const char *xd_text(const xdom *d, int i, size_t *n);
/* the qualified-name prefix of i ("" for none) */
size_t xd_prefix(const xdom *d, int i, const char **p);

#endif
