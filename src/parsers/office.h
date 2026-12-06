/* office.h - helpers shared by the OOXML and legacy Office parsers (internal) */
#ifndef EXTRACT_PARSERS_OFFICE_H
#define EXTRACT_PARSERS_OFFICE_H

#include <stddef.h>
#include "extract/doc.h"

/* The format code of a built-in number format id ("General" if unknown). */
const char *ux_excel_builtin_format(int id);
/* A numeric cell as docling shows it: openpyxl's value under the format
 * (a datetime, time or timedelta for date formats), then docling's
 * _format_excel_value. text is the value as stored, which makes it an int
 * or a float; NULL when there is none (an integral v is then an int). */
void ux_excel_value(char *out, size_t cap, const char *text, size_t tn, double v, const char *fmt, int date1904);
/* The tables of a sheet as docling finds them: a flood fill from each cell
 * with a value over the cells with values and the merged ranges, one table
 * per bounding box. cells hold the values only (merged ranges are applied
 * here); a merged title row over a header row becomes a text. */
/* an image placed in a cell (Excel's "Place in Cell" or IMAGE()) */
typedef struct {
    size_t r, c;
    ux_str alt; /* its alternative text */
} ux_cellpic;
/* page (1-based, 0 = none) sets the provenance of the tables: sheet cells,
 * top-left origin. Cells with an image become rich cells with a picture. */
int  ux_emit_regions(ux_doc *d, const ux_str *cells, size_t rows, size_t cols, size_t stride,
                     const ux_range *merges, size_t n_merges, const ux_cellpic *pics, size_t n_pics, size_t page);
/* Read a DrawingML chart part into the picture pic: the title is its caption
 * (text), the kind of its first plot the classification (cls) and the
 * cached series the chart data (cells). 0 or UX_E_NOMEM. */
int  ux_chart_read(ux_doc *d, const char *xml, size_t n, ux_block *pic);
/* the same, the numbers of numeric caches as Python's str(float(v)) when py_num */
int  ux_chart_read_py(ux_doc *d, const char *xml, size_t n, ux_block *pic, int py_num);
/* s (n bytes) as docling's _chart_cell_text writes a number: str(int) when it
 * is integral, else repr(float); 0 when s is NULL or not a number */
size_t ux_py_number(const char *s, size_t n, char *out, size_t cap);
#endif
