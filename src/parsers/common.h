/* common.h - helpers shared by text-based parsers (internal) */
#ifndef EXTRACT_PARSERS_COMMON_H
#define EXTRACT_PARSERS_COMMON_H

#include <stddef.h>
#include "extract/buf.h"
#include "extract/doc.h"
#include "extract/parser.h"

/* Decode input to UTF-8 with CRLF/CR normalized to LF. Records the charset
 * name on the doc. Returns 0 or an error code. */
int ux_text_input(const uint8_t *data, size_t len, const ux_parse_opts *o,
                  ux_charset forced, ux_doc *doc, ux_buf *out, ux_err *err);

/* Collapse runs of ASCII whitespace to one space and trim both ends,
 * appending to out. */
void ux_collapse_ws(ux_buf *out, const char *s, size_t n);

int ux_is_space(int c);

/* docling's detect_code_language on the content of a code block: the
 * CodeLanguageLabel value ("Python"), NULL for unknown */
const char *ux_detect_code_language(const char *s, size_t n);

/* Decode one character reference starting at s[0]=='&'. On success append
 * the UTF-8 and return bytes consumed; return 0 if not a valid reference. */
size_t ux_entity_decode(const char *s, size_t n, ux_buf *out);
#endif
