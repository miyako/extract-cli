#include "extract/utf.h"

#include <ctype.h>
#include <string.h>

size_t ux_utf8_next(const uint8_t *s, size_t n, uint32_t *cp)
{
    uint32_t c;
    size_t len, i;
    uint8_t b0;

    if (n == 0) { *cp = UX_REPLACEMENT; return 0; }
    b0 = s[0];
    if (b0 < 0x80) { *cp = b0; return 1; }
    if (b0 >= 0xC2 && b0 <= 0xDF) { len = 2; c = b0 & 0x1Fu; }
    else if (b0 >= 0xE0 && b0 <= 0xEF) { len = 3; c = b0 & 0x0Fu; }
    else if (b0 >= 0xF0 && b0 <= 0xF4) { len = 4; c = b0 & 0x07u; }
    else { *cp = UX_REPLACEMENT; return 1; }
    if (n < len) { *cp = UX_REPLACEMENT; return 1; }
    for (i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) { *cp = UX_REPLACEMENT; return 1; }
        c = (c << 6) | (s[i] & 0x3Fu);
    }
    if ((len == 3 && c < 0x800) || (len == 4 && (c < 0x10000 || c > 0x10FFFF)) ||
        (c >= 0xD800 && c <= 0xDFFF)) {
        *cp = UX_REPLACEMENT;
        return 1;
    }
    *cp = c;
    return len;
}

int ux_utf8_valid(const uint8_t *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint32_t cp;
        size_t k;
        if (s[i] < 0x80) { i++; continue; }
        k = ux_utf8_next(s + i, n - i, &cp);
        if (cp == UX_REPLACEMENT &&
            !(k == 3 && s[i] == 0xEF && s[i + 1] == 0xBF && s[i + 2] == 0xBD))
            return 0;
        i += k;
    }
    return 1;
}

void ux_utf8_put(ux_buf *b, uint32_t cp)
{
    char t[4];
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = UX_REPLACEMENT;
    if (cp < 0x80) { ux_buf_putc(b, (char)cp); return; }
    if (cp < 0x800) {
        t[0] = (char)(0xC0 | (cp >> 6));
        t[1] = (char)(0x80 | (cp & 0x3F));
        ux_buf_put(b, t, 2);
    } else if (cp < 0x10000) {
        t[0] = (char)(0xE0 | (cp >> 12));
        t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[2] = (char)(0x80 | (cp & 0x3F));
        ux_buf_put(b, t, 3);
    } else {
        t[0] = (char)(0xF0 | (cp >> 18));
        t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[3] = (char)(0x80 | (cp & 0x3F));
        ux_buf_put(b, t, 4);
    }
}

void ux_utf8_sanitize(ux_buf *out, const uint8_t *s, size_t n)
{
    size_t i = 0, run = 0;
    ux_buf_reserve(out, n);
    while (i < n) {
        uint32_t cp;
        size_t k;
        if (s[i] != 0 && s[i] < 0x80) { i++; run++; continue; }
        if (run) { ux_buf_put(out, s + i - run, run); run = 0; }
        if (s[i] == 0) { i++; continue; }
        k = ux_utf8_next(s + i, n - i, &cp);
        if (cp == UX_REPLACEMENT && k == 1) ux_utf8_put(out, UX_REPLACEMENT);
        else ux_buf_put(out, s + i, k);
        i += k;
    }
    if (run) ux_buf_put(out, s + i - run, run);
}

void ux_utf16_to_utf8(ux_buf *out, const uint8_t *s, size_t n, int be)
{
    size_t i = 0;
    ux_buf_reserve(out, n + n / 2);
    while (i + 1 < n) {
        uint32_t u = be ? ((uint32_t)s[i] << 8 | s[i + 1]) : ((uint32_t)s[i + 1] << 8 | s[i]);
        i += 2;
        if (u >= 0xD800 && u <= 0xDBFF) {
            uint32_t v;
            if (i + 1 >= n) { ux_utf8_put(out, UX_REPLACEMENT); break; }
            v = be ? ((uint32_t)s[i] << 8 | s[i + 1]) : ((uint32_t)s[i + 1] << 8 | s[i]);
            if (v >= 0xDC00 && v <= 0xDFFF) {
                i += 2;
                ux_utf8_put(out, 0x10000u + ((u - 0xD800u) << 10) + (v - 0xDC00u));
            } else {
                ux_utf8_put(out, UX_REPLACEMENT);
            }
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            ux_utf8_put(out, UX_REPLACEMENT);
        } else if (u == 0 || u == 0xFFFE) {
            continue; /* NUL and byte-swapped BOM noncharacter are dropped */
        } else {
            ux_utf8_put(out, u);
        }
    }
    if (i < n) ux_utf8_put(out, UX_REPLACEMENT); /* odd trailing byte */
}

void ux_utf32_to_utf8(ux_buf *out, const uint8_t *s, size_t n, int be)
{
    size_t i;
    for (i = 0; i + 3 < n; i += 4) {
        uint32_t u = be ? ((uint32_t)s[i] << 24 | (uint32_t)s[i + 1] << 16 | (uint32_t)s[i + 2] << 8 | s[i + 3])
                        : ((uint32_t)s[i + 3] << 24 | (uint32_t)s[i + 2] << 16 | (uint32_t)s[i + 1] << 8 | s[i]);
        if (u == 0) continue;
        ux_utf8_put(out, u);
    }
    if (n % 4) ux_utf8_put(out, UX_REPLACEMENT);
}

/* Windows-1252 0x80..0x9F; 0 = undefined (maps to U+FFFD) */
static const uint16_t cp1252_hi[32] = {
    0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
    0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178};

void ux_sbcs_to_utf8(ux_buf *out, const uint8_t *s, size_t n, ux_charset cs)
{
    size_t i;
    ux_buf_reserve(out, n + n / 4);
    for (i = 0; i < n; i++) {
        uint32_t c = s[i];
        if (c == 0) continue;
        if (c >= 0x80) {
            if (cs == UX_CS_ASCII) c = UX_REPLACEMENT;
            else if (cs == UX_CS_CP1252 && c < 0xA0) c = cp1252_hi[c - 0x80] ? cp1252_hi[c - 0x80] : UX_REPLACEMENT;
        }
        ux_utf8_put(out, c);
    }
}

static int label_eq(const char *a, size_t n, const char *b)
{
    size_t i, j = 0;
    /* compare ignoring case, '-' and '_' */
    for (i = 0; i < n; i++) {
        char c = (char)tolower((unsigned char)a[i]);
        if (c == '-' || c == '_' || c == ' ') continue;
        while (b[j] == '-' || b[j] == '_') j++;
        if (b[j] == '\0' || c != b[j]) return 0;
        j++;
    }
    while (b[j] == '-' || b[j] == '_') j++;
    return b[j] == '\0';
}

ux_charset ux_charset_from_name(const char *name, size_t n)
{
    static const struct { const char *label; ux_charset cs; } map[] = {
        {"utf8", UX_CS_UTF8}, {"unicode11utf8", UX_CS_UTF8},
        {"utf16", UX_CS_UTF16LE}, {"utf16le", UX_CS_UTF16LE}, {"utf16be", UX_CS_UTF16BE},
        {"ucs2", UX_CS_UTF16LE}, {"unicode", UX_CS_UTF16LE},
        {"utf32", UX_CS_UTF32LE}, {"utf32le", UX_CS_UTF32LE}, {"utf32be", UX_CS_UTF32BE},
        {"iso88591", UX_CS_LATIN1}, {"latin1", UX_CS_LATIN1}, {"l1", UX_CS_LATIN1},
        {"isoir100", UX_CS_LATIN1}, {"cp819", UX_CS_LATIN1},
        /* WHATWG maps ISO-8859-1 to windows-1252 for HTML; we keep them distinct
         * but the HTML parser applies that rule itself. */
        {"windows1252", UX_CS_CP1252}, {"cp1252", UX_CS_CP1252}, {"xcp1252", UX_CS_CP1252},
        {"usascii", UX_CS_ASCII}, {"ascii", UX_CS_ASCII}, {"ansix3.41968", UX_CS_ASCII},
        {"us", UX_CS_ASCII},
    };
    size_t i;
    while (n && isspace((unsigned char)*name)) { name++; n--; }
    while (n && (isspace((unsigned char)name[n - 1]) || name[n - 1] == '"' || name[n - 1] == '\'')) n--;
    while (n && (*name == '"' || *name == '\'')) { name++; n--; }
    for (i = 0; i < sizeof map / sizeof map[0]; i++)
        if (label_eq(name, n, map[i].label)) return map[i].cs;
    return UX_CS_UNKNOWN;
}

const char *ux_charset_name(ux_charset cs)
{
    switch (cs) {
    case UX_CS_UTF8: return "utf-8";
    case UX_CS_UTF16LE: return "utf-16le";
    case UX_CS_UTF16BE: return "utf-16be";
    case UX_CS_UTF32LE: return "utf-32le";
    case UX_CS_UTF32BE: return "utf-32be";
    case UX_CS_LATIN1: return "iso-8859-1";
    case UX_CS_CP1252: return "windows-1252";
    case UX_CS_ASCII: return "us-ascii";
    case UX_CS_UNKNOWN: break;
    }
    return "unknown";
}

ux_charset ux_sniff_bom(const uint8_t *s, size_t n, size_t *bom_len)
{
    *bom_len = 0;
    if (n >= 4 && s[0] == 0xFF && s[1] == 0xFE && s[2] == 0 && s[3] == 0) { *bom_len = 4; return UX_CS_UTF32LE; }
    if (n >= 4 && s[0] == 0 && s[1] == 0 && s[2] == 0xFE && s[3] == 0xFF) { *bom_len = 4; return UX_CS_UTF32BE; }
    if (n >= 3 && s[0] == 0xEF && s[1] == 0xBB && s[2] == 0xBF) { *bom_len = 3; return UX_CS_UTF8; }
    if (n >= 2 && s[0] == 0xFF && s[1] == 0xFE) { *bom_len = 2; return UX_CS_UTF16LE; }
    if (n >= 2 && s[0] == 0xFE && s[1] == 0xFF) { *bom_len = 2; return UX_CS_UTF16BE; }
    return UX_CS_UNKNOWN;
}

/* BOM-less UTF-16 heuristic: many NUL bytes at alternating positions. */
static ux_charset sniff_utf16_nobom(const uint8_t *s, size_t n)
{
    size_t i, even = 0, odd = 0, lim = n < 4096 ? n : 4096;
    if (lim < 4) return UX_CS_UNKNOWN;
    for (i = 0; i + 1 < lim; i += 2) {
        if (s[i] == 0) even++;
        if (s[i + 1] == 0) odd++;
    }
    if (odd * 10 > (lim / 2) * 6 && even * 10 < (lim / 2)) return UX_CS_UTF16LE;
    if (even * 10 > (lim / 2) * 6 && odd * 10 < (lim / 2)) return UX_CS_UTF16BE;
    return UX_CS_UNKNOWN;
}

void ux_decode_text(ux_buf *out, const uint8_t *s, size_t n, ux_charset cs, ux_charset *used)
{
    size_t bom = 0;
    ux_charset b = ux_sniff_bom(s, n, &bom);
    if (b != UX_CS_UNKNOWN) { cs = b; s += bom; n -= bom; } /* a BOM always wins */
    if (cs == UX_CS_UNKNOWN) cs = sniff_utf16_nobom(s, n);
    if (cs == UX_CS_UNKNOWN) cs = ux_utf8_valid(s, n) ? UX_CS_UTF8 : UX_CS_CP1252;
    if (used) *used = cs;
    switch (cs) {
    case UX_CS_UTF16LE: ux_utf16_to_utf8(out, s, n, 0); break;
    case UX_CS_UTF16BE: ux_utf16_to_utf8(out, s, n, 1); break;
    case UX_CS_UTF32LE: ux_utf32_to_utf8(out, s, n, 0); break;
    case UX_CS_UTF32BE: ux_utf32_to_utf8(out, s, n, 1); break;
    case UX_CS_LATIN1: case UX_CS_CP1252: case UX_CS_ASCII: ux_sbcs_to_utf8(out, s, n, cs); break;
    default: ux_utf8_sanitize(out, s, n); break;
    }
}

size_t ux_utf8_width(const char *s, size_t n)
{
    size_t i, w = 0;
    for (i = 0; i < n; i++)
        if (((unsigned char)s[i] & 0xC0) != 0x80) w++;
    return w;
}
