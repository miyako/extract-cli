/* url.c - link targets normalized as docling-core stores them
 *
 * docling-core's hyperlink field is `AnyUrl | Path`: a string with a
 * scheme is parsed as a WHATWG URL by pydantic (lower-case scheme and
 * host, IDNA host, default port dropped, "/" for an empty path of a
 * special scheme, dot segments resolved, unsafe characters
 * percent-encoded); anything else is a PurePosixPath (empty and "."
 * segments dropped, no trailing slash, "." when empty).
 */
#include <string.h>

#include "extract/doc.h"
#include "extract/utf.h"

static int is_alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static void pct(ux_buf *o, unsigned char c)
{
    static const char hx[] = "0123456789ABCDEF";
    ux_buf_putc(o, '%');
    ux_buf_putc(o, hx[c >> 4]);
    ux_buf_putc(o, hx[c & 15]);
}

enum { SET_PATH, SET_QUERY, SET_FRAG, SET_OPAQUE, SET_USER };

static int needs_pct(unsigned char c, int set, int special)
{
    if (c <= 0x20 && set == SET_OPAQUE) return c < 0x20;
    if (c <= 0x20 || c >= 0x7F) return 1;
    switch (set) {
    case SET_FRAG: return c == '"' || c == '<' || c == '>' || c == '`';
    case SET_QUERY: return c == '"' || c == '#' || c == '<' || c == '>' || (special && c == '\'');
    case SET_PATH: return c == '"' || c == '#' || c == '<' || c == '>' || c == '?' || c == '`' || c == '{' || c == '}';
    case SET_USER:
        return c == '"' || c == '#' || c == '<' || c == '>' || c == '?' || c == '`' || c == '{' || c == '}' ||
               c == '/' || c == ':' || c == ';' || c == '=' || c == '@' || c == '[' || c == '\\' || c == ']' ||
               c == '^' || c == '|';
    default: return 0;
    }
}

static void put_set(ux_buf *o, const char *s, size_t n, int set, int special)
{
    size_t i;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (needs_pct(c, set, special)) pct(o, c);
        else ux_buf_putc(o, (char)c);
    }
}

/* ---------------------------------------------------------- punycode */

static char puny_digit(uint32_t d) { return (char)(d < 26 ? 'a' + d : '0' + d - 26); }

static uint32_t puny_adapt(uint32_t delta, uint32_t numpoints, int first)
{
    uint32_t k = 0;
    delta = first ? delta / 700 : delta / 2;
    delta += delta / numpoints;
    while (delta > ((36 - 1) * 26) / 2) {
        delta /= 36 - 1;
        k += 36;
    }
    return k + (36 * delta) / (delta + 38);
}

/* one label of code points as "xn--..."; 0 if it overflows */
static int punycode(ux_buf *o, const uint32_t *cp, size_t n)
{
    uint32_t nn = 128, delta = 0, bias = 72, h, b = 0;
    size_t j;
    ux_buf_puts(o, "xn--");
    for (j = 0; j < n; j++)
        if (cp[j] < 0x80) {
            ux_buf_putc(o, (char)lower((int)cp[j]));
            b++;
        }
    h = b;
    if (b) ux_buf_putc(o, '-');
    while (h < n) {
        uint32_t m = 0xFFFFFFFF;
        for (j = 0; j < n; j++)
            if (cp[j] >= nn && cp[j] < m) m = cp[j];
        if ((uint64_t)(m - nn) * (h + 1) + delta > 0xFFFFFFF) return 0;
        delta += (m - nn) * (h + 1);
        nn = m;
        for (j = 0; j < n; j++) {
            if (cp[j] < nn) delta++;
            if (cp[j] == nn) {
                uint32_t q = delta, k;
                for (k = 36;; k += 36) {
                    uint32_t t = k <= bias ? 1 : k >= bias + 26 ? 26 : k - bias;
                    if (q < t) break;
                    ux_buf_putc(o, puny_digit(t + (q - t) % (36 - t)));
                    q = (q - t) / (36 - t);
                }
                ux_buf_putc(o, puny_digit(q));
                bias = puny_adapt(delta, h + 1, h == b);
                delta = 0;
                h++;
            }
        }
        delta++;
        nn++;
    }
    return 1;
}

/* host: lower case, non-ASCII labels as punycode */
static void put_host(ux_buf *o, const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        size_t ls = i, k;
        int ascii = 1;
        while (i < n && s[i] != '.') {
            if ((unsigned char)s[i] >= 0x80) ascii = 0;
            i++;
        }
        if (ascii) {
            for (k = ls; k < i; k++) ux_buf_putc(o, (char)lower((unsigned char)s[k]));
        } else {
            uint32_t cps[256];
            size_t m = 0, q = ls;
            while (q < i && m < 256) {
                uint32_t u;
                size_t l = ux_utf8_next((const uint8_t *)s + q, i - q, &u);
                if (!l) break;
                cps[m++] = u >= 'A' && u <= 'Z' ? u + 32 : u;
                q += l;
            }
            if (!punycode(o, cps, m)) put_set(o, s + ls, i - ls, SET_PATH, 1);
        }
        if (i < n) {
            ux_buf_putc(o, '.');
            i++;
        }
    }
}

/* path with "." and ".." segments resolved; backslashes are slashes */
static void put_path(ux_buf *o, const char *s, size_t n, int special)
{
    size_t start = o->n, i = 0, seg[256], nseg = 0;
    int trailing = 0;
#define SEP(c) ((c) == '/' || (special && (c) == '\\'))
    if (n && SEP(s[0])) i = 1;
    while (i <= n) {
        size_t ss = i, se;
        while (i < n && !SEP(s[i])) i++;
        se = i;
        trailing = 0;
        if (se - ss == 1 && s[ss] == '.') {
            trailing = 1;
        } else if (se - ss == 2 && s[ss] == '.' && s[ss + 1] == '.') {
            if (nseg) o->n = seg[--nseg];
            trailing = 1;
        } else if (se > ss || i < n) {
            if (nseg < 256) seg[nseg++] = o->n;
            ux_buf_putc(o, '/');
            put_set(o, s + ss, se - ss, SET_PATH, special);
        }
        if (i >= n) break;
        i++; /* separator */
        if (i == n) { trailing = 0; if (nseg < 256) seg[nseg++] = o->n; ux_buf_putc(o, '/'); break; }
    }
    if (o->n == start || trailing) ux_buf_putc(o, '/');
#undef SEP
}

static int default_port(const char *scheme, const char *p, size_t n)
{
    size_t i = 0;
    long v = 0;
    while (i < n && p[i] == '0') i++;
    for (; i < n; i++) v = v * 10 + (p[i] - '0');
    if (!strcmp(scheme, "http") || !strcmp(scheme, "ws")) return v == 80;
    if (!strcmp(scheme, "https") || !strcmp(scheme, "wss")) return v == 443;
    if (!strcmp(scheme, "ftp")) return v == 21;
    return 0;
}

/* query and fragment after the path */
static void put_tail(ux_buf *o, const char *s, size_t n, int special)
{
    size_t i = 0;
    if (i < n && s[i] == '?') {
        size_t qs = ++i;
        while (i < n && s[i] != '#') i++;
        ux_buf_putc(o, '?');
        put_set(o, s + qs, i - qs, SET_QUERY, special);
    }
    if (i < n && s[i] == '#') {
        ux_buf_putc(o, '#');
        put_set(o, s + i + 1, n - i - 1, SET_FRAG, special);
    }
}

static void posix_path(ux_buf *o, const char *s, size_t n)
{
    size_t i = 0, start = o->n;
    if (n >= 2 && s[0] == '/' && s[1] == '/' && (n == 2 || s[2] != '/')) {
        ux_buf_puts(o, "//");
        i = 2;
    } else if (n && s[0] == '/') {
        ux_buf_putc(o, '/');
    }
    while (i < n) {
        size_t ss;
        while (i < n && s[i] == '/') i++;
        ss = i;
        while (i < n && s[i] != '/') i++;
        if (i == ss || (i - ss == 1 && s[ss] == '.')) continue;
        if (o->n > start && o->p[o->n - 1] != '/') ux_buf_putc(o, '/');
        ux_buf_put(o, s + ss, i - ss);
    }
    if (o->n == start) ux_buf_putc(o, '.');
}

void ux_url_normalize(ux_buf *out, const char *s, size_t n)
{
    char scheme[32];
    size_t i = 0, k = 0, j;
    int special;
    while (n && (unsigned char)s[0] <= 0x20) { s++; n--; }
    while (n && (unsigned char)s[n - 1] <= 0x20) n--;
    /* scheme */
    if (n && is_alpha((unsigned char)s[0])) {
        while (i < n && (is_alpha((unsigned char)s[i]) || (s[i] >= '0' && s[i] <= '9') || s[i] == '+' ||
                         s[i] == '-' || s[i] == '.'))
            i++;
    }
    if (!i || i >= n || s[i] != ':' || i >= sizeof scheme) {
        posix_path(out, s, n);
        return;
    }
    for (k = 0; k < i; k++) scheme[k] = (char)lower((unsigned char)s[k]);
    scheme[i] = '\0';
    i++; /* ':' */
    special = !strcmp(scheme, "http") || !strcmp(scheme, "https") || !strcmp(scheme, "ws") ||
              !strcmp(scheme, "wss") || !strcmp(scheme, "ftp") || !strcmp(scheme, "file");
    if (special) {
        size_t as, ae, at = (size_t)-1, hs, he, ps = (size_t)-1;
        int is_file = !strcmp(scheme, "file");
        if (is_file) {
            if (i + 1 < n && (s[i] == '/' || s[i] == '\\') && (s[i + 1] == '/' || s[i + 1] == '\\')) i += 2;
        } else {
            while (i < n && (s[i] == '/' || s[i] == '\\')) i++;
        }
        as = i;
        while (i < n && s[i] != '/' && s[i] != '\\' && s[i] != '?' && s[i] != '#') i++;
        ae = i;
        if (!is_file && ae == as) { /* no host: not a URL for pydantic */
            posix_path(out, s, n);
            return;
        }
        for (j = as; j < ae; j++)
            if (s[j] == '@') at = j;
        hs = at == (size_t)-1 ? as : at + 1;
        he = ae;
        if (hs < he && s[hs] != '[') {
            for (j = he; j > hs; j--)
                if (s[j - 1] == ':') { ps = j; break; }
            if (ps != (size_t)-1) {
                size_t q;
                for (q = ps; q < he; q++)
                    if (s[q] < '0' || s[q] > '9') { ps = (size_t)-1; break; }
                if (ps != (size_t)-1) he = ps - 1;
            }
        }
        ux_buf_puts(out, scheme);
        ux_buf_puts(out, "://");
        if (at != (size_t)-1) {
            size_t colon = (size_t)-1;
            for (j = as; j < at; j++)
                if (s[j] == ':') { colon = j; break; }
            put_set(out, s + as, (colon == (size_t)-1 ? at : colon) - as, SET_USER, 1);
            if (colon != (size_t)-1 && colon + 1 < at) {
                ux_buf_putc(out, ':');
                put_set(out, s + colon + 1, at - colon - 1, SET_USER, 1);
            }
            ux_buf_putc(out, '@');
        }
        put_host(out, s + hs, he - hs);
        if (ps != (size_t)-1 && ps < ae && !default_port(scheme, s + ps, ae - ps)) {
            size_t q = ps;
            while (q + 1 < ae && s[q] == '0') q++;
            ux_buf_putc(out, ':');
            ux_buf_put(out, s + q, ae - q);
        }
        {
            size_t pe = i;
            while (pe < n && s[pe] != '?' && s[pe] != '#') pe++;
            put_path(out, s + i, pe - i, 1);
            put_tail(out, s + pe, n - pe, 1);
        }
        return;
    }
    /* other schemes: an opaque path, or //authority/path */
    ux_buf_puts(out, scheme);
    ux_buf_putc(out, ':');
    {
        size_t pe = i;
        while (pe < n && s[pe] != '?' && s[pe] != '#') pe++;
        put_set(out, s + i, pe - i, SET_OPAQUE, 0);
        put_tail(out, s + pe, n - pe, 0);
    }
}
