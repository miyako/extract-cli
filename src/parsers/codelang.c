/* codelang.c - docling's detect_code_language from the content of a block
 * (docling/utils/code_language.py, without a hint).
 *
 * The regular expressions there are matched here by hand, rule by rule and
 * in the same order; each matcher notes the expression it stands for. A
 * word character is an ASCII letter, digit or underscore, or any byte of a
 * non-ASCII character (Python's \w over str is Unicode). */
#include <ctype.h>
#include <string.h>

#include "common.h"

typedef struct {
    const unsigned char *s;
    size_t n;
} cl_text;

static int wch(int c) { return c >= 0x80 || isalnum(c) || c == '_'; }
static int sp(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

static int at(const cl_text *t, size_t i) { return i < t->n ? t->s[i] : -1; }

/* \b at i */
static int wb(const cl_text *t, size_t i)
{
    int a = i > 0 && wch(t->s[i - 1]), b = i < t->n && wch(t->s[i]);
    return a != b;
}

/* the literal w at i (case ignored when ci): its end, or 0 */
static size_t lit(const cl_text *t, size_t i, const char *w, int ci)
{
    size_t k, l = strlen(w);
    if (i + l > t->n) return 0;
    for (k = 0; k < l; k++) {
        int c = t->s[i + k];
        if (ci ? tolower(c) != tolower((unsigned char)w[k]) : c != (unsigned char)w[k]) return 0;
    }
    return i + l;
}

/* \bw\b at i */
static size_t word(const cl_text *t, size_t i, const char *w, int ci)
{
    size_t e;
    if (!wb(t, i) || !(e = lit(t, i, w, ci)) || !wb(t, e)) return 0;
    return e;
}

/* \s* and \s+ (greedy: what follows never starts with a space) */
static size_t ws(const cl_text *t, size_t i)
{
    while (i < t->n && sp(t->s[i])) i++;
    return i;
}
static size_t ws1(const cl_text *t, size_t i)
{
    size_t e = ws(t, i);
    return e > i ? e : 0;
}

/* \w+ */
static size_t ident(const cl_text *t, size_t i)
{
    size_t e = i;
    while (e < t->n && wch(t->s[e])) e++;
    return e > i ? e : 0;
}

static size_t line_end(const cl_text *t, size_t i)
{
    while (i < t->n && t->s[i] != '\n') i++;
    return i;
}

/* the position after ^[ \t]* for the line starting at i */
static size_t indent(const cl_text *t, size_t i)
{
    while (i < t->n && (t->s[i] == ' ' || t->s[i] == '\t')) i++;
    return i;
}

#define EACH_LINE(t, i, b) for (i = 0; i <= (t)->n; i = line_end(t, i) + 1) { size_t b = indent(t, i);
#define END_LINES }

/* ^#![^\n]*?\b(bash|zsh|sh|node|perl|php|python|ruby)[0-9.]*\b on the stripped head */
static const char *shebang(const cl_text *t)
{
    static const char *const words[] = {"bash", "zsh", "sh", "node", "perl", "php", "python", "ruby"};
    static const char *const labels[] = {"Bash", "Bash", "Bash", "JavaScript", "Perl", "PHP", "Python", "Ruby"};
    size_t j, e = line_end(t, 0), k;
    if (!lit(t, 0, "#!", 0)) return NULL;
    for (j = 2; j <= e; j++) {
        if (!wb(t, j)) continue;
        for (k = 0; k < sizeof words / sizeof words[0]; k++) {
            size_t q = lit(t, j, words[k], 0), m;
            if (!q) continue;
            for (m = q; m < t->n && (isdigit(t->s[m]) || t->s[m] == '.'); m++) {}
            for (;; m--) {
                if (wb(t, m)) return labels[k];
                if (m == q) break;
            }
        }
    }
    return NULL;
}

static int php(const cl_text *t) /* <\?php\b */
{
    size_t i, e;
    for (i = 0; i < t->n; i++)
        if ((e = lit(t, i, "<?php", 0)) && wb(t, e)) return 1;
    return 0;
}

/* <!doctype\s+html\b|</(html|head|body)>|<(head|body)[\s>], case ignored */
static int html(const cl_text *t)
{
    size_t i, e;
    for (i = 0; i < t->n; i++) {
        if (t->s[i] != '<') continue;
        if ((e = lit(t, i, "<!doctype", 1)) && (e = ws1(t, e)) && (e = lit(t, e, "html", 1)) && wb(t, e)) return 1;
        if ((e = lit(t, i, "</", 0)) && ((e = lit(t, i + 2, "html", 1)) || (e = lit(t, i + 2, "head", 1)) ||
                                         (e = lit(t, i + 2, "body", 1))) && at(t, e) == '>')
            return 1;
        if (((e = lit(t, i + 1, "head", 1)) || (e = lit(t, i + 1, "body", 1))) && e < t->n && (sp(t->s[e]) || t->s[e] == '>'))
            return 1;
    }
    return 0;
}

/* ^[ \t]*FROM\s+\S+ and ^[ \t]*(RUN|CMD|COPY|ADD|ENTRYPOINT|WORKDIR|ENV|EXPOSE)\b, case ignored */
static int dockerfile(const cl_text *t)
{
    static const char *const dirs[] = {"run", "cmd", "copy", "add", "entrypoint", "workdir", "env", "expose"};
    size_t i, e, k;
    int from = 0, dir = 0;
    EACH_LINE(t, i, b)
        if (!from && (e = lit(t, b, "from", 1)) && (e = ws1(t, e)) && e < t->n && !sp(t->s[e])) from = 1;
        for (k = 0; k < sizeof dirs / sizeof dirs[0] && !dir; k++)
            if ((e = lit(t, b, dirs[k], 1)) && wb(t, e)) dir = 1;
    END_LINES
    return from && dir;
}

/* \bkw\s*\( */
static int call(const cl_text *t, size_t i, const char *kw)
{
    size_t e;
    return wb(t, i) && (e = lit(t, i, kw, 0)) && at(t, ws(t, e)) == '(';
}

/* \bstd::|\bcout\b|\btemplate\s*<|\bnamespace\b */
static int cpp(const cl_text *t)
{
    size_t i, e;
    for (i = 0; i < t->n; i++) {
        if (!wb(t, i)) continue;
        if (lit(t, i, "std::", 0) || word(t, i, "cout", 0) || word(t, i, "namespace", 0)) return 1;
        if ((e = lit(t, i, "template", 0)) && at(t, ws(t, e)) == '<') return 1;
    }
    return 0;
}

/* \bint\s+main\s*\(|\bprintf\s*\(|\bscanf\s*\( */
static int c_lang(const cl_text *t)
{
    size_t i, e;
    for (i = 0; i < t->n; i++) {
        if (!wb(t, i)) continue;
        if ((e = lit(t, i, "int", 0)) && (e = ws1(t, e)) && call(t, e, "main")) return 1;
        if (call(t, i, "printf") || call(t, i, "scanf")) return 1;
    }
    return 0;
}

/* ^[ \t]*package\s+main\b | \bfunc\s+\(\w+\s+\*?\w+\) | \bfmt\.(Print|Println|Printf)\b */
static int go(const cl_text *t)
{
    size_t i, e;
    EACH_LINE(t, i, b)
        if ((e = lit(t, b, "package", 0)) && (e = ws1(t, e)) && word(t, e, "main", 0)) return 1;
    END_LINES
    for (i = 0; i < t->n; i++) {
        if (!wb(t, i)) continue;
        if ((e = lit(t, i, "func", 0)) && (e = ws1(t, e)) && at(t, e) == '(' && (e = ident(t, e + 1)) && (e = ws1(t, e))) {
            if (at(t, e) == '*') e++;
            if ((e = ident(t, e)) && at(t, e) == ')') return 1;
        }
        if ((e = lit(t, i, "fmt.", 0)) && (word(t, e, "Print", 0) || word(t, e, "Println", 0) || word(t, e, "Printf", 0)))
            return 1;
    }
    return 0;
}

/* \bfn\s+main\s*\( | \blet\s+mut\b | \bprintln!\s*\( | \bfn\s+\w+[^\n]*-> */
static int rust(const cl_text *t)
{
    size_t i, e;
    for (i = 0; i < t->n; i++) {
        if (!wb(t, i)) continue;
        if ((e = lit(t, i, "fn", 0)) && (e = ws1(t, e))) {
            size_t q, le;
            if (call(t, e, "main")) return 1;
            if (e < t->n && wch(t->s[e])) {
                le = line_end(t, e);
                for (q = e + 1; q + 1 < le; q++)
                    if (t->s[q] == '-' && t->s[q + 1] == '>') return 1;
            }
        }
        if ((e = lit(t, i, "let", 0)) && (e = ws1(t, e)) && word(t, e, "mut", 0)) return 1;
        if ((e = lit(t, i, "println!", 0)) && at(t, ws(t, e)) == '(') return 1;
    }
    return 0;
}

/* ^[ \t]*def\s+\w+\s*\([^\n]*\)\s*(->[^\n:]+)?: | ^[ \t]*elif\b | \b__name__\b | ^[ \t]*from\s+\S+\s+import\b */
static int python(const cl_text *t)
{
    size_t i, e;
    EACH_LINE(t, i, b)
        if ((e = lit(t, b, "def", 0)) && (e = ws1(t, e)) && (e = ident(t, e)) && at(t, e = ws(t, e)) == '(') {
            size_t le = line_end(t, e), p;
            for (p = e + 1; p < le; p++) {
                size_t q;
                if (t->s[p] != ')') continue;
                q = ws(t, p + 1);
                if (at(t, q) == ':') return 1;
                if (lit(t, q, "->", 0)) {
                    size_t r = q + 2;
                    while (r < t->n && t->s[r] != '\n' && t->s[r] != ':') r++;
                    if (r > q + 2 && at(t, r) == ':') return 1;
                }
            }
        }
        if ((e = lit(t, b, "elif", 0)) && wb(t, e)) return 1;
        if ((e = lit(t, b, "from", 0)) && (e = ws1(t, e)) && e < t->n && !sp(t->s[e])) {
            while (e < t->n && !sp(t->s[e])) e++;
            if ((e = ws1(t, e)) && word(t, e, "import", 0)) return 1;
        }
    END_LINES
    for (i = 0; i < t->n; i++)
        if (word(t, i, "__name__", 0)) return 1;
    return 0;
}

/* \bimport\s+java\. | \bSystem\.out\.print | \bpublic\s+static\s+void\s+main */
static int java(const cl_text *t)
{
    size_t i, e;
    for (i = 0; i < t->n; i++) {
        if (!wb(t, i)) continue;
        if ((e = lit(t, i, "import", 0)) && (e = ws1(t, e)) && lit(t, e, "java.", 0)) return 1;
        if (lit(t, i, "System.out.print", 0)) return 1;
        if ((e = lit(t, i, "public", 0)) && (e = ws1(t, e)) && (e = lit(t, e, "static", 0)) && (e = ws1(t, e)) &&
            (e = lit(t, e, "void", 0)) && (e = ws1(t, e)) && lit(t, e, "main", 0))
            return 1;
    }
    return 0;
}

/* \busing\s+System\b | \bConsole\.(Write|WriteLine)\b | \bnamespace\s+\w+(\.\w+)+\s*[{;] */
static int csharp(const cl_text *t)
{
    size_t i, e;
    for (i = 0; i < t->n; i++) {
        if (!wb(t, i)) continue;
        if ((e = lit(t, i, "using", 0)) && (e = ws1(t, e)) && word(t, e, "System", 0)) return 1;
        if ((e = lit(t, i, "Console.", 0)) && (word(t, e, "Write", 0) || word(t, e, "WriteLine", 0))) return 1;
        if ((e = lit(t, i, "namespace", 0)) && (e = ws1(t, e)) && (e = ident(t, e))) {
            int dots = 0;
            while (at(t, e) == '.' && ident(t, e + 1)) {
                e = ident(t, e + 1);
                dots++;
            }
            if (dots && (at(t, e = ws(t, e)) == '{' || at(t, e) == ';')) return 1;
        }
    }
    return 0;
}

/* SQL's stop words after FROM: \bwhere\b|\bjoin\b|\bgroup\s+by\b|\border\s+by\b|; */
static int sql_stop(const cl_text *t, size_t i)
{
    size_t e;
    if (at(t, i) == ';') return 1;
    if (word(t, i, "where", 1) || word(t, i, "join", 1)) return 1;
    if (((e = word(t, i, "group", 1)) || (e = word(t, i, "order", 1))) && (e = ws1(t, e)) && word(t, e, "by", 1)) return 1;
    return 0;
}

/* the SELECT ... FROM ... WHERE rule from b */
static int sql_select(const cl_text *t, size_t b)
{
    size_t e, le, j, from = 0;
    if (!(e = word(t, b, "select", 1))) return 0;
    le = line_end(t, e);
    for (j = e; j < le && !from; j++)
        if (word(t, j, "from", 1)) from = j;
    if (!from) {
        if (le >= t->n) return 0;
        j = indent(t, le + 1);
        if (!word(t, j, "from", 1)) return 0;
        from = j;
    }
    e = from + 4;
    le = line_end(t, e);
    for (j = e; j < le; j++)
        if (sql_stop(t, j)) return 1;
    return le < t->n && sql_stop(t, indent(t, le + 1));
}

static int sql(const cl_text *t)
{
    size_t i, e, q;
    EACH_LINE(t, i, b)
        if (sql_select(t, b)) return 1;
        /* insert\s+into\s+\w+\s*(\(|values\b|select\b) */
        if ((e = lit(t, b, "insert", 1)) && (e = ws1(t, e)) && (e = lit(t, e, "into", 1)) && (e = ws1(t, e)) &&
            (e = ident(t, e))) {
            e = ws(t, e);
            if (at(t, e) == '(' || ((q = lit(t, e, "values", 1)) && wb(t, q)) || ((q = lit(t, e, "select", 1)) && wb(t, q)))
                return 1;
        }
        /* update\s+\w+\s+set\b[^\n]*?= */
        if ((e = lit(t, b, "update", 1)) && (e = ws1(t, e)) && (e = ident(t, e)) && (e = ws1(t, e)) &&
            (e = lit(t, e, "set", 1)) && wb(t, e)) {
            size_t le = line_end(t, e);
            for (q = e; q < le; q++)
                if (t->s[q] == '=') return 1;
        }
        /* delete\s+from\s+\w+\s*(\bwhere\b|;) */
        if ((e = lit(t, b, "delete", 1)) && (e = ws1(t, e)) && (e = lit(t, e, "from", 1)) && (e = ws1(t, e)) &&
            (e = ident(t, e))) {
            e = ws(t, e);
            if (at(t, e) == ';' || word(t, e, "where", 1)) return 1;
        }
        /* create\s+(table|view|index|database)\s+(if\s+not\s+exists\s+)?\w+\s*(\(|as\b) */
        if ((e = lit(t, b, "create", 1)) && (e = ws1(t, e)) &&
            ((q = lit(t, e, "table", 1)) || (q = lit(t, e, "view", 1)) || (q = lit(t, e, "index", 1)) ||
             (q = lit(t, e, "database", 1))) && (e = ws1(t, q))) {
            size_t starts[2], k, ns = 0, x;
            if ((x = lit(t, e, "if", 1)) && (x = ws1(t, x)) && (x = lit(t, x, "not", 1)) && (x = ws1(t, x)) &&
                (x = lit(t, x, "exists", 1)) && (x = ws1(t, x)))
                starts[ns++] = x;
            starts[ns++] = e;
            for (k = 0; k < ns; k++)
                if ((x = ident(t, starts[k]))) {
                    x = ws(t, x);
                    if (at(t, x) == '(' || ((q = lit(t, x, "as", 1)) && wb(t, q))) return 1;
                }
        }
        /* alter\s+table\s+\w+\s+(add|drop|modify|alter|rename)\b */
        if ((e = lit(t, b, "alter", 1)) && (e = ws1(t, e)) && (e = lit(t, e, "table", 1)) && (e = ws1(t, e)) &&
            (e = ident(t, e)) && (e = ws1(t, e)) &&
            (word(t, e, "add", 1) || word(t, e, "drop", 1) || word(t, e, "modify", 1) || word(t, e, "alter", 1) ||
             word(t, e, "rename", 1)))
            return 1;
        /* drop\s+(table|view|index|database)\s+(if\s+exists\s+)?\w+\s*; */
        if ((e = lit(t, b, "drop", 1)) && (e = ws1(t, e)) &&
            ((q = lit(t, e, "table", 1)) || (q = lit(t, e, "view", 1)) || (q = lit(t, e, "index", 1)) ||
             (q = lit(t, e, "database", 1))) && (e = ws1(t, q))) {
            size_t starts[2], k, ns = 0, x;
            if ((x = lit(t, e, "if", 1)) && (x = ws1(t, x)) && (x = lit(t, x, "exists", 1)) && (x = ws1(t, x))) starts[ns++] = x;
            starts[ns++] = e;
            for (k = 0; k < ns; k++)
                if ((x = ident(t, starts[k])) && at(t, ws(t, x)) == ';') return 1;
        }
    END_LINES
    return 0;
}

/* \b(readonly|public|private|protected)\s+\w+\s*:\s*\w+ | :\s*(string|number|boolean)(\[\])?\s*[;,)=] */
static int typescript(const cl_text *t)
{
    static const char *const mods[] = {"readonly", "public", "private", "protected"};
    static const char *const types[] = {"string", "number", "boolean"};
    size_t i, e, k;
    for (i = 0; i < t->n; i++) {
        if (wb(t, i))
            for (k = 0; k < 4; k++)
                if ((e = lit(t, i, mods[k], 0)) && (e = ws1(t, e)) && (e = ident(t, e)) && at(t, e = ws(t, e)) == ':' &&
                    ident(t, ws(t, e + 1)))
                    return 1;
        if (t->s[i] == ':') {
            size_t b = ws(t, i + 1);
            for (k = 0; k < 3; k++)
                if ((e = lit(t, b, types[k], 0))) {
                    int c;
                    if (lit(t, e, "[]", 0)) e += 2;
                    c = at(t, ws(t, e));
                    if (c == ';' || c == ',' || c == ')' || c == '=') return 1;
                }
        }
    }
    return 0;
}

/* \bconsole\.log\s*\( | \brequire\s*\( | \bmodule\.exports\b | \bdocument\.(getElementById|querySelector)\b */
static int javascript(const cl_text *t)
{
    size_t i, e;
    for (i = 0; i < t->n; i++) {
        if (!wb(t, i)) continue;
        if (call(t, i, "console.log") || call(t, i, "require")) return 1;
        if ((e = lit(t, i, "module.exports", 0)) && wb(t, e)) return 1;
        if ((e = lit(t, i, "document.", 0)) && (word(t, e, "getElementById", 0) || word(t, e, "querySelector", 0))) return 1;
    }
    return 0;
}

/* ----------------------------------------------------------- json.loads */

static size_t jws(const cl_text *t, size_t i)
{
    while (i < t->n && (t->s[i] == ' ' || t->s[i] == '\t' || t->s[i] == '\n' || t->s[i] == '\r')) i++;
    return i;
}

/* the end of the JSON value at i, 0 when there is none */
static size_t jvalue(const cl_text *t, size_t i, int depth)
{
    size_t e;
    int c = at(t, i);
    if (depth > 900) return 0; /* Python stops at its recursion limit */
    if (c == '{' || c == '[') {
        int close = c == '{' ? '}' : ']';
        i = jws(t, i + 1);
        if (at(t, i) == close) return i + 1;
        for (;;) {
            if (c == '{') {
                if (at(t, i) != '"' || !(i = jvalue(t, i, depth + 1))) return 0;
                i = jws(t, i);
                if (at(t, i) != ':') return 0;
                i = jws(t, i + 1);
            }
            if (!(i = jvalue(t, i, depth + 1))) return 0;
            i = jws(t, i);
            if (at(t, i) == close) return i + 1;
            if (at(t, i) != ',') return 0;
            i = jws(t, i + 1);
        }
    }
    if (c == '"') {
        for (i++; i < t->n; i++) {
            int ch = t->s[i];
            if (ch == '"') return i + 1;
            if (ch < 0x20) return 0;
            if (ch == '\\') {
                int x = at(t, ++i);
                if (x == 'u') {
                    int k;
                    for (k = 1; k <= 4; k++)
                        if (!isxdigit(at(t, i + (size_t)k))) return 0;
                    i += 4;
                } else if (!x || !strchr("\"\\/bfnrt", x)) {
                    return 0;
                }
            }
        }
        return 0;
    }
    if ((e = lit(t, i, "true", 0)) || (e = lit(t, i, "false", 0)) || (e = lit(t, i, "null", 0)) ||
        (e = lit(t, i, "NaN", 0)) || (e = lit(t, i, "Infinity", 0)) || (e = lit(t, i, "-Infinity", 0)))
        return e;
    e = i;
    if (at(t, e) == '-') e++;
    if (at(t, e) == '0') e++;
    else if (at(t, e) >= '1' && at(t, e) <= '9')
        while (isdigit(at(t, e))) e++;
    else
        return 0;
    if (at(t, e) == '.' && isdigit(at(t, e + 1))) {
        e++;
        while (isdigit(at(t, e))) e++;
    }
    if (at(t, e) == 'e' || at(t, e) == 'E') {
        size_t q = e + 1;
        if (at(t, q) == '+' || at(t, q) == '-') q++;
        if (isdigit(at(t, q))) {
            while (isdigit(at(t, q))) q++;
            e = q;
        }
    }
    return e;
}

static int looks_json(const cl_text *t)
{
    size_t a = 0, b = t->n, e;
    cl_text s;
    while (a < b && sp(t->s[a])) a++;
    while (b > a && sp(t->s[b - 1])) b--;
    if (a == b || (t->s[a] != '{' && t->s[a] != '[')) return 0;
    s.s = t->s + a;
    s.n = b - a;
    e = jvalue(&s, 0, 0);
    return e && jws(&s, e) == s.n;
}

const char *ux_detect_code_language(const char *str, size_t n)
{
    cl_text t, head;
    const char *l;
    size_t a = 0;
    if (!str || !n) return NULL;
    t.s = (const unsigned char *)str;
    t.n = n;
    while (a < n && sp(t.s[a])) a++;
    if (a == n) return NULL;
    head.s = t.s + a;
    head.n = n - a;
    if ((l = shebang(&head)) != NULL) return l;
    if (php(&t)) return "PHP";
    if (html(&t)) return "HTML";
    if (dockerfile(&t)) return "Dockerfile";
    {
        size_t i;
        for (i = 0; i + 8 <= n; i++)
            if (!memcmp(str + i, "#include", 8)) {
                if (cpp(&t)) return "C++";
                if (c_lang(&t)) return "C";
                break;
            }
    }
    if (go(&t)) return "Go";
    if (rust(&t)) return "Rust";
    if (python(&t)) return "Python";
    if (java(&t)) return "Java";
    if (csharp(&t)) return "C#";
    if (sql(&t)) return "SQL";
    if (typescript(&t)) return "TypeScript";
    if (javascript(&t)) return "JavaScript";
    if (looks_json(&t)) return "JSON";
    return NULL;
}
