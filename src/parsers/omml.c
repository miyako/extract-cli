/* omml.c - Office Math (OMML) to LaTeX as docling's oMath2Latex writes it
 * (docling/backend/docx/latex/omml.py and latex_dict.py, adapted there from
 * dwml).
 *
 * The converter walks the m: elements of an m:oMath. A child is either a
 * construct with a handler (m:f, m:d, m:nary, ...), a container whose
 * children are joined (m:e, m:num, m:den, m:deg, m:box), a properties
 * element (any *Pr: only its m:brk count as text, its m:val settings are
 * read by the construct), or skipped. Python's "%s" formatting of a missing
 * value gives "None", which is kept. */
#include <string.h>

#include "omml.h"
#include "extract/utf.h"
#include "omml_chars.h"

#define BRK "\\\\"
#define FUNC_PLACE "{fe}"
#define MAX_DEPTH 64

typedef struct {
    const xdom          *x;
    const unsigned char *ns;
    int                  m;     /* the code of the math namespace in ns */
    int                  depth;
} om_ctx;

static int is_m(const om_ctx *c, int k) { return c->ns[k] == c->m; }

/* the local name, as a C string */
static const char *stag(const om_ctx *c, int k, char *buf, size_t cap)
{
    size_t n = c->x->n[k].nl < cap - 1 ? c->x->n[k].nl : cap - 1;
    memcpy(buf, c->x->n[k].name, n);
    buf[n] = '\0';
    return buf;
}

static void conv(om_ctx *c, int el, const char *tag, ux_buf *o, int *skip);

/* ----------------------------------------------------------- properties */

enum { PR_CHR, PR_POS, PR_BEG, PR_END, PR_SEP, PR_TYPE, PR_N };
static const char *const pr_names[PR_N] = {"chr", "pos", "begChr", "endChr", "sepChr", "type"};

typedef struct {
    int    brk;        /* m:brk children: their text is "\\" each */
    int    set[PR_N];  /* a value (not None) */
    ux_buf val[PR_N];
} om_pr;

static void pr_init(om_pr *p)
{
    int i;
    memset(p, 0, sizeof *p);
    for (i = 0; i < PR_N; i++) ux_buf_init(&p->val[i]);
}

static void pr_free(om_pr *p)
{
    int i;
    for (i = 0; i < PR_N; i++) ux_buf_free(&p->val[i]);
}

/* Pr(elm); el < 0: empty properties */
static void pr_read(const om_ctx *c, int el, om_pr *p)
{
    int k;
    char t[32];
    if (el < 0) return;
    for (k = c->x->n[el].child; k >= 0; k = c->x->n[k].next) {
        int i;
        if (!is_m(c, k)) continue;
        stag(c, k, t, sizeof t);
        if (!strcmp(t, "brk")) { p->brk++; continue; }
        for (i = 0; i < PR_N; i++)
            if (!strcmp(t, pr_names[i])) {
                ux_buf_reset(&p->val[i]);
                p->set[i] = xd_attr(c->x, k, "val", &p->val[i]);
                ux_buf_putc(&p->val[i], '\0');
                p->val[i].n--;
            }
    }
}

static void pr_text(const om_pr *p, ux_buf *o)
{
    int i;
    for (i = 0; i < p->brk; i++) ux_buf_puts(o, BRK);
}

/* ------------------------------------------------------------- children */

/* the m: child that docling's process_children_dict keeps for key (the last
 * one that gives a value), among the tags of include (NULL: all) */
static int last_child(om_ctx *c, int el, const char *key)
{
    int k, r = -1;
    char t[32];
    for (k = c->x->n[el].child; k >= 0; k = c->x->n[k].next)
        if (is_m(c, k) && !strcmp(stag(c, k, t, sizeof t), key)) {
            if (!strcmp(key, "sPre")) continue; /* no value */
            r = k;
        }
    return r;
}

/* the value of the child for key, as a string ("None" when it is missing
 * and none_text, "" otherwise); 1 when it is there */
static int child_str(om_ctx *c, int el, const char *key, ux_buf *o, int none_text)
{
    int k = last_child(c, el, key), skip = 0;
    char t[32];
    if (k < 0) {
        if (none_text) ux_buf_puts(o, "None");
        return 0;
    }
    conv(c, k, stag(c, k, t, sizeof t), o, &skip);
    return 1;
}

/* process_children: the values of the children, joined */
static void children(om_ctx *c, int el, ux_buf *o)
{
    int k;
    char t[32];
    for (k = c->x->n[el].child; k >= 0; k = c->x->n[k].next) {
        int skip = 0;
        if (!is_m(c, k)) continue;
        conv(c, k, stag(c, k, t, sizeof t), o, &skip);
    }
}

/* ----------------------------------------------------------------- text */

static const char *char_latex(uint32_t cp)
{
    size_t lo = 0, hi = sizeof OMML_CHARS / sizeof OMML_CHARS[0];
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (cp < OMML_CHARS[mid].cp) hi = mid;
        else if (cp > OMML_CHARS[mid].cp) lo = mid + 1;
        else return OMML_CHARS[mid].s;
    }
    return NULL;
}

static int latex_special(char ch)
{
    return ch == '{' || ch == '}' || ch == '_' || ch == '^' || ch == '#' || ch == '&' || ch == '$' || ch == '%' || ch == '~';
}

/* escape_latex */
static void escape_latex(const char *s, size_t n, ux_buf *o)
{
    ux_buf t;
    size_t i;
    char last = 0;
    ux_buf_init(&t);
    for (i = 0; i < n; i++) { /* replace(r"\\", "\\") */
        if (s[i] == '\\' && i + 1 < n && s[i + 1] == '\\') {
            ux_buf_putc(&t, '\\');
            i++;
        } else {
            ux_buf_putc(&t, s[i]);
        }
    }
    for (i = 0; i < t.n; i++) {
        if (latex_special(t.p[i]) && last != '\\') ux_buf_putc(o, '\\');
        ux_buf_putc(o, t.p[i]);
        last = t.p[i];
    }
    ux_buf_free(&t);
}

static void replace_all(ux_buf *b, const char *from, const char *to)
{
    ux_buf t;
    size_t i, fl = strlen(from);
    if (!b->n || !fl) return;
    ux_buf_init(&t);
    for (i = 0; i < b->n;) {
        if (i + fl <= b->n && !memcmp(b->p + i, from, fl)) {
            ux_buf_puts(&t, to);
            i += fl;
        } else {
            ux_buf_putc(&t, b->p[i++]);
        }
    }
    ux_buf_reset(b);
    ux_buf_put(b, t.p ? t.p : "", t.n);
    ux_buf_free(&t);
}

static int has(const char *s, size_t n, const char *nd)
{
    size_t i, l = strlen(nd);
    for (i = 0; i + l <= n; i++)
        if (!memcmp(s + i, nd, l)) return 1;
    return 0;
}

/* do_r: the first m:t, character by character */
static void do_r(om_ctx *c, int el, ux_buf *o)
{
    int k;
    char t[32];
    const char *s = NULL;
    size_t n = 0, i = 0;
    ux_buf raw, esc;
    for (k = c->x->n[el].child; k >= 0; k = c->x->n[k].next)
        if (is_m(c, k) && !strcmp(stag(c, k, t, sizeof t), "t")) {
            s = xd_text(c->x, k, &n);
            break;
        }
    ux_buf_init(&raw);
    ux_buf_init(&esc);
    while (i < n) {
        uint32_t cp;
        size_t l = ux_utf8_next((const uint8_t *)s + i, n - i, &cp);
        const char *m;
        if (!l) break;
        m = char_latex(cp);
        if (m) ux_buf_puts(&raw, m);
        else ux_buf_put(&raw, s + i, l);
        i += l;
    }
    escape_latex(raw.p ? raw.p : "", raw.n, &esc);
    if (!has(s ? s : "", n, "{") && has(esc.p ? esc.p : "", esc.n, "\\{")) replace_all(&esc, "\\{", "{");
    if (!has(s ? s : "", n, "}") && has(esc.p ? esc.p : "", esc.n, "\\}")) replace_all(&esc, "\\}", "}");
    if (has(s ? s : "", n, "^") && has(esc.p ? esc.p : "", esc.n, "\\^")) replace_all(&esc, "\\^", "^");
    ux_buf_put(o, esc.p ? esc.p : "", esc.n);
    ux_buf_free(&raw);
    ux_buf_free(&esc);
}

/* -------------------------------------------------------------- dictionaries */

typedef struct { const char *k, *v; } om_kv;

#include "omml_tables.h"

static const om_kv FUNC[] = {
    {"sin", "\\sin({fe})"}, {"cos", "\\cos({fe})"}, {"tan", "\\tan({fe})"}, {"arcsin", "\\arcsin({fe})"},
    {"arccos", "\\arccos({fe})"}, {"arctan", "\\arctan({fe})"}, {"arccot", "\\arccot({fe})"}, {"sinh", "\\sinh({fe})"},
    {"cosh", "\\cosh({fe})"}, {"tanh", "\\tanh({fe})"}, {"coth", "\\coth({fe})"}, {"sec", "\\sec({fe})"},
    {"csc", "\\csc({fe})"}, {"mod", "\\mod {fe}"}, {"max", "\\max({fe})"}, {"min", "\\min({fe})"},
    {"log", "\\log({fe})"}, {"ln", "\\ln({fe})"}, {"exp", "\\exp({fe})"}, {"det", "\\det({fe})"},
    {"gcd", "\\gcd({fe})"}, {"deg", "\\deg({fe})"}, {"hom", "\\hom({fe})"}, {"ker", "\\ker({fe})"},
    {"dim", "\\dim({fe})"}, {"arg", "\\arg({fe})"}, {"inf", "\\inf({fe})"}, {"sup", "\\sup({fe})"},
    {"lim", "\\lim({fe})"}, {"Pr", "\\Pr({fe})"}, {NULL, NULL}};

static const om_kv LIM_FUNC[] = {
    {"lim", "\\lim_{"}, {"max", "\\max_{"}, {"min", "\\min_{"}, {"argmax", "\\operatorname{argmax}_{"},
    {"argmin", "\\operatorname{argmin}_{"}, {NULL, NULL}}; /* each "...%(lim)s}" */

static const om_kv POS[] = {{"top", "\\overline{%s}"}, {"bot", "\\underline{%s}"}, {NULL, NULL}};

static const char *lookup(const om_kv *d, const char *k, size_t n)
{
    for (; d->k; d++)
        if (strlen(d->k) == n && !memcmp(d->k, k, n)) return d->v;
    return NULL;
}

/* get_val(key, default, store): the store's value, else the key; the
 * default when the key is None */
static void get_val(const om_pr *p, int which, const char *dflt, const om_kv *store, ux_buf *o)
{
    const char *v;
    if (!p->set[which]) { ux_buf_puts(o, dflt); return; }
    v = store ? lookup(store, p->val[which].p, p->val[which].n) : NULL;
    if (v) ux_buf_puts(o, v);
    else ux_buf_put(o, p->val[which].p, p->val[which].n);
}

/* latex_s % (e,) when it holds "%s", else latex_s */
static void put_fmt1(const ux_buf *f, const ux_buf *e, ux_buf *o)
{
    size_t i;
    if (!has(f->p ? f->p : "", f->n, "%s")) {
        ux_buf_put(o, f->p ? f->p : "", f->n);
        return;
    }
    for (i = 0; i < f->n; i++) {
        if (f->p[i] == '%' && i + 1 < f->n && f->p[i + 1] == 's') {
            ux_buf_put(o, e->p ? e->p : "", e->n);
            i++;
        } else if (f->p[i] == '%' && i + 1 < f->n && f->p[i + 1] == '%') {
            ux_buf_putc(o, '%');
            i++;
        } else {
            ux_buf_putc(o, f->p[i]);
        }
    }
}

/* the properties child of el called name */
static void props(om_ctx *c, int el, const char *name, om_pr *p)
{
    pr_init(p);
    pr_read(c, last_child(c, el, name), p);
}

/* ------------------------------------------------------------ constructs */

/* do_acc, do_bar and do_groupchr: a template around m:e */
static void do_template(om_ctx *c, int el, const char *prname, int which, const char *dflt, const om_kv *store, int with_text,
                        ux_buf *o)
{
    om_pr p;
    ux_buf f, e;
    props(c, el, prname, &p);
    ux_buf_init(&f);
    ux_buf_init(&e);
    get_val(&p, which, dflt, store, &f);
    child_str(c, el, "e", &e, 1);
    if (with_text) pr_text(&p, o);
    put_fmt1(&f, &e, o);
    ux_buf_free(&f);
    ux_buf_free(&e);
    pr_free(&p);
}

static void do_d(om_ctx *c, int el, ux_buf *o)
{
    om_pr p;
    ux_buf v, sep;
    int k, first = 1;
    char t[32];
    props(c, el, "dPr", &p);
    ux_buf_init(&v);
    ux_buf_init(&sep);
    pr_text(&p, o);
    ux_buf_puts(o, "\\left");
    get_val(&p, PR_BEG, "(", T, &v);
    if (!v.n) ux_buf_putc(o, '.');
    else escape_latex(v.p, v.n, o);
    ux_buf_reset(&v);
    get_val(&p, PR_SEP, "|", T, &v);
    escape_latex(v.p ? v.p : "", v.n, &sep);
    for (k = c->x->n[el].child; k >= 0; k = c->x->n[k].next) {
        int skip = 0;
        if (!is_m(c, k) || strcmp(stag(c, k, t, sizeof t), "e")) continue;
        if (!first) ux_buf_put(o, sep.p ? sep.p : "", sep.n);
        first = 0;
        conv(c, k, "e", o, &skip);
    }
    ux_buf_puts(o, "\\right");
    ux_buf_reset(&v);
    get_val(&p, PR_END, ")", T, &v);
    if (!v.n) ux_buf_putc(o, '.');
    else escape_latex(v.p, v.n, o);
    ux_buf_free(&v);
    ux_buf_free(&sep);
    pr_free(&p);
}

static int py_isspace_at_end(const ux_buf *b, size_t *len)
{
    /* rstrip of ASCII and the common Unicode spaces */
    size_t n = b->n;
    while (n) {
        unsigned char ch = (unsigned char)b->p[n - 1];
        if (ch == ' ' || (ch >= 9 && ch <= 13) || (ch >= 0x1C && ch <= 0x1F)) { n--; continue; }
        if (n >= 2 && (unsigned char)b->p[n - 2] == 0xC2 && (ch == 0x85 || ch == 0xA0)) { n -= 2; continue; }
        if (n >= 3 && (unsigned char)b->p[n - 3] == 0xE3 && (unsigned char)b->p[n - 2] == 0x80 && ch == 0x80) { n -= 3; continue; }
        if (n >= 3 && (unsigned char)b->p[n - 3] == 0xE2 && (unsigned char)b->p[n - 2] == 0x80 &&
            ((ch >= 0x80 && ch <= 0x8A) || ch == 0xA8 || ch == 0xA9 || ch == 0xAF)) { n -= 3; continue; }
        if (n >= 3 && (unsigned char)b->p[n - 3] == 0xE2 && (unsigned char)b->p[n - 2] == 0x81 && ch == 0x9F) { n -= 3; continue; }
        if (n >= 3 && (unsigned char)b->p[n - 3] == 0xE1 && (unsigned char)b->p[n - 2] == 0x9A && ch == 0x80) { n -= 3; continue; }
        break;
    }
    *len = n;
    return n != b->n;
}

/* the value of the script child (sub or sup) without its outer "_{...}" */
static void script(om_ctx *c, int el, const char *key, char marker, ux_buf *o)
{
    ux_buf s;
    ux_buf_init(&s);
    child_str(c, el, key, &s, 0);
    if (s.n >= 3 && s.p[0] == marker && s.p[1] == '{' && s.p[s.n - 1] == '}') ux_buf_put(o, s.p + 2, s.n - 3);
    else ux_buf_put(o, s.p ? s.p : "", s.n);
    ux_buf_free(&s);
}

/* do_ssub, do_ssup, do_ssubsup */
static void do_scripts(om_ctx *c, int el, int sub, int sup, ux_buf *o)
{
    ux_buf base;
    size_t bl;
    ux_buf_init(&base);
    child_str(c, el, "e", &base, 0);
    py_isspace_at_end(&base, &bl);
    if (has(base.p ? base.p : "", bl, "\\frac") || has(base.p ? base.p : "", bl, "\\sqrt")) {
        ux_buf_putc(o, '{');
        ux_buf_put(o, base.p, bl);
        ux_buf_putc(o, '}');
    } else {
        ux_buf_put(o, base.p ? base.p : "", bl);
    }
    if (sub) {
        ux_buf_puts(o, "_{");
        script(c, el, "sub", '_', o);
        ux_buf_putc(o, '}');
    }
    if (sup) {
        ux_buf_puts(o, "^{");
        script(c, el, "sup", '^', o);
        ux_buf_putc(o, '}');
    }
    ux_buf_free(&base);
}

static void do_f(om_ctx *c, int el, ux_buf *o)
{
    int pr = last_child(c, el, "fPr");
    ux_buf num, den;
    const char *f = "\\frac{%(num)s}{%(den)s}";
    om_pr p;
    ux_buf_init(&num);
    ux_buf_init(&den);
    child_str(c, el, "num", &num, 1);
    child_str(c, el, "den", &den, 1);
    pr_init(&p);
    if (pr >= 0) {
        pr_read(c, pr, &p);
        pr_text(&p, o);
        if (p.set[PR_TYPE]) {
            const char *v = p.val[PR_TYPE].p;
            f = !strcmp(v, "bar") ? "\\frac{%(num)s}{%(den)s}" : !strcmp(v, "skw") ? "^{%(num)s}/_{%(den)s}"
              : !strcmp(v, "noBar") ? "\\genfrac{}{}{0pt}{}{%(num)s}{%(den)s}" : !strcmp(v, "lin") ? "{%(num)s}/{%(den)s}" : v;
        }
    }
    for (; *f; f++) {
        if (!strncmp(f, "%(num)s", 7)) { ux_buf_put(o, num.p ? num.p : "", num.n); f += 6; }
        else if (!strncmp(f, "%(den)s", 7)) { ux_buf_put(o, den.p ? den.p : "", den.n); f += 6; }
        else if (f[0] == '%' && f[1] == '%') { ux_buf_putc(o, '%'); f++; }
        else ux_buf_putc(o, *f);
    }
    pr_free(&p);
    ux_buf_free(&num);
    ux_buf_free(&den);
}

static void do_fname(om_ctx *c, int el, ux_buf *o)
{
    int k;
    char t[32];
    size_t start = o->n;
    for (k = c->x->n[el].child; k >= 0; k = c->x->n[k].next) {
        int skip = 0;
        if (!is_m(c, k)) continue;
        stag(c, k, t, sizeof t);
        if (!strcmp(t, "r")) {
            ux_buf r;
            const char *f;
            ux_buf_init(&r);
            do_r(c, k, &r);
            f = lookup(FUNC, r.p ? r.p : "", r.n);
            if (f) ux_buf_puts(o, f);
            else ux_buf_put(o, r.p ? r.p : "", r.n);
            ux_buf_free(&r);
        } else if (t[0] && strlen(t) >= 2 && !strcmp(t + strlen(t) - 2, "Pr")) {
            continue; /* a Pr is not a str */
        } else {
            conv(c, k, t, o, &skip);
        }
    }
    if (!has(o->p ? o->p + start : "", o->n - start, FUNC_PLACE)) ux_buf_puts(o, FUNC_PLACE);
}

static void do_func(om_ctx *c, int el, ux_buf *o)
{
    ux_buf name, e;
    ux_buf_init(&name);
    ux_buf_init(&e);
    child_str(c, el, "fName", &name, 0);
    child_str(c, el, "e", &e, 0);
    if (e.p) {
        ux_buf r;
        size_t i;
        ux_buf_init(&r);
        for (i = 0; i < name.n;) {
            if (i + 4 <= name.n && !memcmp(name.p + i, FUNC_PLACE, 4)) {
                ux_buf_put(&r, e.p, e.n);
                i += 4;
            } else {
                ux_buf_putc(&r, name.p[i++]);
            }
        }
        ux_buf_put(o, r.p ? r.p : "", r.n);
        ux_buf_free(&r);
    } else {
        replace_all(&name, FUNC_PLACE, "");
        ux_buf_put(o, name.p ? name.p : "", name.n);
    }
    ux_buf_free(&name);
    ux_buf_free(&e);
}

static void do_rad(om_ctx *c, int el, ux_buf *o)
{
    ux_buf e, deg;
    int has_deg;
    ux_buf_init(&e);
    ux_buf_init(&deg);
    child_str(c, el, "e", &e, 1);
    has_deg = child_str(c, el, "deg", &deg, 0) && deg.n;
    ux_buf_puts(o, "\\sqrt");
    if (has_deg) {
        ux_buf_putc(o, '[');
        ux_buf_put(o, deg.p, deg.n);
        ux_buf_putc(o, ']');
    }
    ux_buf_putc(o, '{');
    ux_buf_put(o, e.p ? e.p : "", e.n);
    ux_buf_putc(o, '}');
    ux_buf_free(&e);
    ux_buf_free(&deg);
}

/* the m:e (or other tag) children joined with sep */
static void join_tag(om_ctx *c, int el, const char *tag, const char *sep, ux_buf *o)
{
    int k, first = 1;
    char t[32];
    for (k = c->x->n[el].child; k >= 0; k = c->x->n[k].next) {
        int skip = 0;
        if (!is_m(c, k) || strcmp(stag(c, k, t, sizeof t), tag)) continue;
        if (!first) ux_buf_puts(o, sep);
        first = 0;
        conv(c, k, tag, o, &skip);
    }
}

static void do_limlow(om_ctx *c, int el, ux_buf *o)
{
    ux_buf base, lim;
    const char *f;
    ux_buf_init(&base);
    ux_buf_init(&lim);
    child_str(c, el, "e", &base, 0);
    child_str(c, el, "lim", &lim, 0);
    f = lookup(LIM_FUNC, base.p ? base.p : "", base.n);
    if (f) ux_buf_puts(o, f);
    else {
        ux_buf_put(o, base.p ? base.p : "", base.n);
        ux_buf_puts(o, "_{");
    }
    ux_buf_put(o, lim.p ? lim.p : "", lim.n);
    ux_buf_putc(o, '}');
    ux_buf_free(&base);
    ux_buf_free(&lim);
}

static void do_limupp(om_ctx *c, int el, ux_buf *o)
{
    ux_buf_puts(o, "\\overset{");
    child_str(c, el, "lim", o, 1);
    ux_buf_puts(o, "}{");
    child_str(c, el, "e", o, 1);
    ux_buf_putc(o, '}');
}

static void do_lim(om_ctx *c, int el, ux_buf *o)
{
    ux_buf r;
    size_t n, i;
    static const char math[] = "\\<>=+*/^_{}";
    int plain = 1;
    ux_buf_init(&r);
    children(c, el, &r);
    replace_all(&r, "\\rightarrow", "\\to");
    py_isspace_at_end(&r, &n);
    r.n = n;
    if (n >= 2 && r.p[n - 2] == '\\' && r.p[n - 1] == '\\') {
        r.n = n - 2;
        py_isspace_at_end(&r, &n);
        r.n = n;
    }
    for (i = 0; i < r.n && plain; i++)
        if (strchr(math, r.p[i])) plain = 0;
    if (r.n && plain) replace_all(&r, " ", "\\ ");
    ux_buf_put(o, r.p ? r.p : "", r.n);
    ux_buf_free(&r);
}

static void do_m(om_ctx *c, int el, ux_buf *o)
{
    ux_buf_puts(o, "\\begin{matrix}");
    join_tag(c, el, "mr", BRK, o);
    ux_buf_puts(o, "\\end{matrix}");
}

static void do_nary(om_ctx *c, int el, ux_buf *o)
{
    int k;
    char t[32];
    ux_buf res, bo;
    ux_buf_init(&res);
    ux_buf_init(&bo);
    for (k = c->x->n[el].child; k >= 0; k = c->x->n[k].next) {
        int skip = 0;
        if (!is_m(c, k)) continue;
        stag(c, k, t, sizeof t);
        if (!strcmp(t, "naryPr")) {
            om_pr p;
            pr_init(&p);
            pr_read(c, k, &p);
            ux_buf_reset(&bo);
            get_val(&p, PR_CHR, "\\int", CHR_BO, &bo);
            pr_free(&p);
        } else {
            conv(c, k, t, &res, &skip);
        }
    }
    ux_buf_put(o, bo.p ? bo.p : "", bo.n);
    ux_buf_put(o, res.p ? res.p : "", res.n);
    ux_buf_free(&res);
    ux_buf_free(&bo);
}

/* call_method, then process_unknow: the value of a child, appended to o;
 * *skip when it has none */
static void conv(om_ctx *c, int el, const char *tag, ux_buf *o, int *skip)
{
    size_t tl = strlen(tag);
    *skip = 0;
    if (++c->depth > MAX_DEPTH) {
        c->depth--;
        *skip = 1;
        return;
    }
    if (!strcmp(tag, "acc")) do_template(c, el, "accPr", PR_CHR, "\\hat{%s}", CHR, 0, o);
    else if (!strcmp(tag, "r")) do_r(c, el, o);
    else if (!strcmp(tag, "bar")) do_template(c, el, "barPr", PR_POS, "\\overline{%s}", POS, 1, o);
    else if (!strcmp(tag, "sSub")) do_scripts(c, el, 1, 0, o);
    else if (!strcmp(tag, "sSup")) do_scripts(c, el, 0, 1, o);
    else if (!strcmp(tag, "sSubSup")) do_scripts(c, el, 1, 1, o);
    else if (!strcmp(tag, "sub") || !strcmp(tag, "sup")) {
        ux_buf_puts(o, tag[1] == 'u' && tag[2] == 'b' ? "_{" : "^{");
        children(c, el, o);
        ux_buf_putc(o, '}');
    } else if (!strcmp(tag, "f")) do_f(c, el, o);
    else if (!strcmp(tag, "func")) do_func(c, el, o);
    else if (!strcmp(tag, "fName")) do_fname(c, el, o);
    else if (!strcmp(tag, "groupChr")) do_template(c, el, "groupChrPr", PR_CHR, "\\underbrace{%s}", CHR, 1, o);
    else if (!strcmp(tag, "d")) do_d(c, el, o);
    else if (!strcmp(tag, "rad")) do_rad(c, el, o);
    else if (!strcmp(tag, "eqArr")) join_tag(c, el, "e", BRK, o);
    else if (!strcmp(tag, "limLow")) do_limlow(c, el, o);
    else if (!strcmp(tag, "limUpp")) do_limupp(c, el, o);
    else if (!strcmp(tag, "lim")) do_lim(c, el, o);
    else if (!strcmp(tag, "m")) do_m(c, el, o);
    else if (!strcmp(tag, "mr")) join_tag(c, el, "e", "&", o);
    else if (!strcmp(tag, "nary")) do_nary(c, el, o);
    else if (!strcmp(tag, "box") || !strcmp(tag, "num") || !strcmp(tag, "den") || !strcmp(tag, "deg") || !strcmp(tag, "e"))
        children(c, el, o);
    else if (tl >= 2 && !strcmp(tag + tl - 2, "Pr")) {
        om_pr p;
        pr_init(&p);
        pr_read(c, el, &p);
        pr_text(&p, o);
        pr_free(&p);
    } else *skip = 1; /* sPre and the elements docling does not know */
    c->depth--;
}


void ux_omml_latex(const xdom *x, const unsigned char *ns, int m_ns, int omath, ux_buf *out)
{
    om_ctx c;
    ux_buf r;
    size_t i;
    c.x = x;
    c.ns = ns;
    c.m = m_ns;
    c.depth = 0;
    ux_buf_init(&r);
    children(&c, omath, &r);
    for (i = 0; i < r.n; i++) { /* __str__: replace("  ", " ") */
        ux_buf_putc(out, r.p[i]);
        if (r.p[i] == ' ' && i + 1 < r.n && r.p[i + 1] == ' ') i++;
    }
    ux_buf_free(&r);
}
