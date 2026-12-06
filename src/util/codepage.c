/* codepage.c - Windows codepages and MIME charsets to UTF-8 */
#include <ctype.h>
#include <string.h>

#include "codepage_tables.h"
#include "extract/codepage.h"
#include "extract/utf.h"

static const ux_cp_sbcs *find_sbcs(int cp)
{
    const ux_cp_sbcs *t;
    for (t = ux_cp_sbcs_tables; t->cp; t++)
        if (t->cp == cp) return t;
    return NULL;
}

static const ux_cp_dbcs *find_dbcs(int cp)
{
    const ux_cp_dbcs *t;
    if (cp == 51936 || cp == 20936 || cp == 54936) cp = 936; /* EUC-CN, GB2312, GB18030 */
    else if (cp == 51949 || cp == 1361) cp = 949;           /* EUC-KR (Johab approximated) */
    else if (cp == 51950) cp = 950;
    for (t = ux_cp_dbcs_tables; t->cp; t++)
        if (t->cp == cp) return t;
    return NULL;
}

static int is_jis_cp(int cp) { return cp == 50220 || cp == 50221 || cp == 50222; }
static int is_eucjp(int cp) { return cp == 51932 || cp == 20932; }

int ux_cp_supported(int cp)
{
    return cp == 65001 || cp == 1200 || cp == 1201 || cp == 12000 || cp == 12001 || cp == 20127 ||
           is_jis_cp(cp) || is_eucjp(cp) || find_sbcs(cp) || find_dbcs(cp);
}

static uint32_t dbcs_pair(const ux_cp_dbcs *t, uint8_t lead, uint8_t trail)
{
    unsigned row = t->lead[lead];
    uint32_t u;
    if (!row || trail < 0x40) return 0;
    u = t->rows[(size_t)(row - 1) * 192 + (trail - 0x40)];
    return u;
}

int ux_cp_is_lead(int cp, uint8_t b)
{
    const ux_cp_dbcs *t;
    if (is_eucjp(cp)) return b >= 0x8E && b != 0xA0 && b != 0xFF;
    t = find_dbcs(cp);
    return t && t->lead[b] != 0;
}

/* JIS X 0208 row/cell (0x21-0x7E each) to a Shift_JIS pair, then cp932 */
static uint32_t jis0208(uint8_t j1, uint8_t j2)
{
    const ux_cp_dbcs *t = find_dbcs(932);
    uint8_t s1, s2;
    if (j1 < 0x21 || j1 > 0x7E || j2 < 0x21 || j2 > 0x7E || !t) return 0;
    s1 = (uint8_t)(((j1 + 1) >> 1) + (j1 <= 0x5E ? 0x70 : 0xB0));
    s2 = (uint8_t)(j2 + ((j1 & 1) ? (j2 >= 0x60 ? 0x20 : 0x1F) : 0x7E));
    return dbcs_pair(t, s1, s2);
}

size_t ux_cp_char(int cp, const uint8_t *s, size_t n, uint32_t *u)
{
    const ux_cp_dbcs *d;
    const ux_cp_sbcs *sb;
    uint8_t c = s[0];
    if (c < 0x80) { *u = c; return 1; }
    if (cp == 65001) return ux_utf8_next(s, n, u);
    if (cp == 20127) { *u = UX_REPLACEMENT; return 1; }
    if (is_eucjp(cp)) {
        if (c == 0x8E && n >= 2 && s[1] >= 0xA1 && s[1] <= 0xDF) { *u = 0xFF61u + (uint32_t)(s[1] - 0xA1); return 2; }
        if (c == 0x8F && n >= 3) { *u = UX_REPLACEMENT; return 3; } /* JIS X 0212: not mapped */
        if (c >= 0xA1 && c <= 0xFE && n >= 2 && s[1] >= 0xA1 && s[1] <= 0xFE) {
            uint32_t v = jis0208((uint8_t)(c - 0x80), (uint8_t)(s[1] - 0x80));
            *u = v ? v : UX_REPLACEMENT;
            return 2;
        }
        *u = UX_REPLACEMENT;
        return 1;
    }
    if ((d = find_dbcs(cp)) != NULL) {
        if (d->lead[c]) {
            uint32_t v;
            if (cp == 54936 && n >= 4 && s[1] >= 0x30 && s[1] <= 0x39) { *u = UX_REPLACEMENT; return 4; }
            if (n < 2) { *u = UX_REPLACEMENT; return 1; }
            v = dbcs_pair(d, c, s[1]);
            if (v) { *u = v; return 2; }
            /* an invalid trail byte that is itself ASCII is kept */
            *u = UX_REPLACEMENT;
            return s[1] < 0x40 ? 1 : 2;
        }
        *u = d->single[c - 0x80] ? d->single[c - 0x80] : UX_REPLACEMENT;
        return 1;
    }
    sb = find_sbcs(cp);
    if (!sb) sb = find_sbcs(1252);
    *u = sb ? sb->hi[c - 0x80] : c;
    return 1;
}

static void decode_jis(ux_buf *out, const uint8_t *s, size_t n)
{
    int mode = 0; /* 0 ASCII, 1 JIS X 0208, 2 half-width katakana */
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        if (c == 0x1B && i + 2 < n) {
            if (s[i + 1] == '(' && (s[i + 2] == 'B' || s[i + 2] == 'J')) { mode = 0; i += 3; continue; }
            if (s[i + 1] == '(' && s[i + 2] == 'I') { mode = 2; i += 3; continue; }
            if (s[i + 1] == '$' && (s[i + 2] == '@' || s[i + 2] == 'B')) { mode = 1; i += 3; continue; }
            if (s[i + 1] == '$' && s[i + 2] == '(' && i + 3 < n) { mode = s[i + 3] == 'D' ? 3 : 1; i += 4; continue; }
        }
        if (c == 0x0E) { mode = 2; i++; continue; } /* SO / SI (50222) */
        if (c == 0x0F) { mode = 0; i++; continue; }
        if (c == '\n' || c == '\r') { mode = 0; ux_buf_putc(out, (char)c); i++; continue; }
        if (mode == 0 || c < 0x21 || c > 0x7E) {
            if (c >= 0xA1 && c <= 0xDF) ux_utf8_put(out, 0xFF61u + (uint32_t)(c - 0xA1)); /* 8-bit kana */
            else if (c && c < 0x80) ux_buf_putc(out, (char)c);
            else if (c) ux_utf8_put(out, UX_REPLACEMENT);
            i++;
        } else if (mode == 2) {
            ux_utf8_put(out, c >= 0x21 && c <= 0x5F ? 0xFF61u + (uint32_t)(c - 0x21) : UX_REPLACEMENT);
            i++;
        } else {
            uint32_t v = (i + 1 < n && mode == 1) ? jis0208(c, s[i + 1]) : 0;
            ux_utf8_put(out, v ? v : UX_REPLACEMENT);
            i += i + 1 < n ? 2 : 1;
        }
    }
}

void ux_cp_decode(ux_buf *out, const uint8_t *s, size_t n, int cp)
{
    size_t i = 0;
    switch (cp) {
    case 1200: ux_utf16_to_utf8(out, s, n, 0); return;
    case 1201: ux_utf16_to_utf8(out, s, n, 1); return;
    case 12000: ux_utf32_to_utf8(out, s, n, 0); return;
    case 12001: ux_utf32_to_utf8(out, s, n, 1); return;
    case 65001: ux_utf8_sanitize(out, s, n); return;
    default: break;
    }
    if (is_jis_cp(cp)) { decode_jis(out, s, n); return; }
    ux_buf_reserve(out, n + n / 2);
    while (i < n) {
        uint32_t u;
        if (s[i] < 0x80) {
            if (s[i]) ux_buf_putc(out, (char)s[i]);
            i++;
            continue;
        }
        i += ux_cp_char(cp, s + i, n - i, &u);
        ux_utf8_put(out, u);
    }
}

static int label_eq(const char *a, size_t n, const char *b)
{
    size_t i, j = 0;
    for (i = 0; i < n; i++) {
        char c = (char)tolower((unsigned char)a[i]);
        if (c == '-' || c == '_' || c == ' ' || c == '.') continue;
        if (b[j] == '\0' || c != b[j]) return 0;
        j++;
    }
    return b[j] == '\0';
}

/* all-digit suffix to a number, 0 otherwise */
static long strtol_like(const char *s)
{
    long v = 0;
    if (!*s) return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || v > 100000) return 0;
        v = v * 10 + (*s - '0');
    }
    return v;
}

int ux_cp_from_name(const char *name, size_t n)
{
    /* labels with '-', '_', ' ' and '.' removed, lower case */
    static const struct { const char *l; int cp; } map[] = {
        {"utf8", 65001}, {"unicode11utf8", 65001}, {"xunicode20utf8", 65001},
        {"utf16", 1200}, {"utf16le", 1200}, {"unicode", 1200}, {"ucs2", 1200}, {"utf16be", 1201},
        {"unicodefffe", 1201}, {"utf32", 12000}, {"utf32le", 12000}, {"utf32be", 12001},
        {"usascii", 20127}, {"ascii", 20127}, {"us", 20127}, {"ansix341968", 20127}, {"iso646us", 20127},
        {"shiftjis", 932}, {"sjis", 932}, {"mskanji", 932}, {"windows31j", 932}, {"xsjis", 932},
        {"cp932", 932}, {"windows932", 932}, {"csshiftjis", 932}, {"xmscp932", 932},
        {"eucjp", 51932}, {"xeucjp", 51932}, {"cseucpkdfmtjapanese", 51932},
        {"iso2022jp", 50220}, {"csiso2022jp", 50220}, {"iso2022jp1", 50221}, {"iso2022jp2", 50220},
        {"gb2312", 936}, {"gbk", 936}, {"cp936", 936}, {"windows936", 936}, {"xgbk", 936},
        {"euccn", 936}, {"xeuccn", 936}, {"gb231280", 936}, {"csgb2312", 936}, {"chinese", 936},
        {"gb18030", 54936}, {"big5", 950}, {"big5hkscs", 950}, {"cp950", 950}, {"windows950", 950},
        {"xxbig5", 950}, {"csbig5", 950}, {"cnbig5", 950},
        {"euckr", 949}, {"ksc56011987", 949}, {"ksc5601", 949}, {"cp949", 949}, {"windows949", 949},
        {"korean", 949}, {"csksc56011987", 949}, {"xwindows949", 949}, {"uhc", 949}, {"cseuckr", 949},
        {"latin1", 28591}, {"l1", 28591}, {"cp819", 28591}, {"isoir100", 28591}, {"iso88591", 28591},
        {"latin2", 28592}, {"l2", 28592}, {"latin3", 28593}, {"latin4", 28594}, {"cyrillic", 28595},
        {"arabic", 28596}, {"greek", 28597}, {"hebrew", 28598}, {"latin5", 28599}, {"latin6", 28600},
        {"latin7", 28603}, {"latin8", 28604}, {"latin9", 28605}, {"latin10", 28606},
        {"tis620", 874}, {"windows874", 874}, {"cp874", 874}, {"dos874", 874},
        {"koi8r", 20866}, {"koi8", 20866}, {"cskoi8r", 20866}, {"koi8u", 21866}, {"koi8ru", 21866},
        {"macintosh", 10000}, {"mac", 10000}, {"xmacroman", 10000}, {"macroman", 10000}, {"csmacintosh", 10000},
        {"xmaccyrillic", 10007}, {"xmacgreek", 10006}, {"xmacce", 10029}, {"xmacturkish", 10081},
        {"xmacicelandic", 10079},
        {"ibm437", 437}, {"cp437", 437}, {"437", 437}, {"ibm850", 850}, {"cp850", 850}, {"850", 850},
        {"ibm852", 852}, {"cp852", 852}, {"ibm866", 866}, {"cp866", 866}, {"866", 866},
        {"ibm775", 775}, {"ibm737", 737}, {"ibm855", 855}, {"ibm857", 857}, {"ibm860", 860},
        {"ibm861", 861}, {"ibm862", 862}, {"ibm863", 863}, {"ibm865", 865}, {"ibm869", 869},
    };
    size_t i;
    while (n && isspace((unsigned char)*name)) { name++; n--; }
    while (n && (isspace((unsigned char)name[n - 1]) || name[n - 1] == '"' || name[n - 1] == '\'')) n--;
    while (n && (*name == '"' || *name == '\'')) { name++; n--; }
    if (!n) return 0;
    for (i = 0; i < sizeof map / sizeof map[0]; i++)
        if (label_eq(name, n, map[i].l)) return map[i].cp;
    {
        /* windows-125x, cp125x, x-cp125x, iso-8859-N, iso8859N */
        char low[32];
        size_t k = 0, j;
        long num = 0;
        for (j = 0; j < n && k < sizeof low - 1; j++) {
            char c = (char)tolower((unsigned char)name[j]);
            if (c != '-' && c != '_' && c != ' ') low[k++] = c;
        }
        low[k] = '\0';
        if (!strncmp(low, "windows", 7)) num = strtol_like(low + 7);
        else if (!strncmp(low, "xcp", 3)) num = strtol_like(low + 3);
        else if (!strncmp(low, "cp", 2)) num = strtol_like(low + 2);
        else if (!strncmp(low, "iso8859", 7)) {
            num = strtol_like(low + 7);
            if (num >= 1 && num <= 16) num += 28590;
            else num = 0;
        }
        if (num > 0 && num < 70000 && ux_cp_supported((int)num)) return (int)num;
    }
    return 0;
}

int ux_cp_from_charset(int cs)
{
    switch (cs) {
    case 0: return 1252;
    case 77: return 10000;
    case 128: return 932;
    case 129: return 949;
    case 130: return 1361;
    case 134: return 936;
    case 136: return 950;
    case 161: return 1253;
    case 162: return 1254;
    case 163: return 1258;
    case 177: return 1255;
    case 178: return 1256;
    case 186: return 1257;
    case 204: return 1251;
    case 222: return 874;
    case 238: return 1250;
    case 254: return 437;
    case 255: return 850;
    default: return 0;
    }
}

int ux_cp_from_lcid(unsigned lcid)
{
    unsigned lang = lcid & 0x3FF;
    switch (lang) {
    case 0x11: return 932;
    case 0x04: return (lcid == 0x0404 || lcid == 0x0C04 || lcid == 0x1404) ? 950 : 936;
    case 0x12: return 949;
    case 0x1E: return 874;
    case 0x05: case 0x0E: case 0x15: case 0x18: case 0x1B: case 0x1C: case 0x24: return 1250;
    case 0x1A: return (lcid == 0x0C1A || lcid == 0x1C1A) ? 1251 : 1250;
    case 0x19: case 0x22: case 0x23: case 0x02: case 0x2F: case 0x3F: case 0x40: case 0x44: case 0x50: return 1251;
    case 0x08: return 1253;
    case 0x1F: case 0x2C: case 0x43: return 1254;
    case 0x0D: return 1255;
    case 0x01: case 0x29: case 0x20: return 1256;
    case 0x25: case 0x26: case 0x27: return 1257;
    case 0x2A: return 1258;
    default: return 1252;
    }
}
