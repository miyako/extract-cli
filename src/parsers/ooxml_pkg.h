/* ooxml_pkg.h - the OOXML package: parts, relationships, budget (internal) */
#ifndef EXTRACT_PARSERS_OOXML_PKG_H
#define EXTRACT_PARSERS_OOXML_PKG_H

#include <stddef.h>
#include <stdint.h>
#include "extract/buf.h"
#include "extract/doc.h"
#include "extract/parser.h"
#include "extract/zip.h"

typedef struct {
    char *id, *type, *target; /* target resolved to a package path */
    char *raw;                /* the Target attribute as written */
    int   external;
} ox_rel;

typedef struct {
    ux_zip               zip;
    ux_doc              *doc;
    const ux_parse_opts *o;
    ux_err              *err;
    size_t               budget; /* remaining decompressed bytes */
    int                  depth;
} ox_pkg;

int  ox_pkg_open(ox_pkg *p, const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err);
/* a part's bytes, charged to the budget; an error when missing */
int  ox_read_part(ox_pkg *p, const char *path, ux_buf *out);
/* target relative to the directory of part, as a package path */
char *ox_resolve(ux_doc *d, const char *part, const char *target);
/* the relationships of part (arena), their count */
size_t ox_read_rels(ox_pkg *p, const char *part, ox_rel **out);
const ox_rel *ox_rel_by_id(const ox_rel *r, size_t n, const char *id);
/* the first internal relationship whose type ends with suffix */
const ox_rel *ox_rel_by_type(const ox_rel *r, size_t n, const char *suffix);
/* the main part from the package relationships, else fallback */
const char *ox_main_part(ox_pkg *p, const char *fallback);
#endif
