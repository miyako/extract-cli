/* office.h - helpers shared by the OOXML and legacy Office parsers (internal) */
#ifndef EXTRACT_PARSERS_OFFICE_H
#define EXTRACT_PARSERS_OFFICE_H

#include <stddef.h>
#include "extract/doc.h"

/* Number format kind: 0 number, 1 date, 2 time, 3 date and time. code may
 * be NULL for built-in formats, which are then looked up by id. */
int  ux_xlsx_fmt_kind(int id, const char *code);
void ux_excel_date(char *out, size_t cap, double serial, int kind, int date1904);
void ux_format_number(char *out, size_t cap, double v);
/* One table per connected region of non-empty cells, in reading order. */
int  ux_emit_regions(ux_doc *d, const ux_str *cells, size_t rows, size_t cols, size_t stride);
#endif
