/* txt.c - plain text: one paragraph per blank-line separated run.
 * Line breaks inside a paragraph are kept. Offsets refer to the decoded,
 * newline-normalized UTF-8 text. */
#include <string.h>

#include "common.h"

int ux_parse_txt(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    ux_buf t;
    size_t i = 0;
    int rc = ux_text_input(data, len, o, UX_CS_UNKNOWN, doc, &t, err);
    if (rc) return rc;

    while (i < t.n) {
        size_t start, end, ls;
        /* skip blank lines */
        for (;;) {
            ls = i;
            while (i < t.n && (t.p[i] == ' ' || t.p[i] == '\t' || t.p[i] == '\f')) i++;
            if (i < t.n && t.p[i] == '\n') { i++; continue; }
            if (i >= t.n) break;
            i = ls;
            break;
        }
        if (i >= t.n) break;
        start = i;
        end = i;
        while (i < t.n) {
            size_t e = i, k;
            int blank = 1;
            while (e < t.n && t.p[e] != '\n') e++;
            for (k = i; k < e; k++)
                if (!ux_is_space((unsigned char)t.p[k])) { blank = 0; break; }
            if (blank) break;
            end = e;
            i = e < t.n ? e + 1 : e;
        }
        /* trim trailing whitespace of the paragraph */
        while (end > start && ux_is_space((unsigned char)t.p[end - 1])) end--;
        {
            ux_block *b = ux_doc_add_text(doc, UX_PARAGRAPH, 0, t.p + start, end - start);
            if (!b) { ux_buf_free(&t); return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "txt: out of memory"); }
            b->prov.char_start = start;
            b->prov.char_len = end - start;
        }
    }
    ux_buf_free(&t);
    return 0;
}
