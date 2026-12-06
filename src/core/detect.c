/* detect.c - content-based format detection; the extension is a tiebreaker */
#include <ctype.h>
#include <string.h>

#include "extract/parser.h"
#include "extract/cfb.h"
#include "extract/zip.h"

static int has_prefix(const uint8_t *d, size_t n, const char *p, size_t pn)
{
    return n >= pn && memcmp(d, p, pn) == 0;
}

static int ci_prefix(const uint8_t *d, size_t n, const char *p)
{
    size_t i, pn = strlen(p);
    if (n < pn) return 0;
    for (i = 0; i < pn; i++)
        if (tolower(d[i]) != p[i]) return 0;
    return 1;
}

/* Search the bounded window for a byte string. */
static int contains(const uint8_t *d, size_t n, const char *s)
{
    size_t sn = strlen(s), i;
    if (n < sn) return 0;
    for (i = 0; i + sn <= n; i++)
        if (d[i] == (uint8_t)s[0] && memcmp(d + i, s, sn) == 0) return 1;
    return 0;
}

static int ext_is(const char *ext, const ux_format *f)
{
    const char *const *e;
    char low[16];
    size_t i;
    if (!ext || !*ext) return 0;
    for (i = 0; ext[i] && i < sizeof low - 1; i++) low[i] = (char)tolower((unsigned char)ext[i]);
    low[i] = '\0';
    for (e = f->exts; *e; e++)
        if (strcmp(*e, low) == 0) return 1;
    return 0;
}

static const ux_format *zip_kind(const uint8_t *d, size_t n, const char *ext)
{
    ux_zip z;
    const ux_format *f = NULL;
    size_t win = n < 65536 ? n : 65536;
    if (contains(d, win, "mimetypeapplication/epub+zip")) return ux_format_by_name("epub");
    if (contains(d, win, "mimetypeapplication/vnd.oasis.opendocument")) return ux_format_by_name("odf");
    if (ux_zip_open(&z, d, n, NULL) == 0) {
        if (ux_zip_find(&z, "word/document.xml")) f = ux_format_by_name("docx");
        else if (ux_zip_find(&z, "xl/workbook.xml")) f = ux_format_by_name("xlsx");
        else if (ux_zip_find(&z, "ppt/presentation.xml")) f = ux_format_by_name("pptx");
        else if (ux_zip_find(&z, "[Content_Types].xml")) {
            /* main part under a non-standard name: let the extension decide */
            if (ext_is(ext, ux_format_by_name("docx"))) f = ux_format_by_name("docx");
            else if (ext_is(ext, ux_format_by_name("xlsx"))) f = ux_format_by_name("xlsx");
            else if (ext_is(ext, ux_format_by_name("pptx"))) f = ux_format_by_name("pptx");
        } else if (ux_zip_find(&z, "META-INF/container.xml")) f = ux_format_by_name("epub");
        else if (ux_zip_find(&z, "content.xml") && ux_zip_find(&z, "META-INF/manifest.xml")) f = ux_format_by_name("odf");
        ux_zip_close(&z);
        if (f) return f;
    }
    return ux_format_by_name("zip");
}

/* Compound files: the streams at the root tell the application apart. */
static const ux_format *cfb_kind(const uint8_t *d, size_t n, const char *ext)
{
    ux_cfb c;
    const ux_format *f = NULL;
    if (ux_cfb_open(&c, d, n, NULL) == 0) {
        if (ux_cfb_find(&c, 0, "WordDocument") != UX_CFB_NONE) f = ux_format_by_name("doc");
        else if (ux_cfb_find(&c, 0, "Workbook") != UX_CFB_NONE || ux_cfb_find(&c, 0, "Book") != UX_CFB_NONE)
            f = ux_format_by_name("xls");
        else if (ux_cfb_find(&c, 0, "PowerPoint Document") != UX_CFB_NONE) f = ux_format_by_name("ppt");
        else if (ux_cfb_find(&c, 0, "__properties_version1.0") != UX_CFB_NONE) f = ux_format_by_name("msg");
        ux_cfb_close(&c);
        if (f) return f;
    }
    /* encrypted OOXML or damaged files: the extension decides */
    for (f = ux_formats(); f->name; f++)
        if (ext_is(ext, f) && (!strcmp(f->name, "doc") || !strcmp(f->name, "xls") || !strcmp(f->name, "ppt") ||
                               !strcmp(f->name, "msg") || !strcmp(f->name, "docx") || !strcmp(f->name, "xlsx") ||
                               !strcmp(f->name, "pptx")))
            return f;
    return ux_format_by_name("cfb");
}

/* Lines of "Name: value" at the start with at least one well-known header. */
static int looks_like_mail(const uint8_t *d, size_t n)
{
    static const char *const known[] = {"from:", "to:", "subject:", "date:", "received:",
                                        "mime-version:", "message-id:", "return-path:",
                                        "content-type:", "delivered-to:", NULL};
    size_t i = 0, lines = 0, hits = 0, lim = n < 8192 ? n : 8192;
    while (i < lim && lines < 40) {
        size_t s = i;
        int k;
        if (d[i] == '\r' || d[i] == '\n') break; /* end of header block */
        if (d[i] == ' ' || d[i] == '\t') {       /* folded continuation */
            while (i < lim && d[i] != '\n') i++;
            i++;
            continue;
        }
        while (i < lim && d[i] != ':' && d[i] != '\n' && d[i] > 32 && d[i] < 127) i++;
        if (i >= lim || d[i] != ':' || i == s) return 0;
        for (k = 0; known[k]; k++)
            if (ci_prefix(d + s, lim - s, known[k])) { hits++; break; }
        while (i < lim && d[i] != '\n') i++;
        i++;
        lines++;
    }
    return hits >= 2;
}

/* offset of header `name` (its value) in the leading header block, or -1 */
static long mail_header_at(const uint8_t *d, size_t n, const char *name)
{
    size_t i = 0, lim = n < 16384 ? n : 16384, nl = strlen(name);
    while (i < lim && d[i] != '\r' && d[i] != '\n') {
        if (ci_prefix(d + i, lim - i, name) && i + nl < lim && d[i + nl] == ':') return (long)(i + nl + 1);
        while (i < lim && d[i] != '\n') i++;
        i++;
    }
    return -1;
}

/* e-mail or MHTML: the extension decides; else a top-level
 * multipart/related without recipients is a saved web page */
static const ux_format *mail_kind(const uint8_t *d, size_t n, const char *ext)
{
    long ct;
    if (ext_is(ext, ux_format_by_name("mhtml"))) return ux_format_by_name("mhtml");
    if (ext_is(ext, ux_format_by_name("email"))) return ux_format_by_name("email");
    ct = mail_header_at(d, n, "content-type");
    if (ct >= 0) {
        size_t i = (size_t)ct;
        while (i < n && (d[i] == ' ' || d[i] == '\t')) i++;
        if (ci_prefix(d + i, n - i, "multipart/related") && mail_header_at(d, n, "to") < 0 &&
            mail_header_at(d, n, "cc") < 0)
            return ux_format_by_name("mhtml");
    }
    return ux_format_by_name("email");
}

static const ux_format *html_sniff(const uint8_t *d, size_t n)
{
    size_t i = 0, lim = n < 4096 ? n : 4096;
    if (n >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF) i = 3;
    while (i < lim) {
        while (i < lim && isspace(d[i])) i++;
        if (i >= lim || d[i] != '<') return NULL;
        if (ci_prefix(d + i, lim - i, "<!doctype html") || ci_prefix(d + i, lim - i, "<html") ||
            ci_prefix(d + i, lim - i, "<head") || ci_prefix(d + i, lim - i, "<body"))
            return ux_format_by_name("html");
        if (ci_prefix(d + i, lim - i, "<?xml") || ci_prefix(d + i, lim - i, "<!--") ||
            ci_prefix(d + i, lim - i, "<!doctype")) {
            /* skip declaration/comment and keep looking */
            const char *end = ci_prefix(d + i, lim - i, "<!--") ? "-->" : ">";
            size_t el = strlen(end);
            i++;
            while (i + el <= lim && memcmp(d + i, end, el) != 0) i++;
            i += el;
            continue;
        }
        return NULL;
    }
    return NULL;
}

static int looks_binary(const uint8_t *d, size_t n)
{
    size_t i, ctl = 0, even0 = 0, odd0 = 0, lim = n < 4096 ? n : 4096, bom, half;
    if (ux_sniff_bom(d, n, &bom) != UX_CS_UNKNOWN) return 0;
    for (i = 0; i < lim; i++) {
        uint8_t c = d[i];
        if (c == 0) {
            if (i & 1) odd0++;
            else even0++;
        } else if (c < 9 || (c > 13 && c < 32 && c != 27)) {
            ctl++;
        }
    }
    if (even0 + odd0) {
        /* BOM-less UTF-16: NULs almost only on one parity (ASCII-range text) */
        half = lim / 2 ? lim / 2 : 1;
        if (odd0 * 10 > half * 6 && even0 * 10 < half) return 0;
        if (even0 * 10 > half * 6 && odd0 * 10 < half) return 0;
        return 1;
    }
    return ctl * 20 > lim;
}

const ux_format *ux_detect(const uint8_t *d, size_t n, const char *ext)
{
    const ux_format *f;
    if (has_prefix(d, n, "%PDF-", 5)) return ux_format_by_name("pdf");
    if (n > 5) { /* PDF header may follow junk within 1 KiB */
        size_t lim = n < 1024 ? n : 1024;
        if (contains(d, lim, "%PDF-")) return ux_format_by_name("pdf");
    }
    if (has_prefix(d, n, "PK\x03\x04", 4) || has_prefix(d, n, "PK\x05\x06", 4)) return zip_kind(d, n, ext);
    if (has_prefix(d, n, "\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8)) return cfb_kind(d, n, ext);
    if (has_prefix(d, n, "{\\rtf", 5)) return ux_format_by_name("rtf");
    if (looks_binary(d, n)) return NULL;

    if ((f = html_sniff(d, n)) != NULL) return f;
    if (looks_like_mail(d, n)) return mail_kind(d, n, ext);

    /* Text formats cannot be told apart reliably from content: use ext. */
    for (f = ux_formats(); f->name; f++)
        if (f->parse && ext_is(ext, f)) return f;
    return ux_format_by_name("txt");
}
