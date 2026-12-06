#include "common.h"

#include <string.h>

int ux_is_space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

int ux_text_input(const uint8_t *data, size_t len, const ux_parse_opts *o, ux_charset forced,
                  ux_doc *doc, ux_buf *out, ux_err *err)
{
    ux_buf raw;
    ux_charset used = UX_CS_UNKNOWN;
    size_t i, j;
    ux_charset cs = o->charset != UX_CS_UNKNOWN ? o->charset : forced;

    ux_buf_init(&raw);
    ux_decode_text(&raw, data, len, cs, &used);
    if (raw.oom) { ux_buf_free(&raw); return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "out of memory decoding text"); }
    doc->charset = ux_charset_name(used);

    /* normalize newlines in place: CRLF -> LF, lone CR -> LF */
    for (i = j = 0; i < raw.n; i++) {
        char c = raw.p[i];
        if (c == '\r') {
            if (i + 1 < raw.n && raw.p[i + 1] == '\n') continue;
            c = '\n';
        }
        raw.p[j++] = c;
    }
    raw.n = j;
    if (raw.p) raw.p[j] = '\0';
    *out = raw;
    return 0;
}

void ux_collapse_ws(ux_buf *out, const char *s, size_t n)
{
    size_t i = 0;
    int pending = 0, any = 0;
    while (i < n && ux_is_space((unsigned char)s[i])) i++;
    for (; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (ux_is_space(c)) { pending = 1; continue; }
        if (pending && any) ux_buf_putc(out, ' ');
        pending = 0;
        any = 1;
        ux_buf_putc(out, (char)c);
    }
}

#include "extract/utf.h"

static const struct { const char *name; unsigned cp; } entities[] = {
    {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''},
    {"nbsp", 0xA0}, {"iexcl", 0xA1}, {"cent", 0xA2}, {"pound", 0xA3}, {"curren", 0xA4},
    {"yen", 0xA5}, {"brvbar", 0xA6}, {"sect", 0xA7}, {"uml", 0xA8}, {"copy", 0xA9},
    {"ordf", 0xAA}, {"laquo", 0xAB}, {"not", 0xAC}, {"shy", 0xAD}, {"reg", 0xAE},
    {"macr", 0xAF}, {"deg", 0xB0}, {"plusmn", 0xB1}, {"sup2", 0xB2}, {"sup3", 0xB3},
    {"acute", 0xB4}, {"micro", 0xB5}, {"para", 0xB6}, {"middot", 0xB7}, {"cedil", 0xB8},
    {"sup1", 0xB9}, {"ordm", 0xBA}, {"raquo", 0xBB}, {"frac14", 0xBC}, {"frac12", 0xBD},
    {"frac34", 0xBE}, {"iquest", 0xBF}, {"Agrave", 0xC0}, {"Aacute", 0xC1}, {"Acirc", 0xC2},
    {"Atilde", 0xC3}, {"Auml", 0xC4}, {"Aring", 0xC5}, {"AElig", 0xC6}, {"Ccedil", 0xC7},
    {"Egrave", 0xC8}, {"Eacute", 0xC9}, {"Ecirc", 0xCA}, {"Euml", 0xCB}, {"Igrave", 0xCC},
    {"Iacute", 0xCD}, {"Icirc", 0xCE}, {"Iuml", 0xCF}, {"ETH", 0xD0}, {"Ntilde", 0xD1},
    {"Ograve", 0xD2}, {"Oacute", 0xD3}, {"Ocirc", 0xD4}, {"Otilde", 0xD5}, {"Ouml", 0xD6},
    {"times", 0xD7}, {"Oslash", 0xD8}, {"Ugrave", 0xD9}, {"Uacute", 0xDA}, {"Ucirc", 0xDB},
    {"Uuml", 0xDC}, {"Yacute", 0xDD}, {"THORN", 0xDE}, {"szlig", 0xDF}, {"agrave", 0xE0},
    {"aacute", 0xE1}, {"acirc", 0xE2}, {"atilde", 0xE3}, {"auml", 0xE4}, {"aring", 0xE5},
    {"aelig", 0xE6}, {"ccedil", 0xE7}, {"egrave", 0xE8}, {"eacute", 0xE9}, {"ecirc", 0xEA},
    {"euml", 0xEB}, {"igrave", 0xEC}, {"iacute", 0xED}, {"icirc", 0xEE}, {"iuml", 0xEF},
    {"eth", 0xF0}, {"ntilde", 0xF1}, {"ograve", 0xF2}, {"oacute", 0xF3}, {"ocirc", 0xF4},
    {"otilde", 0xF5}, {"ouml", 0xF6}, {"divide", 0xF7}, {"oslash", 0xF8}, {"ugrave", 0xF9},
    {"uacute", 0xFA}, {"ucirc", 0xFB}, {"uuml", 0xFC}, {"yacute", 0xFD}, {"thorn", 0xFE},
    {"yuml", 0xFF}, {"OElig", 0x152}, {"oelig", 0x153}, {"Scaron", 0x160}, {"scaron", 0x161},
    {"Yuml", 0x178}, {"fnof", 0x192}, {"circ", 0x2C6}, {"tilde", 0x2DC},
    {"Alpha", 0x391}, {"Beta", 0x392}, {"Gamma", 0x393}, {"Delta", 0x394}, {"Omega", 0x3A9},
    {"alpha", 0x3B1}, {"beta", 0x3B2}, {"gamma", 0x3B3}, {"delta", 0x3B4}, {"epsilon", 0x3B5},
    {"lambda", 0x3BB}, {"mu", 0x3BC}, {"pi", 0x3C0}, {"sigma", 0x3C3}, {"omega", 0x3C9},
    {"ensp", 0x2002}, {"emsp", 0x2003}, {"thinsp", 0x2009}, {"zwnj", 0x200C}, {"zwj", 0x200D},
    {"lrm", 0x200E}, {"rlm", 0x200F}, {"ndash", 0x2013}, {"mdash", 0x2014}, {"lsquo", 0x2018},
    {"rsquo", 0x2019}, {"sbquo", 0x201A}, {"ldquo", 0x201C}, {"rdquo", 0x201D}, {"bdquo", 0x201E},
    {"dagger", 0x2020}, {"Dagger", 0x2021}, {"bull", 0x2022}, {"hellip", 0x2026}, {"permil", 0x2030},
    {"prime", 0x2032}, {"Prime", 0x2033}, {"lsaquo", 0x2039}, {"rsaquo", 0x203A}, {"euro", 0x20AC},
    {"trade", 0x2122}, {"larr", 0x2190}, {"uarr", 0x2191}, {"rarr", 0x2192}, {"darr", 0x2193},
    {"harr", 0x2194}, {"rArr", 0x21D2}, {"hArr", 0x21D4}, {"forall", 0x2200}, {"part", 0x2202},
    {"exist", 0x2203}, {"empty", 0x2205}, {"nabla", 0x2207}, {"isin", 0x2208}, {"notin", 0x2209},
    {"sum", 0x2211}, {"minus", 0x2212}, {"radic", 0x221A}, {"infin", 0x221E}, {"and", 0x2227},
    {"or", 0x2228}, {"cap", 0x2229}, {"cup", 0x222A}, {"int", 0x222B}, {"asymp", 0x2248},
    {"ne", 0x2260}, {"equiv", 0x2261}, {"le", 0x2264}, {"ge", 0x2265}, {"sub", 0x2282},
    {"sup", 0x2283}, {"loz", 0x25CA}, {"spades", 0x2660}, {"clubs", 0x2663}, {"hearts", 0x2665},
    {"diams", 0x2666}, {"check", 0x2713}, {"star", 0x2606},
};

size_t ux_entity_decode(const char *s, size_t n, ux_buf *out)
{
    size_t i = 1;
    if (n < 3 || s[0] != '&') return 0;
    if (s[1] == '#') {
        unsigned long v = 0;
        int hex = 0, digits = 0;
        i = 2;
        if (i < n && (s[i] == 'x' || s[i] == 'X')) { hex = 1; i++; }
        for (; i < n && digits < 8; i++, digits++) {
            char c = s[i];
            if (c >= '0' && c <= '9') v = v * (hex ? 16 : 10) + (unsigned long)(c - '0');
            else if (hex && c >= 'a' && c <= 'f') v = v * 16 + (unsigned long)(c - 'a' + 10);
            else if (hex && c >= 'A' && c <= 'F') v = v * 16 + (unsigned long)(c - 'A' + 10);
            else break;
        }
        if (!digits) return 0;
        if (i < n && s[i] == ';') i++;
        if (v == 0 || v > 0x10FFFF) v = UX_REPLACEMENT;
        else if (v >= 0x80 && v < 0xA0) { /* HTML maps C1 references to cp1252 */
            uint8_t b = (uint8_t)v;
            ux_sbcs_to_utf8(out, &b, 1, UX_CS_CP1252);
            return i;
        }
        ux_utf8_put(out, (uint32_t)v);
        return i;
    }
    while (i < n && i < 34 && ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9')))
        i++;
    if (i == 1) return 0;
    {
        size_t k, len = i - 1;
        for (k = 0; k < sizeof entities / sizeof entities[0]; k++) {
            if (strlen(entities[k].name) == len && memcmp(entities[k].name, s + 1, len) == 0) {
                ux_utf8_put(out, entities[k].cp);
                return (i < n && s[i] == ';') ? i + 1 : i;
            }
        }
    }
    return 0;
}
