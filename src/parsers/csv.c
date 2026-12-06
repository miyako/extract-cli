/* csv.c - RFC 4180 CSV/TSV into one table. The delimiter is sniffed from
 * the first lines (',', ';', '\t', '|'); the first row is the header. */
#include <stdlib.h>
#include <string.h>

#include "common.h"

#define CSV_MAX_COLS 4096

static char sniff_delim(const char *s, size_t n)
{
    static const char cands[] = {',', ';', '\t', '|'};
    size_t counts[4][8], k, line = 0, i;
    int inq = 0, best = 0;
    size_t best_score = 0;
    memset(counts, 0, sizeof counts);
    for (i = 0; i < n && line < 8; i++) {
        char c = s[i];
        if (c == '"') inq = !inq;
        else if (!inq && c == '\n') line++;
        else if (!inq)
            for (k = 0; k < 4; k++)
                if (c == cands[k]) counts[k][line]++;
    }
    if (line < 8 && i == n) line++;
    for (k = 0; k < 4; k++) {
        size_t l, first = counts[k][0], consistent = 1;
        if (!first) continue;
        for (l = 1; l < line && l < 8; l++)
            if (counts[k][l] != first && !(l == line - 1 && counts[k][l] == 0)) consistent = 0;
        if (first * (consistent ? 4 : 1) > best_score) {
            best_score = first * (consistent ? 4 : 1);
            best = (int)k;
        }
    }
    return cands[best];
}

typedef struct {
    size_t *start, *len; /* field ranges into the unescaped buffer */
    size_t  n, cap;
} fields;

static int fields_push(fields *f, size_t s, size_t l)
{
    if (f->n == f->cap) {
        size_t cap = f->cap ? f->cap * 2 : 256;
        size_t *ns = (size_t *)realloc(f->start, cap * sizeof(size_t));
        size_t *nl;
        if (!ns) return 0;
        f->start = ns;
        nl = (size_t *)realloc(f->len, cap * sizeof(size_t));
        if (!nl) return 0;
        f->len = nl;
        f->cap = cap;
    }
    f->start[f->n] = s;
    f->len[f->n] = l;
    f->n++;
    return 1;
}

int ux_parse_csv(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ux_buf t, val;
    fields f;
    size_t *row_w = NULL, nrows = 0, rcap = 0, cols = 0, i = 0, r, c, fi;
    char d;
    int rc = ux_text_input(data, len, o, UX_CS_UNKNOWN, doc, &t, err), oom = 0;
    ux_block *b;
    if (rc) return rc;
    memset(&f, 0, sizeof f);
    ux_buf_init(&val);
    d = sniff_delim(t.p ? t.p : "", t.n);

    while (i < t.n && !oom) {
        size_t w = 0;
        int at_end = 0;
        /* skip completely empty lines */
        if (t.p[i] == '\n') { i++; continue; }
        while (!at_end) {
            size_t vs = val.n;
            if (i < t.n && t.p[i] == '"') {
                i++;
                while (i < t.n) {
                    if (t.p[i] == '"') {
                        if (i + 1 < t.n && t.p[i + 1] == '"') { ux_buf_putc(&val, '"'); i += 2; continue; }
                        i++;
                        break;
                    }
                    ux_buf_putc(&val, t.p[i++]);
                }
                /* garbage after the closing quote is kept literally */
                while (i < t.n && t.p[i] != d && t.p[i] != '\n') ux_buf_putc(&val, t.p[i++]);
            } else {
                while (i < t.n && t.p[i] != d && t.p[i] != '\n') ux_buf_putc(&val, t.p[i++]);
            }
            if (!fields_push(&f, vs, val.n - vs)) { oom = 1; break; }
            w++;
            if (i >= t.n || t.p[i] == '\n') at_end = 1;
            i++;
        }
        if (nrows == rcap) {
            size_t cap = rcap ? rcap * 2 : 64;
            size_t *nw = (size_t *)realloc(row_w, cap * sizeof(size_t));
            if (!nw) { oom = 1; break; }
            row_w = nw;
            rcap = cap;
        }
        row_w[nrows++] = w;
        if (w > cols) cols = w;
    }
    if (val.oom) oom = 1;
    if (cols > CSV_MAX_COLS) {
        ux_doc_warn(doc, UX_E_CAP, 0, "csv: %zu columns truncated to %d", cols, CSV_MAX_COLS);
        cols = CSV_MAX_COLS;
    }
    if (!oom && nrows) {
        b = ux_doc_new_block(doc, UX_TABLE);
        if (!b || !ux_doc_table_alloc(b, doc, nrows, cols)) oom = 1;
        else {
            b->header_rows = 1;
            fi = 0;
            for (r = 0; r < nrows; r++) {
                for (c = 0; c < row_w[r]; c++, fi++) {
                    if (c < cols && f.len[fi]) {
                        b->cells[r * cols + c] = ux_doc_str(doc, val.p + f.start[fi], f.len[fi]);
                        if (!b->cells[r * cols + c].n) oom = 1;
                    }
                }
            }
            b->prov.char_start = 0;
            b->prov.char_len = t.n;
            ux_doc_push(doc, b);
        }
    }
    free(f.start);
    free(f.len);
    free(row_w);
    ux_buf_free(&val);
    ux_buf_free(&t);
    if (oom) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "csv: out of memory");
    return 0;
}
