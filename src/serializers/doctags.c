#include <string.h>
#include <stdio.h>

#include "extract/serializer.h"
#include "extract/utf.h"

static void escaped_text(ux_buf *out, const ux_str *s)
{
    size_t i = 0;
    while (s && s->p && i < s->n) {
        unsigned char c = (unsigned char)s->p[i];
        if (c == '&') ux_buf_puts(out, "&amp;");
        else if (c == '<') ux_buf_puts(out, "&lt;");
        else if (c == '>') ux_buf_puts(out, "&gt;");
        else if (c < 0x20 && c != '\n' && c != '\t' && c != '\r') ux_utf8_put(out, UX_REPLACEMENT);
        else if (c >= 0x80) {
            uint32_t cp;
            size_t n = ux_utf8_next((const uint8_t *)s->p + i, s->n - i, &cp);
            if (cp == UX_REPLACEMENT && n == 1) ux_utf8_put(out, UX_REPLACEMENT);
            else ux_buf_put(out, s->p + i, n);
            i += n - 1;
        } else ux_buf_putc(out, c);
        i++;
    }
}

static void tag(ux_buf *out, const char *name, const ux_str *text)
{
    ux_buf_putc(out, '<');
    ux_buf_puts(out, name);
    ux_buf_putc(out, '>');
    escaped_text(out, text);
    ux_buf_puts(out, "</");
    ux_buf_puts(out, name);
    ux_buf_puts(out, ">\n");
}

int ux_ser_doctags(const ux_doc *d, const ux_ser_opts *o, ux_buf *out)
{
    const ux_block *b;
    (void)o;
    ux_buf_puts(out, "<doctag>\n");
    for (b = d->head; b; b = b->next) {
        char name[48];
        size_t r, c;
        switch (b->kind) {
        case UX_HEADING:
            if (b->level <= 1) tag(out, "title", &b->text);
            else {
                snprintf(name, sizeof name, "section_header_level_%d", b->level - 1);
                tag(out, name, &b->text);
            }
            break;
        case UX_PARAGRAPH: tag(out, "text", &b->text); break;
        case UX_LIST_ITEM: tag(out, b->ordered ? "ordered_list_item" : "list_item", &b->text); break;
        case UX_CODE: tag(out, "code", &b->text); break;
        case UX_QUOTE: tag(out, "quote", &b->text); break;
        case UX_FORMULA: tag(out, "formula", &b->text); break;
        case UX_PICTURE:
            tag(out, "picture", b->desc.n ? &b->desc : &b->text);
            break;
        case UX_PAGEBREAK: ux_buf_puts(out, "<page_break/>\n"); break;
        case UX_TABLE:
            ux_buf_puts(out, "<table>\n");
            for (r = 0; r < b->rows; r++) {
                ux_buf_puts(out, "<row>");
                for (c = 0; c < b->cols; c++) {
                    ux_buf_puts(out, "<cell>");
                    escaped_text(out, &b->cells[r * b->cols + c]);
                    ux_buf_puts(out, "</cell>");
                }
                ux_buf_puts(out, "</row>\n");
            }
            ux_buf_puts(out, "</table>\n");
            break;
        default: break;
        }
        if (out->oom) return UX_E_NOMEM;
    }
    ux_buf_puts(out, "</doctag>\n");
    return out->oom ? UX_E_NOMEM : 0;
}
