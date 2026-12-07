/* xlfmt.c - spreadsheet cell values as docling shows them
 *
 * docling reads workbooks with openpyxl (data_only) and renders each value
 * with _format_excel_value: numbers under a date format become datetimes,
 * times or timedeltas and are drawn with the format's date tokens; numbers
 * under a simple currency or percent format are rounded and decorated;
 * anything else is Python's str() of the value. This file follows both
 * steps, so a cell reads the same here as in docling.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "office.h"

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int ieq_n(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!a[i] || lower((unsigned char)a[i]) != lower((unsigned char)b[i])) return 0;
    return 1;
}

static int ieq(const char *a, const char *b)
{
    size_t n = strlen(b);
    return strlen(a) == n && ieq_n(a, b, n);
}

/* bytes of the UTF-8 sequence starting with c (1 for stray bytes) */
static size_t u8len(unsigned char c)
{
    return c < 0xC0 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
}

static size_t u8dec(const char *s, size_t n, uint32_t *cp)
{
    const unsigned char *u = (const unsigned char *)s;
    size_t k = u8len(u[0]), i;
    uint32_t v;
    if (k > n) k = 1;
    if (k == 1) { *cp = u[0]; return 1; }
    v = u[0] & (0x7F >> k);
    for (i = 1; i < k; i++) {
        if ((u[i] & 0xC0) != 0x80) { *cp = u[0]; return 1; }
        v = (v << 6) | (u[i] & 0x3F);
    }
    *cp = v;
    return k;
}

/* Unicode category Sc */
static int is_currency(uint32_t c)
{
    static const uint32_t r[][2] = {
        {0x24, 0x24}, {0xA2, 0xA5}, {0x58F, 0x58F}, {0x60B, 0x60B}, {0x7FE, 0x7FF}, {0x9F2, 0x9F3},
        {0x9FB, 0x9FB}, {0xAF1, 0xAF1}, {0xBF9, 0xBF9}, {0xE3F, 0xE3F}, {0x17DB, 0x17DB}, {0x20A0, 0x20C0},
        {0xA838, 0xA838}, {0xFDFC, 0xFDFC}, {0xFE69, 0xFE69}, {0xFF04, 0xFF04}, {0xFFE0, 0xFFE1},
        {0xFFE5, 0xFFE6}, {0x11FDD, 0x11FE0}, {0x1E2FF, 0x1E2FF}, {0x1ECB0, 0x1ECB0}};
    size_t i;
    for (i = 0; i < sizeof r / sizeof r[0]; i++)
        if (c >= r[i][0] && c <= r[i][1]) return 1;
    return 0;
}

/* ------------------------------------------------------------ str(value) */

/* repr() of a Python float */
static void py_float(char *out, size_t cap, double v)
{
    char e[40], digits[24];
    int p, exp10, decpt, nd = 0, neg;
    const char *s;
    if (isnan(v)) { snprintf(out, cap, "nan"); return; }
    if (isinf(v)) { snprintf(out, cap, v < 0 ? "-inf" : "inf"); return; }
    if (v == 0) { snprintf(out, cap, signbit(v) ? "-0.0" : "0.0"); return; }
    for (p = 1; p <= 17; p++) {
        snprintf(e, sizeof e, "%.*e", p - 1, v);
        if (strtod(e, NULL) == v) break;
    }
    s = e;
    neg = *s == '-';
    if (neg) s++;
    for (; *s && *s != 'e'; s++)
        if (*s >= '0' && *s <= '9' && nd < (int)sizeof digits - 1) digits[nd++] = *s;
    exp10 = *s == 'e' ? atoi(s + 1) : 0;
    while (nd > 1 && digits[nd - 1] == '0') nd--;
    digits[nd] = '\0';
    decpt = exp10 + 1;
    if (decpt <= -4 || decpt > 16) {
        if (nd == 1) snprintf(out, cap, "%s%ce%c%02d", neg ? "-" : "", digits[0], exp10 < 0 ? '-' : '+', abs(exp10));
        else snprintf(out, cap, "%s%c.%se%c%02d", neg ? "-" : "", digits[0], digits + 1, exp10 < 0 ? '-' : '+', abs(exp10));
    } else if (decpt <= 0) {
        snprintf(out, cap, "%s0.%0*d%s", neg ? "-" : "", -decpt, 0, digits);
        if (decpt == 0) snprintf(out, cap, "%s0.%s", neg ? "-" : "", digits);
    } else if (decpt >= nd) {
        snprintf(out, cap, "%s%s%0*d.0", neg ? "-" : "", digits, decpt - nd, 0);
        if (decpt == nd) snprintf(out, cap, "%s%s.0", neg ? "-" : "", digits);
    } else {
        snprintf(out, cap, "%s%.*s.%s", neg ? "-" : "", decpt, digits, digits + decpt);
    }
}

size_t ux_py_number(const char *s, size_t n, char *out, size_t cap)
{
    char t[64], *end;
    size_t a = 0, b = n;
    double v;
    if (!s || cap < 2) return 0;
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\n' || s[b - 1] == '\r')) b--;
    if (b == a || b - a >= sizeof t) return 0;
    memcpy(t, s + a, b - a);
    t[b - a] = '\0';
    if (t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) return 0; /* not for float() */
    v = strtod(t, &end);
    if (*end) return 0;
    if (!isnan(v) && !isinf(v) && v == floor(v) && fabs(v) < 1e300) snprintf(out, cap, "%.0f", v == 0 ? 0.0 : v);
    else py_float(out, cap, v);
    return strlen(out);
}

/* openpyxl's _cast_number: int() unless the text has '.', 'E' or 'e'.
 * Fills repr with str(value); returns 1 for an int. */
static int cast_number(const char *t, size_t n, double v, char *repr, size_t cap)
{
    size_t i = 0, j, k = 0;
    int neg = 0;
    if (!t) {
        if (v == floor(v) && fabs(v) < 9007199254740992.0) { snprintf(repr, cap, "%.0f", v == 0 ? 0.0 : v); return 1; }
        py_float(repr, cap, v);
        return 0;
    }
    for (j = 0; j < n; j++)
        if (t[j] == '.' || t[j] == 'e' || t[j] == 'E') { py_float(repr, cap, v); return 0; }
    while (i < n && (t[i] == ' ' || (t[i] >= '\t' && t[i] <= '\r'))) i++;
    while (n > i && (t[n - 1] == ' ' || (t[n - 1] >= '\t' && t[n - 1] <= '\r'))) n--;
    if (i < n && (t[i] == '-' || t[i] == '+')) neg = t[i++] == '-';
    for (j = i; j < n; j++)
        if (t[j] < '0' || t[j] > '9') { py_float(repr, cap, v); return 0; }
    if (i == n || cap < 3) { py_float(repr, cap, v); return 0; }
    while (i + 1 < n && t[i] == '0') i++;
    if (neg && !(n - i == 1 && t[i] == '0')) repr[k++] = '-';
    if (k + 1 < cap) {
        size_t room = cap - 1 - k, avail = n - i;
        size_t m = avail < room ? avail : room;
        memcpy(repr + k, t + i, m);
        k += m;
    }
    repr[k] = '\0';
    return 1;
}

typedef struct {
    int     is_time;          /* datetime.time rather than datetime */
    long    y, mo, d, h, mi, s, us;
} xl_dt;

static void civil(long days, long *y, long *m, long *d) /* days since 1970-01-01 */
{
    long z = days + 719468, era, doe, yoe, doy, mp;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    *y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    if (*m <= 2) (*y)++;
}

/* openpyxl's from_excel without timedelta; 0 when out of datetime's range */
static int from_excel(double v, int date1904, xl_dt *o)
{
    double day = floor(v), frac = v - day, ms = nearbyint(frac * 86400.0 * 1000.0);
    long long t;
    long days;
    memset(o, 0, sizeof *o);
    if (fabs(v) > 4e6) return 0;
    if (v >= 0 && v < 1 && ms < 86400000.0) {
        t = (long long)ms;
        o->is_time = 1;
        o->h = (long)(t / 3600000);
        o->mi = (long)(t / 60000 % 60);
        o->s = (long)(t / 1000 % 60);
        o->us = (long)(t % 1000) * 1000;
        return 1;
    }
    if (!date1904 && v > 0 && v < 60) day += 1;
    t = (long long)ms;
    days = (long)day + (long)(t / 86400000);
    t %= 86400000;
    /* epochs: 1899-12-30 is day -25569 of the Unix epoch, 1904-01-01 is -24107 */
    civil(days + (date1904 ? -24107 : -25569), &o->y, &o->mo, &o->d);
    if (o->y < 1 || o->y > 9999) return 0;
    o->h = (long)(t / 3600000);
    o->mi = (long)(t / 60000 % 60);
    o->s = (long)(t / 1000 % 60);
    o->us = (long)(t % 1000) * 1000;
    return 1;
}

static void str_dt(char *out, size_t cap, const xl_dt *t)
{
    int n = 0;
    if (!t->is_time) n = snprintf(out, cap, "%04ld-%02ld-%02ld ", t->y, t->mo, t->d);
    if (n < 0 || (size_t)n >= cap) return;
    n += snprintf(out + n, cap - (size_t)n, "%02ld:%02ld:%02ld", t->h, t->mi, t->s);
    if (t->us && n > 0 && (size_t)n < cap) snprintf(out + n, cap - (size_t)n, ".%06ld", t->us);
}

/* openpyxl's from_excel(timedelta=True), in microseconds */
static long long from_excel_td(double v)
{
    double days, dayfrac = modf(v, &days), dsw, dsf = modf(dayfrac * 86400.0, &dsw);
    long long us = (long long)nearbyint(dsf * 1e6), total, part, r;
    total = (long long)days * 86400000000LL + (long long)dsw * 1000000LL + us;
    part = total % 1000000;
    if (part < 0) part += 1000000;
    if (part) { /* round(microseconds, -3), half to even */
        r = part / 1000 * 1000;
        if (part - r > 500 || (part - r == 500 && (r / 1000) % 2)) r += 1000;
        total = total - part + r;
    }
    return total;
}

static void str_td(char *out, size_t cap, long long us)
{
    long long days = us >= 0 ? us / 86400000000LL : -((-us + 86400000000LL - 1) / 86400000000LL);
    long long rest = us - days * 86400000000LL, secs = rest / 1000000, frac = rest % 1000000;
    int n = 0;
    if (days) n = snprintf(out, cap, "%lld day%s, ", days, days == 1 || days == -1 ? "" : "s");
    if (n < 0 || (size_t)n >= cap) return;
    n += snprintf(out + n, cap - (size_t)n, "%lld:%02lld:%02lld", secs / 3600, secs / 60 % 60, secs % 60);
    if (frac && n > 0 && (size_t)n < cap) snprintf(out + n, cap - (size_t)n, ".%06lld", frac);
}

/* -------------------------------------------------- format classification */

/* fmt.split(";")[0], with openpyxl's STRIP_RE applied when strip is set:
 * ".*?" and [..] other than [h] [hh] [m] [mm] [s] [ss] (case-sensitive) */
static size_t first_section(const char *f, char *o, size_t cap, int strip)
{
    char sec[512];
    size_t n = 0, i = 0, k = 0;
    while (f[n] && f[n] != ';' && n + 1 < sizeof sec) { sec[n] = f[n]; n++; }
    sec[n] = '\0';
    while (i < n && k + 1 < cap) {
        if (strip && sec[i] == '"') {
            const char *q = strchr(sec + i + 1, '"');
            if (q) { i = (size_t)(q - sec) + 1; continue; }
        }
        if (strip && sec[i] == '[') {
            const char *q = sec + i + 1, *e = strchr(q, ']');
            int keep = (q[0] == 'h' || q[0] == 'm' || q[0] == 's') && (q[1] == ']' || (q[1] == q[0] && q[2] == ']'));
            if (e && !keep) { i = (size_t)(e - sec) + 1; continue; }
        }
        o[k++] = sec[i++];
    }
    o[k] = '\0';
    return k;
}

static int is_date_format(const char *fmt)
{
    char s[512];
    size_t n = first_section(fmt, s, sizeof s, 1), i;
    for (i = 0; i < n; i++) {
        int c = lower((unsigned char)s[i]);
        if ((c == 'd' || c == 'm' || c == 'h' || c == 'y' || c == 's') && !(i && (s[i - 1] == '_' || s[i - 1] == '\\')))
            return 1;
    }
    return 0;
}

/* TIMEDELTA_RE.search: [h] [hh] [m] [mm] [s] [ss], case-insensitive */
static int is_timedelta_format(const char *fmt)
{
    char s[512];
    size_t n = first_section(fmt, s, sizeof s, 0), i;
    for (i = 0; i + 2 < n; i++) {
        int c;
        if (s[i] != '[') continue;
        c = lower((unsigned char)s[i + 1]);
        if (c != 'h' && c != 'm' && c != 's') continue;
        if (s[i + 2] == ']' || (lower((unsigned char)s[i + 2]) == c && i + 3 < n && s[i + 3] == ']')) return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- dates */

static const char *const MONTHS[] = {"January", "February", "March", "April", "May", "June", "July",
                                     "August", "September", "October", "November", "December"};
static const char *const DAYS[] = {"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};

#define MAX_PARTS 128
typedef struct { const char *p; size_t n; } part;

/* _EXCEL_DATE_TOKEN_RE.findall; 0 when some text is no token */
static size_t date_parts(const char *f, part *pt)
{
    static const char *const toks[] = {"am/pm", "yyyy", "yy", "mmmmm", "mmmm", "mmm", "mm", "m",
                                       "dddd", "ddd", "dd", "d", "hh", "h", "ss", "s"};
    size_t np = 0, i;
    while (*f) {
        size_t n = 0;
        if (np == MAX_PARTS) return 0;
        if (*f == '"') {
            const char *q = strchr(f + 1, '"');
            if (!q) return 0;
            n = (size_t)(q - f) + 1;
        } else if (*f == '\\' && f[1] && f[1] != '\n') {
            n = 1 + u8len((unsigned char)f[1]);
            if (strlen(f + 1) < n - 1) return 0;
        } else if (strchr(" :/.,-", *f)) {
            n = 1;
        } else {
            for (i = 0; i < sizeof toks / sizeof toks[0]; i++)
                if (ieq_n(f, toks[i], strlen(toks[i]))) { n = strlen(toks[i]); break; }
            if (!n) return 0;
        }
        pt[np].p = f;
        pt[np].n = n;
        np++;
        f += n;
    }
    return np;
}

static int is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

static int tok_is(const part *t, const char *s) { return t && t->n == strlen(s) && ieq_n(t->p, s, t->n); }

/* _format_excel_date; 0 to fall back to str(value) */
static int format_date(char *out, size_t cap, const xl_dt *dt, const char *fmt)
{
    part pt[MAX_PARTS], *tk[MAX_PARTS];
    size_t np, nt = 0, i, ti = 0, k = 0;
    int twelve = 0;
    long wd;
    if (ieq(fmt, "mm-dd-yy") && !dt->is_time) {
        snprintf(out, cap, "%04ld-%02ld-%02ld", dt->y, dt->mo, dt->d);
        return 1;
    }
    if (ieq(fmt, "m/d/yy h:mm") && !dt->is_time) {
        str_dt(out, cap, dt);
        return 1;
    }
    np = date_parts(fmt, pt);
    if (!np && *fmt) return 0;
    for (i = 0; i < np; i++)
        if (is_alpha(pt[i].p[0])) {
            tk[nt++] = &pt[i];
            if (tok_is(&pt[i], "am/pm")) twelve = 1;
            if (dt->is_time && (lower((unsigned char)pt[i].p[0]) == 'y' || lower((unsigned char)pt[i].p[0]) == 'd')) return 0;
        }
    {   /* weekday of the date (1900-01-01 for a time, a Monday) */
        long y = dt->is_time ? 1900 : dt->y, m = dt->is_time ? 1 : dt->mo, d = dt->is_time ? 1 : dt->d;
        long yy = m <= 2 ? y - 1 : y, era = (yy >= 0 ? yy : yy - 399) / 400, yoe = yy - era * 400;
        long doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        long days = era * 146097 + doe - 719468; /* since 1970-01-01, a Thursday */
        wd = ((days % 7) + 7 + 3) % 7;        /* 0 = Monday */
    }
#define PUT(...) do { int w_ = snprintf(out + k, cap > k ? cap - k : 0, __VA_ARGS__); if (w_ < 0) return 0; k += (size_t)w_; if (k >= cap) return 0; } while (0)
    out[0] = '\0';
    for (i = 0; i < np; i++) {
        const part *p = &pt[i];
        if (p->p[0] == '"') PUT("%.*s", (int)(p->n - 2), p->p + 1);
        else if (p->p[0] == '\\') PUT("%.*s", (int)(p->n - 1), p->p + 1);
        else if (!is_alpha(p->p[0])) PUT("%.*s", (int)p->n, p->p);
        else {
            const part *before = ti ? tk[ti - 1] : NULL, *after = ti + 1 < nt ? tk[ti + 1] : NULL;
            int c = lower((unsigned char)p->p[0]);
            ti++;
            if (p->n <= 2 && (c == 'm' || c == 'd' || c == 'h' || c == 's')) {
                int minute = c == 'm' && (tok_is(before, "h") || tok_is(before, "hh") || tok_is(after, "s") || tok_is(after, "ss"));
                long num;
                if (dt->is_time && c == 'm' && !minute) return 0;
                if (minute || c == 'h' || c == 's') {
                    num = minute ? dt->mi : c == 's' ? dt->s : dt->h;
                    if (c == 'h' && twelve) num = num % 12 ? num % 12 : 12;
                } else {
                    num = c == 'd' ? dt->d : dt->mo;
                }
                PUT("%0*ld", (int)p->n, num);
            } else if (c == 'a') {
                if (dt->h < 12) PUT("%.2s", p->p);
                else PUT("%.*s", (int)(p->n - 3), p->p + 3);
            } else if (c == 'm') {
                const char *mn = MONTHS[dt->is_time ? 0 : dt->mo - 1];
                if (p->n == 5 && dt->is_time) return 0;
                if (p->n == 5) PUT("%.1s", mn);
                else if (p->n == 4) PUT("%s", mn);
                else PUT("%.3s", mn);
            } else if (c == 'y') {
                long y = dt->is_time ? 1900 : dt->y;
                if (p->n == 4) PUT("%ld", y);
                else PUT("%02ld", y % 100);
            } else { /* ddd, dddd */
                if (p->n == 4) PUT("%s", DAYS[wd]);
                else PUT("%.3s", DAYS[wd]);
            }
        }
    }
#undef PUT
    return 1;
}

/* _format_excel_elapsed; 0 to fall back to str(value) */
static int format_elapsed(char *out, size_t cap, long long us, const char *fmt)
{
    part pt[MAX_PARTS];
    size_t np = 0, i, k = 0, nu = 0;
    char units[MAX_PARTS];
    const char *f = fmt;
    long long remaining;
    static const char ORDER[] = "hms";
    if (us < 0) return 0;
    while (*f) {
        size_t n = 0;
        if (np == MAX_PARTS) return 0;
        if (*f == '"') {
            const char *q = strchr(f + 1, '"');
            if (!q) return 0;
            n = (size_t)(q - f) + 1;
        } else if (*f == '\\' && f[1] && f[1] != '\n') {
            n = 1 + u8len((unsigned char)f[1]);
            if (strlen(f + 1) < n - 1) return 0;
        } else if (*f == '[') {
            int c = lower((unsigned char)f[1]);
            size_t j = 1;
            if (c != 'h' && c != 'm' && c != 's') return 0;
            while (lower((unsigned char)f[j]) == c) j++;
            if (f[j] != ']') return 0;
            n = j + 1;
        } else if (lower((unsigned char)*f) == 'm' || lower((unsigned char)*f) == 's') {
            n = lower((unsigned char)f[1]) == lower((unsigned char)*f) ? 2 : 1;
        } else if (strchr(" :/.,-", *f)) {
            n = 1;
        } else {
            return 0;
        }
        pt[np].p = f;
        pt[np].n = n;
        if (*f == '[') units[nu++] = (char)lower((unsigned char)f[1]);
        else if (is_alpha(*f)) units[nu++] = (char)lower((unsigned char)*f);
        np++;
        f += n;
    }
    {
        size_t first = 0;
        const char *o;
        while (first < np && !(pt[first].p[0] == '[' || is_alpha(pt[first].p[0]))) first++;
        if (first == np || pt[first].p[0] != '[') return 0;
        o = strchr(ORDER, units[0]);
        for (i = 1; i < nu; i++)
            if (!o[i] || units[i] != o[i]) return 0;
    }
    remaining = (us + 500000) / 1000000;
#define PUT(...) do { int w_ = snprintf(out + k, cap > k ? cap - k : 0, __VA_ARGS__); if (w_ < 0) return 0; k += (size_t)w_; if (k >= cap) return 0; } while (0)
    out[0] = '\0';
    for (i = 0; i < np; i++) {
        const part *p = &pt[i];
        if (p->p[0] == '"') PUT("%.*s", (int)(p->n - 2), p->p + 1);
        else if (p->p[0] == '\\') PUT("%.*s", (int)(p->n - 1), p->p + 1);
        else if (p->p[0] == '[' || is_alpha(p->p[0])) {
            int c = lower((unsigned char)p->p[p->p[0] == '[' ? 1 : 0]);
            long long unit = c == 'h' ? 3600 : c == 'm' ? 60 : 1, amount = remaining / unit;
            int width = (int)(p->p[0] == '[' ? p->n - 2 : p->n);
            remaining %= unit;
            PUT("%0*lld", width, amount);
        } else PUT("%.*s", (int)p->n, p->p);
    }
#undef PUT
    return 1;
}

/* -------------------------------------------------------------- numbers */

/* _strip_section_layout */
static size_t strip_layout(const char *s, size_t n, char *o, size_t cap)
{
    size_t i = 0, k = 0, a = 0;
    while (i < n && k + 4 < cap) {
        if (s[i] == '"') {
            const char *q = memchr(s + i + 1, '"', n - i - 1);
            if (q) {
                size_t m = (size_t)(q - (s + i)) + 1;
                if (k + m >= cap) break;
                memcpy(o + k, s + i, m);
                k += m;
                i += m;
                continue;
            }
        } else if ((s[i] == '\\' || s[i] == '_' || s[i] == '*') && i + 1 < n && s[i + 1] != '\n') {
            size_t m = 1 + u8len((unsigned char)s[i + 1]);
            if (i + m > n) m = n - i;
            if (s[i] == '\\') { memcpy(o + k, s + i, m); k += m; }
            else if (s[i] == '*') o[k++] = ' ';
            i += m;
            continue;
        }
        o[k++] = s[i++];
    }
    while (a < k && (o[a] == ' ' || (o[a] >= '\t' && o[a] <= '\r'))) a++;
    while (k > a && (o[k - 1] == ' ' || (o[k - 1] >= '\t' && o[k - 1] <= '\r'))) k--;
    memmove(o, o + a, k - a);
    k -= a;
    o[k] = '\0';
    return k;
}

/* ``(?:"[^"]*"|\\.|[ ?])*`` matches all of s */
static int literal_only(const char *s)
{
    while (*s) {
        if (*s == '"') {
            const char *q = strchr(s + 1, '"');
            if (!q) return 0;
            s = q + 1;
        } else if (*s == '\\' && s[1] && s[1] != '\n') {
            s += 1 + u8len((unsigned char)s[1]);
        } else if (*s == ' ' || *s == '?') {
            s++;
        } else {
            return 0;
        }
    }
    return 1;
}

/* _literal_section_text */
static void literal_text(const char *s, char *out, size_t cap)
{
    char t[512];
    size_t k = 0, i, o = 0;
    int space = 0;
    for (; *s && k + 1 < sizeof t; s++)
        if (*s != '?') t[k++] = *s;
    t[k] = '\0';
    {   /* quoted and escaped literals to their text */
        char u[512];
        size_t m = 0;
        for (i = 0; i < k && m + 4 < sizeof u;) {
            if (t[i] == '"') {
                const char *q = strchr(t + i + 1, '"');
                if (q) {
                    size_t len = (size_t)(q - (t + i)) - 1;
                    if (m + len >= sizeof u) break;
                    memcpy(u + m, t + i + 1, len);
                    m += len;
                    i += len + 2;
                    continue;
                }
            } else if (t[i] == '\\' && i + 1 < k && t[i + 1] != '\n') {
                size_t len = u8len((unsigned char)t[i + 1]);
                if (i + 1 + len > k) len = k - i - 1;
                memcpy(u + m, t + i + 1, len);
                m += len;
                i += 1 + len;
                continue;
            }
            u[m++] = t[i++];
        }
        /* " ".join(text.split()) */
        for (i = 0; i < m && o + 1 < cap; i++) {
            if (u[i] == ' ' || (u[i] >= '\t' && u[i] <= '\r')) { space = o > 0; continue; }
            if (space && o + 2 < cap) out[o++] = ' ';
            space = 0;
            out[o++] = u[i];
        }
    }
    out[o] = '\0';
}

/* the decimal digits of a repr string: value = D * 10^E; 0 if not finite */
static int decimal_of(const char *r, char *dig, size_t cap, long *exp)
{
    size_t n = 0;
    long e = 0;
    int seen_dot = 0;
    if (*r == '-' || *r == '+') r++;
    if (!(*r >= '0' && *r <= '9') && *r != '.') return 0;
    for (; *r && *r != 'e' && *r != 'E'; r++) {
        if (*r == '.') { seen_dot = 1; continue; }
        if (*r < '0' || *r > '9') return 0;
        if (n + 1 >= cap) return 0;
        dig[n++] = *r;
        if (seen_dot) e--;
    }
    if (*r) e += strtol(r + 1, NULL, 10);
    if (!n) dig[n++] = '0';
    dig[n] = '\0';
    *exp = e;
    return 1;
}

/* _format_excel_number; 0 to fall back to str(value) */
static int format_number(char *out, size_t cap, const char *repr, double v, const char *fmt0)
{
    char fmt[512], cf[512], secbuf[512], sec[512], norm[512];
    const char *sections[5];
    size_t lens[5], nsec = 0, i, k;
    size_t si;
    const char *f;
    if (!strcmp(fmt0, "_(\"$\"* #,##0.00_)_(\"$\"* \\(#,##0.00\\)_(\"$\"* \"-\"??_)_(@_)"))
        fmt0 = "_(\"$\"* #,##0.00_);_(\"$\"* \\(#,##0.00\\);_(\"$\"* \"-\"??_);_(@_)";
    if (strlen(fmt0) >= sizeof fmt) return 0;
    /* colors out */
    for (k = 0, f = fmt0; *f;) {
        static const char *const colors[] = {"[black]", "[blue]", "[cyan]", "[green]", "[magenta]", "[red]", "[white]", "[yellow]"};
        int hit = 0;
        if (*f == '[')
            for (i = 0; i < 8; i++)
                if (ieq_n(f, colors[i], strlen(colors[i]))) { f += strlen(colors[i]); hit = 1; break; }
        if (!hit) fmt[k++] = *f++;
    }
    fmt[k] = '\0';
    /* [$sym-hex] to "sym" */
    for (k = 0, f = fmt; *f && k + 4 < sizeof cf;) {
        if (f[0] == '[' && f[1] == '$') {
            const char *s = f + 2, *e = s;
            while (*e && *e != ']' && *e != '-') e++;
            if (e > s) {
                const char *h = e;
                if (*h == '-') {
                    const char *hx = h + 1;
                    while ((*hx >= '0' && *hx <= '9') || (lower((unsigned char)*hx) >= 'a' && lower((unsigned char)*hx) <= 'f')) hx++;
                    if (hx > h + 1 && *hx == ']') h = hx;
                }
                if (*h == ']' && k + (size_t)(e - s) + 3 < sizeof cf) {
                    cf[k++] = '"';
                    memcpy(cf + k, s, (size_t)(e - s));
                    k += (size_t)(e - s);
                    cf[k++] = '"';
                    f = h + 1;
                    continue;
                }
            }
        }
        cf[k++] = *f++;
    }
    if (*f) return 0;
    cf[k] = '\0';
    if (strchr(cf, '[') || strstr(cf, "\\;")) return 0;
    /* split on ';' followed by an even number of quotes */
    {
        const char *start = cf;
        for (f = cf; ; f++) {
            int split = 0;
            if (*f == ';') {
                size_t q = 0;
                const char *g;
                for (g = f + 1; *g; g++) q += *g == '"';
                split = q % 2 == 0;
            }
            if (split || !*f) {
                if (nsec == 5) return 0;
                sections[nsec] = start;
                lens[nsec++] = (size_t)(f - start);
                start = f + 1;
            }
            if (!*f) break;
        }
    }
    if (nsec > 4) return 0;
    si = v < 0 && nsec > 1 ? 1 : v == 0 && nsec > 2 ? 2 : 0;
    strip_layout(sections[si], lens[si], secbuf, sizeof secbuf);
    if (!secbuf[0]) { if (cap) out[0] = '\0'; return 1; }
    if (literal_only(secbuf)) { literal_text(secbuf, out, cap); return 1; }
    for (f = secbuf; (f = strchr(f, '"')) != NULL;) { /* digits in a quoted literal */
        const char *q = strchr(f + 1, '"');
        if (!q) break;
        for (i = 1; f + i < q; i++)
            if (strchr("0#.,%", f[i])) return 0;
        f = q + 1;
    }
    /* quotes out, \( \) \$ \- \  and escaped currency signs unescaped */
    for (k = 0, f = secbuf; *f; f++) if (*f != '"') sec[k++] = *f;
    sec[k] = '\0';
    for (k = 0, f = sec; *f;) {
        if (*f == '\\' && f[1]) {
            uint32_t cp;
            size_t m = u8dec(f + 1, strlen(f + 1), &cp);
            if (strchr("()$ -", f[1]) || is_currency(cp)) {
                memcpy(norm + k, f + 1, m);
                k += m;
                f += 1 + m;
                continue;
            }
        }
        norm[k++] = *f++;
    }
    norm[k] = '\0';
    {
        size_t n = k, p = 0, pre_end, num_s, num_e, dec = 0, suf_s, cur = 0, pct = 0;
        uint32_t cp;
        char dig[64], buf[160];
        long ex;
        /* prefix */
        while (p < n) {
            size_t m = u8dec(norm + p, n - p, &cp);
            if (!(cp == '(' || cp == ' ' || cp == '-' || is_currency(cp))) break;
            p += m;
        }
        pre_end = p;
        num_s = p;
        if (n - p >= 5 && !memcmp(norm + p, "#,##0", 5)) p += 5;
        else if (norm[p] == '0') p += 1;
        else return 0;
        num_e = p;
        if (norm[p] == '.' && norm[p + 1] == '0') {
            size_t z = p + 1;
            while (norm[z] == '0') z++;
            if (z - p - 1 <= 15) { dec = z - p - 1; p = z; }
        }
        suf_s = p;
        while (p < n) {
            size_t m = u8dec(norm + p, n - p, &cp);
            if (!(cp == '%' || cp == ')' || cp == ' ' || cp == '-' || is_currency(cp))) return 0;
            p += m;
        }
        for (p = 0; p < n;) {
            p += u8dec(norm + p, n - p, &cp);
            cur += is_currency(cp);
            pct += cp == '%';
        }
        if (pct > 1 || cur > 1 || (!cur && !pct)) return 0;
        if (!decimal_of(repr[0] == '-' ? repr + 1 : repr, dig, sizeof dig - 20, &ex)) return 0;
        if (pct) ex += 2;
        {   /* round half up to dec places: N = value * 10^dec as digits */
            long shift = ex + (long)dec;
            size_t nd = strlen(dig), keep, j, int_len, o = 0, g;
            char N[128];
            int up = 0;
            if (shift >= 0) {
                if (nd + (size_t)shift >= sizeof N) return 0;
                memcpy(N, dig, nd);
                memset(N + nd, '0', (size_t)shift);
                keep = nd + (size_t)shift;
            } else if ((long)nd + shift > 0) {
                keep = (size_t)((long)nd + shift);
                memcpy(N, dig, keep);
                up = dig[keep] >= '5';
            } else {
                keep = 1;
                N[0] = '0';
                up = (long)nd + shift == 0 && dig[0] >= '5';
            }
            N[keep] = '\0';
            if (up) {
                for (j = keep; j-- > 0;) {
                    if (N[j] == '9') N[j] = '0';
                    else { N[j]++; break; }
                    if (j == 0) { memmove(N + 1, N, keep + 1); N[0] = '1'; keep++; break; }
                }
            }
            /* at least dec + 1 digits */
            if (keep < dec + 1) {
                size_t pad = dec + 1 - keep;
                memmove(N + pad, N, keep + 1);
                memset(N, '0', pad);
                keep += pad;
            }
            int_len = keep - dec;
            j = 0;
            while (j + 1 < int_len && N[j] == '0') j++;
            if (v < 0 && si == 0) buf[o++] = '-';
            if (pre_end - 0 + o >= sizeof buf) return 0;
            memcpy(buf + o, norm, pre_end);
            o += pre_end;
            for (g = j; g < int_len && o + 2 < sizeof buf; g++) {
                buf[o++] = N[g];
                if (num_e - num_s == 5 && g + 1 < int_len && (int_len - g - 1) % 3 == 0) buf[o++] = ',';
            }
            if (dec) {
                if (o + dec + 2 >= sizeof buf) return 0;
                buf[o++] = '.';
                memcpy(buf + o, N + int_len, dec);
                o += dec;
            }
            if (o + (n - suf_s) + 1 >= sizeof buf) return 0;
            memcpy(buf + o, norm + suf_s, n - suf_s);
            o += n - suf_s;
            buf[o] = '\0';
            snprintf(out, cap, "%s", buf);
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ API */

const char *ux_excel_builtin_format(int id)
{
    switch (id) {
    case 0: return "General";
    case 1: return "0";
    case 2: return "0.00";
    case 3: return "#,##0";
    case 4: return "#,##0.00";
    case 5: return "\"$\"#,##0_);(\"$\"#,##0)";
    case 6: return "\"$\"#,##0_);[Red](\"$\"#,##0)";
    case 7: return "\"$\"#,##0.00_);(\"$\"#,##0.00)";
    case 8: return "\"$\"#,##0.00_);[Red](\"$\"#,##0.00)";
    case 9: return "0%";
    case 10: return "0.00%";
    case 11: return "0.00E+00";
    case 12: return "# ?/?";
    case 13: return "# ?\?/??";
    case 14: return "mm-dd-yy";
    case 15: return "d-mmm-yy";
    case 16: return "d-mmm";
    case 17: return "mmm-yy";
    case 18: return "h:mm AM/PM";
    case 19: return "h:mm:ss AM/PM";
    case 20: return "h:mm";
    case 21: return "h:mm:ss";
    case 22: return "m/d/yy h:mm";
    case 37: return "#,##0_);(#,##0)";
    case 38: return "#,##0_);[Red](#,##0)";
    case 39: return "#,##0.00_);(#,##0.00)";
    case 40: return "#,##0.00_);[Red](#,##0.00)";
    case 41: return "_(* #,##0_);_(* \\(#,##0\\);_(* \"-\"_);_(@_)";
    case 42: return "_(\"$\"* #,##0_);_(\"$\"* \\(#,##0\\);_(\"$\"* \"-\"_);_(@_)";
    case 43: return "_(* #,##0.00_);_(* \\(#,##0.00\\);_(* \"-\"??_);_(@_)";
    case 44: return "_(\"$\"* #,##0.00_)_(\"$\"* \\(#,##0.00\\)_(\"$\"* \"-\"??_)_(@_)";
    case 45: return "mm:ss";
    case 46: return "[h]:mm:ss";
    case 47: return "mmss.0";
    case 48: return "##0.0E+0";
    case 49: return "@";
    default: return "General";
    }
}

void ux_excel_value(char *out, size_t cap, const char *text, size_t tn, double v, const char *fmt, int date1904)
{
    char repr[64];
    if (!cap) return;
    out[0] = '\0';
    cast_number(text, tn, v, repr, sizeof repr);
    if (!fmt) fmt = "General";
    if (is_date_format(fmt)) {
        if (is_timedelta_format(fmt)) {
            long long us;
            if (!(fabs(v) < 1e9)) { snprintf(out, cap, "#VALUE!"); return; }
            us = from_excel_td(v);
            if (!format_elapsed(out, cap, us, fmt)) str_td(out, cap, us);
        } else {
            xl_dt dt;
            if (!from_excel(v, date1904, &dt)) { snprintf(out, cap, "#VALUE!"); return; }
            if (ieq(fmt, "general") || ieq(fmt, "@") || !format_date(out, cap, &dt, fmt)) str_dt(out, cap, &dt);
        }
        return;
    }
    if (ieq(fmt, "general") || ieq(fmt, "@") || !*fmt || !format_number(out, cap, repr, v, fmt))
        snprintf(out, cap, "%s", repr);
}
