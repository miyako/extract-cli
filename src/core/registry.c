#include <ctype.h>
#include <string.h>

#include "extract/parser.h"

static const char *const ext_txt[] = {"txt", "text", "log", NULL};
static const char *const ext_md[] = {"md", "markdown", "mdown", "mkd", NULL};
static const char *const ext_html[] = {"html", "htm", "xhtml", NULL};
static const char *const ext_csv[] = {"csv", "tsv", NULL};
static const char *const ext_pdf[] = {"pdf", NULL};
static const char *const ext_docx[] = {"docx", "docm", "dotx", NULL};
static const char *const ext_xlsx[] = {"xlsx", "xlsm", NULL};
static const char *const ext_pptx[] = {"pptx", "pptm", NULL};
static const char *const ext_odf[] = {"odt", "ods", "odp", NULL};
static const char *const ext_epub[] = {"epub", NULL};
static const char *const ext_doc[] = {"doc", "dot", NULL};
static const char *const ext_xls[] = {"xls", "xlt", NULL};
static const char *const ext_ppt[] = {"ppt", "pps", "pot", NULL};
static const char *const ext_msg[] = {"msg", NULL};
static const char *const ext_cfb[] = {NULL};
static const char *const ext_rtf[] = {"rtf", NULL};
static const char *const ext_eml[] = {"eml", NULL};
static const char *const ext_mhtml[] = {"mht", "mhtml", NULL};
static const char *const ext_zip[] = {"zip", NULL};

/* Order matters for --help listings only; detection is explicit below. */
static const ux_format formats[] = {
    {"txt", "text/plain", ext_txt, ux_parse_txt, "plain text (UTF-8/16/32 with BOM, Windows-1252 fallback)"},
    {"md", "text/markdown", ext_md, ux_parse_md, "Markdown (CommonMark blocks + GFM tables)"},
    {"html", "text/html", ext_html, ux_parse_html, "HTML / XHTML"},
    {"csv", "text/csv", ext_csv, ux_parse_csv, "CSV / TSV (delimiter sniffed)"},
    {"pdf", "application/pdf", ext_pdf, ux_parse_pdf, "PDF (text layer: layout analysis, encryption, no OCR)"},
    {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document", ext_docx, ux_parse_docx, "Word OOXML (headings, lists, tables)"},
    {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", ext_xlsx, ux_parse_xlsx, "Excel OOXML (one table per sheet, dates)"},
    {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation", ext_pptx, ux_parse_pptx, "PowerPoint OOXML (slide titles, bullets, tables)"},
    {"odf", "application/vnd.oasis.opendocument.text", ext_odf, NULL, "OpenDocument (planned)"},
    {"epub", "application/epub+zip", ext_epub, NULL, "EPUB (planned)"},
    {"doc", "application/msword", ext_doc, ux_parse_doc, "Word 97-2003 (headings, lists, tables)"},
    {"xls", "application/vnd.ms-excel", ext_xls, ux_parse_xls, "Excel 97-2003 and 5/95 (BIFF8/BIFF5)"},
    {"ppt", "application/vnd.ms-powerpoint", ext_ppt, ux_parse_ppt, "PowerPoint 97-2003 (slide titles, text)"},
    {"msg", "application/vnd.ms-outlook", ext_msg, ux_parse_msg, "Outlook message (headers, plain/HTML/RTF body)"},
    {"cfb", "application/x-ole-storage", ext_cfb, NULL, "other compound file (not a document)"},
    {"rtf", "application/rtf", ext_rtf, ux_parse_rtf, "RTF (headings, lists, tables; codepages and \\u text)"},
    {"email", "message/rfc822", ext_eml, ux_parse_eml, "e-mail (RFC 5322 / MIME: headers, plain or HTML body)"},
    {"mhtml", "application/x-mimearchive", ext_mhtml, ux_parse_mhtml, "MHTML web archive (its HTML root page)"},
    {"zip", "application/zip", ext_zip, NULL, "ZIP archive (not a document)"},
    {NULL, NULL, NULL, NULL, NULL}};

const ux_format *ux_formats(void) { return formats; }

const ux_format *ux_format_by_name(const char *name)
{
    const ux_format *f;
    for (f = formats; f->name; f++)
        if (strcmp(f->name, name) == 0) return f;
    /* accept extensions as aliases: --from htm, --from markdown */
    for (f = formats; f->name; f++) {
        const char *const *e;
        for (e = f->exts; *e; e++)
            if (strcmp(*e, name) == 0) return f;
    }
    return NULL;
}

void ux_parse_opts_default(ux_parse_opts *o)
{
    memset(o, 0, sizeof *o);
    o->charset = UX_CS_UNKNOWN;
    o->max_bytes = (size_t)512 * 1024 * 1024;
    o->max_depth = 64;
}

int ux_parse(const uint8_t *data, size_t len, const char *ext, const ux_format *forced,
             const ux_parse_opts *o, ux_doc *doc, ux_err *err)
{
    const ux_format *f = forced ? forced : ux_detect(data, len, ext);
    int rc;
    if (o->max_bytes && len > o->max_bytes)
        return ux_fail(err, UX_E_CAP, UX_NOPOS, "input is %zu bytes, cap is %zu", len, o->max_bytes);
    if (!f) {
        char hex[3 * 8 + 1] = "";
        size_t i;
        for (i = 0; i < len && i < 8; i++) {
            static const char hx[] = "0123456789abcdef";
            hex[3 * i] = hx[data[i] >> 4];
            hex[3 * i + 1] = hx[data[i] & 15];
            hex[3 * i + 2] = i + 1 < len && i < 7 ? ' ' : '\0';
        }
        return ux_fail(err, UX_E_FMT, 0, "unrecognized format (first bytes: %s)", hex);
    }
    doc->format = f->name;
    doc->mimetype = f->mimetype;
    if (!f->parse)
        return ux_fail(err, UX_E_FMT, UX_NOPOS, "%s: no parser in this build", f->name);
    rc = f->parse(data, len, o, doc, err);
    if (rc == 0 && doc->arena.limit && doc->arena.total >= doc->arena.limit)
        return ux_fail(err, UX_E_CAP, UX_NOPOS, "%s: memory cap reached", f->name);
    return rc;
}
