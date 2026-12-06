/* pdf_obj.c - PDF objects: lexer, cross-reference tables and streams,
 * object streams, repair of broken files, stream filters and the
 * standard security handler (RC4 40-128, AES-128, AES-256 R5/R6). */
#include <stdlib.h>
#include <string.h>

#include "extract/crypto.h"
#include "extract/zip.h"
#include "pdf_internal.h"

#define PDF_MAX_OBJECTS ((size_t)8000000)

/* ------------------------------------------------------------- lexer */

static int is_ws(int c) { return c == 0 || c == 9 || c == 10 || c == 12 || c == 13 || c == 32; }
static int is_delim(int c)
{
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}' ||
           c == '/' || c == '%';
}
static int is_regular(int c) { return !is_ws(c) && !is_delim(c); }
static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void pdf_lex_skip_ws(pdf_lex *l)
{
    while (l->pos < l->n) {
        int c = l->s[l->pos];
        if (is_ws(c)) l->pos++;
        else if (c == '%') {
            while (l->pos < l->n && l->s[l->pos] != '\n' && l->s[l->pos] != '\r') l->pos++;
        } else break;
    }
}

static pdf_obj *new_obj(ux_arena *a, pdf_type t)
{
    pdf_obj *o = (pdf_obj *)ux_arena_alloc(a, sizeof *o);
    if (o) o->t = t;
    return o;
}

static pdf_obj *lex_string(pdf_lex *l, ux_arena *a)
{
    ux_buf b;
    int depth = 1;
    pdf_obj *o;
    ux_buf_init(&b);
    l->pos++; /* ( */
    while (l->pos < l->n) {
        int c = l->s[l->pos++];
        if (c == '(') depth++;
        else if (c == ')') {
            if (--depth == 0) break;
        } else if (c == '\\') {
            if (l->pos >= l->n) break;
            c = l->s[l->pos++];
            switch (c) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case '\r':
                if (l->pos < l->n && l->s[l->pos] == '\n') l->pos++;
                continue;
            case '\n': continue;
            default:
                if (c >= '0' && c <= '7') {
                    int v = c - '0', k;
                    for (k = 0; k < 2 && l->pos < l->n && l->s[l->pos] >= '0' && l->s[l->pos] <= '7'; k++)
                        v = v * 8 + (l->s[l->pos++] - '0');
                    c = v & 255;
                }
                break;
            }
        } else if (c == '\r') { /* EOL in a literal string reads as LF */
            if (l->pos < l->n && l->s[l->pos] == '\n') l->pos++;
            c = '\n';
        }
        ux_buf_putc(&b, (char)c);
    }
    o = new_obj(a, PO_STR);
    if (o) {
        o->u.s.p = (uint8_t *)ux_arena_strndup(a, b.p ? b.p : "", b.n);
        o->u.s.n = b.n;
        if (!o->u.s.p || b.oom) o = NULL;
    }
    ux_buf_free(&b);
    return o;
}

static pdf_obj *lex_hexstring(pdf_lex *l, ux_arena *a)
{
    size_t start = ++l->pos, n = 0, k;
    int hi = -1;
    pdf_obj *o;
    uint8_t *p;
    while (l->pos < l->n && l->s[l->pos] != '>') l->pos++;
    p = (uint8_t *)ux_arena_alloc(a, (l->pos - start) / 2 + 2);
    if (!p) return NULL;
    for (k = start; k < l->pos; k++) {
        int v = hexval(l->s[k]);
        if (v < 0) continue;
        if (hi < 0) hi = v;
        else {
            p[n++] = (uint8_t)(hi << 4 | v);
            hi = -1;
        }
    }
    if (hi >= 0) p[n++] = (uint8_t)(hi << 4);
    if (l->pos < l->n) l->pos++;
    o = new_obj(a, PO_STR);
    if (!o) return NULL;
    o->u.s.p = p;
    o->u.s.n = n;
    return o;
}

static pdf_obj *lex_name(pdf_lex *l, ux_arena *a)
{
    size_t start = ++l->pos, n = 0, k;
    char *p;
    pdf_obj *o;
    while (l->pos < l->n && is_regular(l->s[l->pos])) l->pos++;
    p = (char *)ux_arena_alloc(a, l->pos - start + 1);
    if (!p) return NULL;
    for (k = start; k < l->pos; k++) {
        if (l->s[k] == '#' && k + 2 < l->pos && hexval(l->s[k + 1]) >= 0 && hexval(l->s[k + 2]) >= 0) {
            p[n++] = (char)(hexval(l->s[k + 1]) << 4 | hexval(l->s[k + 2]));
            k += 2;
        } else p[n++] = (char)l->s[k];
    }
    p[n] = 0;
    o = new_obj(a, PO_NAME);
    if (!o) return NULL;
    o->u.s.p = (uint8_t *)p;
    o->u.s.n = n;
    return o;
}

static pdf_obj *lex_number(const char *s, size_t n, ux_arena *a)
{
    size_t k = 0;
    int neg = 0, real = 0, digits = 0;
    long long iv = 0;
    double rv = 0, scale = 0.1;
    pdf_obj *o;
    while (k < n && (s[k] == '+' || s[k] == '-')) neg ^= s[k++] == '-';
    for (; k < n; k++) {
        if (s[k] >= '0' && s[k] <= '9') {
            digits++;
            if (real) {
                rv += (s[k] - '0') * scale;
                scale *= 0.1;
            } else {
                if (iv < 100000000000000000LL) iv = iv * 10 + (s[k] - '0');
                rv = rv * 10 + (s[k] - '0');
            }
        } else if (s[k] == '.' && !real) real = 1;
        else break; /* trailing junk such as "1.2.3" or "5-" is ignored */
    }
    if (!digits) return NULL;
    o = new_obj(a, real ? PO_REAL : PO_INT);
    if (!o) return NULL;
    if (real) o->u.r = neg ? -rv : rv;
    else o->u.i = neg ? -iv : iv;
    return o;
}

static int looks_numeric(const uint8_t *s, size_t n)
{
    size_t k = 0;
    int d = 0;
    while (k < n && (s[k] == '+' || s[k] == '-')) k++;
    for (; k < n; k++) {
        if (s[k] >= '0' && s[k] <= '9') d = 1;
        else if (s[k] != '.') return d && k > 0; /* "12abc": number with junk */
    }
    return d;
}

/* An unsigned integer token at the current position, without consuming. */
static int peek_uint(const pdf_lex *l, size_t at, size_t *val, size_t *end)
{
    size_t k = at, v = 0;
    while (k < l->n && is_ws(l->s[k])) k++;
    if (k >= l->n || l->s[k] < '0' || l->s[k] > '9') return 0;
    while (k < l->n && l->s[k] >= '0' && l->s[k] <= '9') {
        if (v < ((size_t)1 << 40)) v = v * 10 + (size_t)(l->s[k] - '0');
        k++;
    }
    if (k < l->n && is_regular(l->s[k])) return 0;
    *val = v;
    *end = k;
    return 1;
}

static int add_item(ux_arena *a, pdf_obj ***v, size_t *n, size_t *cap, pdf_obj *o)
{
    if (*n == *cap) {
        size_t nc = *cap ? *cap * 2 : 8;
        pdf_obj **nv = (pdf_obj **)ux_arena_realloc(a, *v, *cap * sizeof **v, nc * sizeof **v);
        if (!nv) return -1;
        *v = nv;
        *cap = nc;
    }
    (*v)[(*n)++] = o;
    return 0;
}

int pdf_lex_next(pdf_lex *l, ux_arena *a, int depth, int refs, pdf_tok *t)
{
    int c;
    memset(t, 0, sizeof *t);
    pdf_lex_skip_ws(l);
    if (l->pos >= l->n) return PT_EOF;
    c = l->s[l->pos];
    if (c == '(') {
        t->obj = lex_string(l, a);
    } else if (c == '<' && l->pos + 1 < l->n && l->s[l->pos + 1] == '<') {
        pdf_obj *o = new_obj(a, PO_DICT);
        size_t cap = 0, capk = 0, nk = 0;
        l->pos += 2;
        if (!o) return PT_EOF;
        if (depth <= 0) return PT_EOF;
        for (;;) {
            pdf_tok kt, vt;
            pdf_lex_skip_ws(l);
            if (l->pos >= l->n) break;
            if (l->s[l->pos] == '>') {
                l->pos += (l->pos + 1 < l->n && l->s[l->pos + 1] == '>') ? 2 : 1;
                break;
            }
            if (pdf_lex_next(l, a, depth - 1, refs, &kt) == PT_EOF) break;
            if (kt.kind != PT_OBJ || !kt.obj || kt.obj->t != PO_NAME) {
                /* a stray token: stop at keywords that end the object */
                if (kt.kind == PT_KW && (kt.kwn == 6 && !memcmp(kt.kw, "stream", 6))) {
                    l->pos -= 6;
                    break;
                }
                if (kt.kind == PT_KW && kt.kwn == 6 && !memcmp(kt.kw, "endobj", 6)) {
                    l->pos -= 6;
                    break;
                }
                continue;
            }
            if (pdf_lex_next(l, a, depth - 1, refs, &vt) == PT_EOF) break;
            if (vt.kind != PT_OBJ || !vt.obj) {
                if (vt.kind == PT_KW && ((vt.kwn == 6 && !memcmp(vt.kw, "endobj", 6)) ||
                                         (vt.kwn == 6 && !memcmp(vt.kw, "stream", 6)))) {
                    l->pos -= 6;
                    break;
                }
                continue;
            }
            if (nk == capk) {
                size_t nc = capk ? capk * 2 : 8;
                char **nkv = (char **)ux_arena_realloc(a, o->u.d.k, capk * sizeof(char *), nc * sizeof(char *));
                if (!nkv) return PT_EOF;
                o->u.d.k = nkv;
                capk = nc;
            }
            o->u.d.k[nk++] = (char *)kt.obj->u.s.p;
            if (add_item(a, &o->u.d.v, &o->u.d.n, &cap, vt.obj)) return PT_EOF;
        }
        t->obj = o;
    } else if (c == '<') {
        t->obj = lex_hexstring(l, a);
    } else if (c == '[') {
        pdf_obj *o = new_obj(a, PO_ARR);
        size_t cap = 0;
        l->pos++;
        if (!o || depth <= 0) return PT_EOF;
        for (;;) {
            pdf_tok it;
            pdf_lex_skip_ws(l);
            if (l->pos >= l->n) break;
            if (l->s[l->pos] == ']') {
                l->pos++;
                break;
            }
            if (pdf_lex_next(l, a, depth - 1, refs, &it) == PT_EOF) break;
            if (it.kind == PT_KW) {
                if (it.kwn == 6 && (!memcmp(it.kw, "endobj", 6) || !memcmp(it.kw, "stream", 6))) {
                    l->pos -= 6;
                    break;
                }
                continue; /* stray keyword inside an array */
            }
            if (it.obj && add_item(a, &o->u.a.v, &o->u.a.n, &cap, it.obj)) return PT_EOF;
        }
        t->obj = o;
    } else if (c == '/') {
        t->obj = lex_name(l, a);
    } else if (c == ')' || c == '>' || c == ']' || c == '}' || c == '{') {
        /* stray delimiter; '{' '}' are keywords (PostScript procedures in CMaps) */
        t->kind = PT_KW;
        t->kw = (const char *)l->s + l->pos;
        t->kwn = 1;
        l->pos++;
        return PT_KW;
    } else {
        size_t start = l->pos;
        while (l->pos < l->n && is_regular(l->s[l->pos])) l->pos++;
        if (looks_numeric(l->s + start, l->pos - start)) {
            size_t g, e1;
            int is_int = 1;
            size_t k;
            for (k = start; k < l->pos; k++)
                if (l->s[k] == '.') is_int = 0;
            /* n g R */
            if (refs && is_int && l->s[start] != '-' && l->s[start] != '+' && peek_uint(l, l->pos, &g, &e1)) {
                size_t k2 = e1;
                while (k2 < l->n && is_ws(l->s[k2])) k2++;
                if (k2 < l->n && l->s[k2] == 'R' && (k2 + 1 >= l->n || !is_regular(l->s[k2 + 1]))) {
                    pdf_obj *o = new_obj(a, PO_REF);
                    size_t num = 0;
                    for (k = start; k < l->pos; k++)
                        if (num < ((size_t)1 << 40)) num = num * 10 + (size_t)(l->s[k] - '0');
                    if (!o) return PT_EOF;
                    o->u.ref.num = num > 0xffffffffu ? 0xffffffffu : (uint32_t)num;
                    o->u.ref.gen = g > 0xffffffffu ? 0xffffffffu : (uint32_t)g;
                    l->pos = k2 + 1;
                    t->kind = PT_OBJ;
                    t->obj = o;
                    return PT_OBJ;
                }
            }
            t->obj = lex_number((const char *)l->s + start, l->pos - start, a);
        } else {
            size_t n = l->pos - start;
            const char *s = (const char *)l->s + start;
            if (n == 0) { /* cannot happen: is_regular failed on a non-delimiter */
                l->pos++;
                return pdf_lex_next(l, a, depth, refs, t);
            }
            if (n == 4 && !memcmp(s, "true", 4)) {
                t->obj = new_obj(a, PO_BOOL);
                if (t->obj) t->obj->u.b = 1;
            } else if (n == 5 && !memcmp(s, "false", 5)) {
                t->obj = new_obj(a, PO_BOOL);
            } else if (n == 4 && !memcmp(s, "null", 4)) {
                t->obj = new_obj(a, PO_NULL);
            } else {
                t->kind = PT_KW;
                t->kw = s;
                t->kwn = n;
                return PT_KW;
            }
        }
    }
    t->kind = PT_OBJ;
    if (!t->obj) t->obj = new_obj(a, PO_NULL);
    return PT_OBJ;
}

void pdf_lex_skip_inline_image(pdf_lex *l)
{
    /* data starts after one white-space byte; it ends at "EI" between
     * white space (filters make false positives rare) */
    size_t k = l->pos + 1;
    while (k + 2 <= l->n) {
        if (l->s[k] == 'E' && l->s[k + 1] == 'I' && is_ws(l->s[k - 1]) && (k + 2 == l->n || is_ws(l->s[k + 2]) ||
                                                                        is_delim(l->s[k + 2]))) {
            l->pos = k + 2;
            return;
        }
        k++;
    }
    l->pos = l->n;
}

/* ----------------------------------------------------- object access */

pdf_obj *pdf_dget_raw(pdf_obj *d, const char *key)
{
    size_t i;
    if (!d || (d->t != PO_DICT && d->t != PO_STREAM)) return NULL;
    for (i = 0; i < d->u.d.n; i++)
        if (!strcmp(d->u.d.k[i], key)) return d->u.d.v[i];
    return NULL;
}

pdf_obj *pdf_res(pdf *p, pdf_obj *o)
{
    int hops = 0;
    while (o && o->t == PO_REF && hops++ < 32) o = pdf_get(p, o->u.ref.num);
    if (o && o->t == PO_REF) return NULL;
    return o;
}

pdf_obj *pdf_dget(pdf *p, pdf_obj *d, const char *key) { return pdf_res(p, pdf_dget_raw(d, key)); }

int pdf_is_name(const pdf_obj *o, const char *name)
{
    return o && o->t == PO_NAME && !strcmp((const char *)o->u.s.p, name);
}

int pdf_num(const pdf_obj *o, double *v)
{
    if (!o) return 0;
    if (o->t == PO_INT) {
        *v = (double)o->u.i;
        return 1;
    }
    if (o->t == PO_REAL) {
        *v = o->u.r;
        return 1;
    }
    return 0;
}

long long pdf_int_or(pdf *p, pdf_obj *o, long long dflt)
{
    o = pdf_res(p, o);
    if (o && o->t == PO_INT) return o->u.i;
    if (o && o->t == PO_REAL) return (long long)o->u.r;
    return dflt;
}

double pdf_num_or(pdf *p, pdf_obj *o, double dflt)
{
    double v;
    o = pdf_res(p, o);
    return pdf_num(o, &v) ? v : dflt;
}

/* --------------------------------------------------------- decryption */

static void obj_key(const pdf *p, uint32_t num, uint32_t gen, int aes, uint8_t *key, size_t *klen)
{
    uint8_t buf[32 + 9];
    uint8_t md[16];
    size_t n = p->keylen;
    if (p->crypt_r >= 5) {
        memcpy(key, p->key, 32);
        *klen = 32;
        return;
    }
    memcpy(buf, p->key, n);
    buf[n++] = (uint8_t)num;
    buf[n++] = (uint8_t)(num >> 8);
    buf[n++] = (uint8_t)(num >> 16);
    buf[n++] = (uint8_t)gen;
    buf[n++] = (uint8_t)(gen >> 8);
    if (aes) {
        memcpy(buf + n, "sAlT", 4);
        n += 4;
    }
    ux_md5(buf, n, md);
    *klen = p->keylen + 5 > 16 ? 16 : p->keylen + 5;
    memcpy(key, md, *klen);
}

/* Decrypt buf in place; returns the new length (AES strips IV and padding). */
static size_t decrypt(const pdf *p, int method, uint32_t num, uint32_t gen, uint8_t *buf, size_t n)
{
    uint8_t key[32];
    size_t klen;
    if (method == PDF_CRYPT_NONE) return n;
    obj_key(p, num, gen, method == PDF_CRYPT_AESV2, key, &klen);
    if (method == PDF_CRYPT_RC4) {
        ux_rc4 r;
        ux_rc4_init(&r, key, klen);
        ux_rc4_crypt(&r, buf, n);
        return n;
    } else {
        ux_aes a;
        uint8_t iv[16];
        size_t body;
        if (n < 32 || ux_aes_init(&a, key, method == PDF_CRYPT_AESV3 ? 32 : 16)) return 0;
        memcpy(iv, buf, 16);
        body = (n - 16) & ~(size_t)15;
        memmove(buf, buf + 16, body);
        ux_aes_cbc_decrypt(&a, iv, buf, body);
        if (body && buf[body - 1] >= 1 && buf[body - 1] <= 16) body -= buf[body - 1];
        return body;
    }
}

static void decrypt_strings(pdf *p, pdf_obj *o, uint32_t num, uint32_t gen, int depth)
{
    size_t i;
    if (!o || depth > 64) return;
    switch (o->t) {
    case PO_STR:
        o->u.s.n = decrypt(p, p->str_method, num, gen, o->u.s.p, o->u.s.n);
        o->u.s.p[o->u.s.n] = 0;
        break;
    case PO_ARR:
        for (i = 0; i < o->u.a.n; i++) decrypt_strings(p, o->u.a.v[i], num, gen, depth + 1);
        break;
    case PO_DICT:
    case PO_STREAM:
        for (i = 0; i < o->u.d.n; i++) decrypt_strings(p, o->u.d.v[i], num, gen, depth + 1);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------ indirect objects */

static size_t find_bytes(const uint8_t *s, size_t n, size_t from, const char *pat)
{
    size_t m = strlen(pat), k;
    if (m > n) return (size_t)-1;
    for (k = from; k + m <= n; k++)
        if (s[k] == (uint8_t)pat[0] && !memcmp(s + k, pat, m)) return k;
    return (size_t)-1;
}

/* Parse "num gen obj <object> [stream ...]" at off. */
static pdf_obj *parse_indirect(pdf *p, size_t off, uint32_t want, int check)
{
    pdf_lex l;
    pdf_tok t;
    size_t num, gen, e;
    pdf_obj *o;
    if (off >= p->len) return NULL;
    l.s = p->data;
    l.n = p->len;
    l.pos = off;
    if (!peek_uint(&l, l.pos, &num, &e)) return NULL;
    l.pos = e;
    if (!peek_uint(&l, l.pos, &gen, &e)) return NULL;
    l.pos = e;
    pdf_lex_skip_ws(&l);
    if (l.pos + 3 > l.n || memcmp(l.s + l.pos, "obj", 3)) return NULL;
    if (check && num != want) return NULL;
    l.pos += 3;
    if (pdf_lex_next(&l, &p->arena, p->max_depth, 1, &t) != PT_OBJ || !t.obj) return NULL;
    o = t.obj;
    if (o->t == PO_DICT) {
        size_t save = l.pos;
        pdf_lex_skip_ws(&l);
        if (l.pos + 6 <= l.n && !memcmp(l.s + l.pos, "stream", 6)) {
            size_t start = l.pos + 6, len;
            long long declared;
            if (start < l.n && l.s[start] == '\r') start++;
            if (start < l.n && l.s[start] == '\n') start++;
            o->t = PO_STREAM;
            o->soff = start;
            o->onum = (uint32_t)num;
            o->ogen = (uint32_t)gen;
            /* /Length may be indirect; it is checked against "endstream" */
            declared = -1;
            {
                pdf_obj *lo = pdf_dget_raw(o, "Length");
                if (lo && lo->t == PO_INT) declared = lo->u.i;
                else if (lo && lo->t == PO_REF && lo->u.ref.num != num) {
                    pdf_obj *r = pdf_res(p, lo);
                    if (r && r->t == PO_INT) declared = r->u.i;
                }
            }
            len = (size_t)-1;
            if (declared >= 0 && (size_t)declared <= l.n - start) {
                size_t k = start + (size_t)declared;
                while (k < l.n && is_ws(l.s[k])) k++;
                if (k + 9 <= l.n && !memcmp(l.s + k, "endstream", 9)) len = (size_t)declared;
            }
            if (len == (size_t)-1) {
                size_t k = find_bytes(l.s, l.n, start, "endstream");
                if (k == (size_t)-1) k = l.n;
                len = k - start;
                if (len && l.s[start + len - 1] == '\n') len--;
                if (len && l.s[start + len - 1] == '\r') len--;
            }
            o->slen = len;
        } else {
            l.pos = save;
        }
    }
    return o;
}

static int load_objstm(pdf *p, uint32_t stmnum);
static int repair(pdf *p);

pdf_obj *pdf_get(pdf *p, uint32_t num)
{
    pdf_xent *x;
    pdf_obj *o = NULL;
    if (num >= p->nx) return NULL;
    if (p->cache[num]) return p->cache[num];
    if (p->busy[num]) return NULL;
    x = &p->x[num];
    p->busy[num] = 1;
    if (x->type == 1) {
        o = parse_indirect(p, (size_t)x->off, num, 1);
        if (!o && !p->repaired) {
            /* a wrong offset: rebuild the table once and retry */
            p->busy[num] = 0;
            repair(p);
            if (num >= p->nx) return NULL;
            return pdf_get(p, num);
        }
        if (o && p->crypt_r && num != p->encrypt_num) {
            int is_xref = o->t == PO_STREAM && pdf_is_name(pdf_dget_raw(o, "Type"), "XRef");
            if (!is_xref) decrypt_strings(p, o, num, x->gen, 0);
        }
    } else if (x->type == 2 && x->off < p->nx && x->off != num) {
        p->busy[num] = 0;
        if (load_objstm(p, (uint32_t)x->off) == 0) o = p->cache[num];
        p->busy[num] = 1;
    }
    p->busy[num] = 0;
    if (o) p->cache[num] = o;
    return o;
}

static int load_objstm(pdf *p, uint32_t stmnum)
{
    pdf_obj *s = pdf_get(p, stmnum);
    ux_buf b;
    pdf_lex l;
    long long n, first, i;
    size_t *nums, *offs;
    if (!s || s->t != PO_STREAM || p->busy[stmnum]) return -1;
    n = pdf_int_or(p, pdf_dget_raw(s, "N"), 0);
    first = pdf_int_or(p, pdf_dget_raw(s, "First"), 0);
    if (n <= 0 || n > 1000000 || first < 0) return -1;
    ux_buf_init(&b);
    p->busy[stmnum] = 1;
    pdf_stream(p, s, &b);
    p->busy[stmnum] = 0;
    if (b.oom || (size_t)first > b.n) {
        ux_buf_free(&b);
        return -1;
    }
    nums = (size_t *)malloc((size_t)n * sizeof(size_t));
    offs = (size_t *)malloc((size_t)n * sizeof(size_t));
    if (!nums || !offs) {
        free(nums);
        free(offs);
        ux_buf_free(&b);
        return -1;
    }
    l.s = (const uint8_t *)b.p;
    l.n = (size_t)first;
    l.pos = 0;
    for (i = 0; i < n; i++) {
        size_t e;
        if (!peek_uint(&l, l.pos, &nums[i], &e)) break;
        l.pos = e;
        if (!peek_uint(&l, l.pos, &offs[i], &e)) break;
        l.pos = e;
    }
    n = i;
    for (i = 0; i < n; i++) {
        pdf_tok t;
        size_t on = nums[i];
        if (on >= p->nx || p->cache[on]) continue;
        /* only objects the xref places in this stream (or unknown ones) */
        if (p->x[on].type == 1 || (p->x[on].type == 2 && p->x[on].off != stmnum)) continue;
        l.s = (const uint8_t *)b.p;
        l.n = b.n;
        l.pos = (size_t)first + offs[i];
        if (l.pos >= l.n) continue;
        if (pdf_lex_next(&l, &p->arena, p->max_depth, 1, &t) == PT_OBJ && t.obj) p->cache[on] = t.obj;
    }
    free(nums);
    free(offs);
    ux_buf_free(&b);
    return 0;
}

/* ------------------------------------------------------------- xref */

static int xref_grow(pdf *p, size_t need)
{
    size_t nn;
    pdf_xent *nx;
    pdf_obj **nc;
    uint8_t *nb;
    if (need <= p->nx) return 0;
    if (need > PDF_MAX_OBJECTS) return -1;
    nn = p->nx ? p->nx : 64;
    while (nn < need) nn *= 2;
    if (nn > PDF_MAX_OBJECTS) nn = PDF_MAX_OBJECTS;
    nx = (pdf_xent *)realloc(p->x, nn * sizeof *nx);
    if (!nx) return -1;
    p->x = nx;
    nc = (pdf_obj **)realloc(p->cache, nn * sizeof *nc);
    if (!nc) return -1;
    p->cache = nc;
    nb = (uint8_t *)realloc(p->busy, nn);
    if (!nb) return -1;
    p->busy = nb;
    memset(p->x + p->nx, 0, (nn - p->nx) * sizeof *nx);
    memset(p->cache + p->nx, 0, (nn - p->nx) * sizeof *nc);
    memset(p->busy + p->nx, 0, nn - p->nx);
    p->nx = nn;
    return 0;
}

/* Newer sections are read first, so an entry is set only once. */
static void xref_set(pdf *p, size_t num, int type, uint64_t off, uint32_t gen, uint8_t *set)
{
    (void)set;
    if (xref_grow(p, num + 1)) return;
    if (p->x[num].type || p->x[num].gen == 0xffffffffu) return; /* already decided */
    if (type == 0) {
        p->x[num].gen = 0xffffffffu; /* marks "free in a newer section" */
        return;
    }
    p->x[num].type = (uint8_t)type;
    p->x[num].off = off;
    p->x[num].gen = gen;
}

static void merge_trailer(pdf *p, pdf_obj *t)
{
    static const char *const keys[] = {"Root", "Info", "Encrypt", "ID"};
    size_t i;
    if (!t || (t->t != PO_DICT && t->t != PO_STREAM)) return;
    if (!p->trailer) {
        p->trailer = new_obj(&p->arena, PO_DICT);
        if (!p->trailer) return;
    }
    for (i = 0; i < 4; i++) {
        pdf_obj *v = pdf_dget_raw(t, keys[i]);
        size_t cap;
        char **nk;
        if (!v || pdf_dget_raw(p->trailer, keys[i])) continue;
        cap = p->trailer->u.d.n;
        nk = (char **)ux_arena_realloc(&p->arena, p->trailer->u.d.k, cap * sizeof(char *), (cap + 1) * sizeof(char *));
        if (!nk) return;
        p->trailer->u.d.k = nk;
        nk[cap] = (char *)keys[i];
        {
            pdf_obj **nv = (pdf_obj **)ux_arena_realloc(&p->arena, p->trailer->u.d.v, cap * sizeof(pdf_obj *),
                                                        (cap + 1) * sizeof(pdf_obj *));
            if (!nv) return;
            p->trailer->u.d.v = nv;
            nv[cap] = v;
        }
        p->trailer->u.d.n = cap + 1;
    }
}

static int read_xref_table(pdf *p, pdf_lex *l, pdf_obj **trailer)
{
    for (;;) {
        size_t first, count, e, i;
        pdf_lex_skip_ws(l);
        if (l->pos + 7 <= l->n && !memcmp(l->s + l->pos, "trailer", 7)) {
            pdf_tok t;
            l->pos += 7;
            if (pdf_lex_next(l, &p->arena, p->max_depth, 1, &t) != PT_OBJ || !t.obj || t.obj->t != PO_DICT)
                return -1;
            *trailer = t.obj;
            return 0;
        }
        if (!peek_uint(l, l->pos, &first, &e)) return -1;
        l->pos = e;
        if (!peek_uint(l, l->pos, &count, &e)) return -1;
        l->pos = e;
        if (count > PDF_MAX_OBJECTS || first > PDF_MAX_OBJECTS) return -1;
        for (i = 0; i < count; i++) {
            size_t off, gen;
            int type;
            pdf_lex_skip_ws(l);
            if (!peek_uint(l, l->pos, &off, &e)) return -1;
            l->pos = e;
            if (!peek_uint(l, l->pos, &gen, &e)) return -1;
            l->pos = e;
            pdf_lex_skip_ws(l);
            if (l->pos >= l->n) return -1;
            type = l->s[l->pos] == 'n' ? 1 : 0;
            l->pos++;
            /* a common error: subsections numbered from 1 instead of 0 */
            if (type == 1 && off == 0) type = 0;
            xref_set(p, first + i, type, off, (uint32_t)gen, NULL);
        }
    }
}

static int read_xref_stream(pdf *p, pdf_obj *s)
{
    pdf_obj *w = pdf_dget(p, s, "W"), *idx = pdf_dget(p, s, "Index");
    long long size = pdf_int_or(p, pdf_dget_raw(s, "Size"), 0);
    int wv[3], i;
    size_t rec, k, pos = 0;
    ux_buf b;
    if (!w || w->t != PO_ARR || w->u.a.n < 3) return -1;
    for (i = 0; i < 3; i++) {
        wv[i] = (int)pdf_int_or(p, w->u.a.v[i], 0);
        if (wv[i] < 0 || wv[i] > 8) return -1;
    }
    rec = (size_t)(wv[0] + wv[1] + wv[2]);
    if (!rec) return -1;
    ux_buf_init(&b);
    if (pdf_stream(p, s, &b) && !b.n) {
        ux_buf_free(&b);
        return -1;
    }
    for (k = 0;; k += 2) {
        long long first, count, j;
        if (idx && idx->t == PO_ARR) {
            if (k + 1 >= idx->u.a.n) break;
            first = pdf_int_or(p, idx->u.a.v[k], 0);
            count = pdf_int_or(p, idx->u.a.v[k + 1], 0);
        } else {
            if (k) break;
            first = 0;
            count = size;
        }
        if (first < 0 || count < 0 || (size_t)first > PDF_MAX_OBJECTS || (size_t)count > PDF_MAX_OBJECTS) break;
        for (j = 0; j < count && pos + rec <= b.n; j++) {
            uint64_t f[3];
            int q, m;
            const uint8_t *r = (const uint8_t *)b.p + pos;
            for (q = 0; q < 3; q++) {
                f[q] = 0;
                for (m = 0; m < wv[q]; m++) f[q] = f[q] << 8 | *r++;
            }
            if (wv[0] == 0) f[0] = 1;
            pos += rec;
            if (f[0] == 1) xref_set(p, (size_t)(first + j), 1, f[1], (uint32_t)f[2], NULL);
            else if (f[0] == 2) xref_set(p, (size_t)(first + j), 2, f[1], (uint32_t)f[2], NULL);
            else if (f[0] == 0) xref_set(p, (size_t)(first + j), 0, 0, 0, NULL);
        }
    }
    ux_buf_free(&b);
    return 0;
}

static int read_xref_chain(pdf *p, size_t off)
{
    size_t seen[64];
    int nseen = 0, i;
    while (off && off < p->len && nseen < 64) {
        pdf_lex l;
        pdf_obj *trailer = NULL;
        for (i = 0; i < nseen; i++)
            if (seen[i] == off) return 0; /* loop */
        seen[nseen++] = off;
        l.s = p->data;
        l.n = p->len;
        l.pos = off;
        pdf_lex_skip_ws(&l);
        if (l.pos + 4 <= l.n && !memcmp(l.s + l.pos, "xref", 4)) {
            pdf_obj *xs;
            l.pos += 4;
            if (read_xref_table(p, &l, &trailer)) return -1;
            merge_trailer(p, trailer);
            /* hybrid files: the stream holds objects the table omits */
            xs = pdf_dget_raw(trailer, "XRefStm");
            if (xs && xs->t == PO_INT && xs->u.i > 0 && (size_t)xs->u.i < p->len) {
                pdf_obj *s = parse_indirect(p, (size_t)xs->u.i, 0, 0);
                if (s && s->t == PO_STREAM) read_xref_stream(p, s);
            }
        } else {
            pdf_obj *s = parse_indirect(p, l.pos, 0, 0);
            if (!s || s->t != PO_STREAM || !pdf_is_name(pdf_dget_raw(s, "Type"), "XRef")) return -1;
            if (read_xref_stream(p, s)) return -1;
            trailer = s;
            merge_trailer(p, trailer);
        }
        {
            pdf_obj *prev = pdf_dget_raw(trailer, "Prev");
            off = (prev && prev->t == PO_INT && prev->u.i > 0) ? (size_t)prev->u.i : 0;
            if (prev && prev->t == PO_REAL && prev->u.r > 0) off = (size_t)prev->u.r;
        }
    }
    return 0;
}

/* Rebuild the table by scanning for "n g obj" (damaged or missing xref). */
static int repair(pdf *p)
{
    size_t k;
    pdf_lex l;
    p->repaired = 1;
    memset(p->x, 0, p->nx * sizeof *p->x);
    memset(p->cache, 0, p->nx * sizeof *p->cache);
    p->trailer = NULL;
    l.s = p->data;
    l.n = p->len;
    for (k = 0; k + 3 <= p->len; k++) {
        size_t a, b, num, gen;
        if (p->data[k] != 'o' || memcmp(p->data + k, "obj", 3)) {
            if (p->data[k] == 't' && k + 7 <= p->len && !memcmp(p->data + k, "trailer", 7)) {
                pdf_tok t;
                l.pos = k + 7;
                if (pdf_lex_next(&l, &p->arena, p->max_depth, 1, &t) == PT_OBJ && t.obj && t.obj->t == PO_DICT) {
                    /* later trailers win: drop what an earlier one gave */
                    pdf_obj *old = p->trailer;
                    p->trailer = NULL;
                    merge_trailer(p, t.obj);
                    merge_trailer(p, old);
                }
            }
            continue;
        }
        if (k + 3 < p->len && is_regular(p->data[k + 3])) continue;
        /* back over "num ws gen ws" */
        b = k;
        while (b > 0 && is_ws(p->data[b - 1])) b--;
        a = b;
        while (a > 0 && p->data[a - 1] >= '0' && p->data[a - 1] <= '9') a--;
        if (a == b || b - a > 10) continue;
        gen = 0;
        {
            size_t q;
            for (q = a; q < b; q++) gen = gen * 10 + (size_t)(p->data[q] - '0');
        }
        b = a;
        while (b > 0 && is_ws(p->data[b - 1])) b--;
        if (b == a) continue;
        a = b;
        while (a > 0 && p->data[a - 1] >= '0' && p->data[a - 1] <= '9') a--;
        if (a == b || b - a > 10) continue;
        if (a > 0 && is_regular(p->data[a - 1])) continue;
        num = 0;
        {
            size_t q;
            for (q = a; q < b; q++) num = num * 10 + (size_t)(p->data[q] - '0');
        }
        if (num == 0 || num >= PDF_MAX_OBJECTS || xref_grow(p, num + 1)) continue;
        p->x[num].type = 1;
        p->x[num].off = a;
        p->x[num].gen = (uint32_t)gen;
    }
    /* objects inside object streams, and cross-reference streams' trailers */
    for (k = 1; k < p->nx; k++) {
        size_t off = (size_t)p->x[k].off, end;
        if (p->x[k].type != 1) continue;
        end = off + 400 < p->len ? off + 400 : p->len;
        if (find_bytes(p->data, end, off, "/ObjStm") != (size_t)-1) {
            pdf_obj *s = pdf_get(p, (uint32_t)k);
            ux_buf b;
            long long n = pdf_int_or(p, pdf_dget_raw(s, "N"), 0), i;
            pdf_lex hl;
            if (!s || s->t != PO_STREAM || n <= 0 || n > 1000000) continue;
            ux_buf_init(&b);
            pdf_stream(p, s, &b);
            hl.s = (const uint8_t *)b.p;
            hl.n = (size_t)pdf_int_or(p, pdf_dget_raw(s, "First"), 0);
            if (hl.n > b.n) hl.n = b.n;
            hl.pos = 0;
            for (i = 0; i < n; i++) {
                size_t on, oo, e;
                if (!peek_uint(&hl, hl.pos, &on, &e)) break;
                hl.pos = e;
                if (!peek_uint(&hl, hl.pos, &oo, &e)) break;
                hl.pos = e;
                if (on && on < PDF_MAX_OBJECTS && !xref_grow(p, on + 1) && p->x[on].type == 0) {
                    p->x[on].type = 2;
                    p->x[on].off = k;
                    p->x[on].gen = (uint32_t)i;
                }
            }
            ux_buf_free(&b);
        } else if (find_bytes(p->data, end, off, "/XRef") != (size_t)-1) {
            pdf_obj *s = pdf_get(p, (uint32_t)k);
            if (s && pdf_is_name(pdf_dget_raw(s, "Type"), "XRef")) merge_trailer(p, s);
        }
    }
    /* no trailer naming the catalog: look for one */
    if (!pdf_dget_raw(p->trailer, "Root")) {
        for (k = 1; k < p->nx; k++) {
            pdf_obj *o;
            if (!p->x[k].type) continue;
            o = pdf_get(p, (uint32_t)k);
            if (o && o->t == PO_DICT && pdf_is_name(pdf_dget_raw(o, "Type"), "Catalog")) {
                pdf_obj ref, *t = new_obj(&p->arena, PO_DICT);
                pdf_obj *r = new_obj(&p->arena, PO_REF);
                if (!t || !r) return -1;
                (void)ref;
                r->u.ref.num = (uint32_t)k;
                t->u.d.k = (char **)ux_arena_alloc(&p->arena, sizeof(char *));
                t->u.d.v = (pdf_obj **)ux_arena_alloc(&p->arena, sizeof(pdf_obj *));
                if (!t->u.d.k || !t->u.d.v) return -1;
                t->u.d.k[0] = (char *)"Root";
                t->u.d.v[0] = r;
                t->u.d.n = 1;
                merge_trailer(p, t);
                break;
            }
        }
    }
    return pdf_dget_raw(p->trailer, "Root") ? 0 : -1;
}

/* ----------------------------------------------------------- filters */

static int png_predict(ux_buf *b, int pred, int colors, int bpc, int columns)
{
    size_t bpp, row, rows, r, i, n = b->n;
    uint8_t *out, *prev, *cur;
    const uint8_t *in = (const uint8_t *)b->p;
    if (colors < 1 || colors > 32) colors = 1;
    if (bpc < 1 || bpc > 16) bpc = 8;
    if (columns < 1 || columns > 1 << 20) columns = 1;
    bpp = ((size_t)colors * (size_t)bpc + 7) / 8;
    row = ((size_t)colors * (size_t)bpc * (size_t)columns + 7) / 8;
    if (pred == 2) { /* TIFF predictor 2, 8-bit components only */
        if (bpc != 8) return 0;
        for (r = 0; r + row <= n; r += row)
            for (i = bpp; i < row; i++) b->p[r + i] = (char)(b->p[r + i] + b->p[r + i - bpp]);
        return 0;
    }
    rows = n / (row + 1);
    out = (uint8_t *)malloc(rows * row + 1);
    prev = (uint8_t *)calloc(row + 1, 1);
    if (!out || !prev) {
        free(out);
        free(prev);
        return -1;
    }
    for (r = 0; r < rows; r++) {
        const uint8_t *src = in + r * (row + 1);
        int ft = src[0];
        cur = out + r * row;
        src++;
        for (i = 0; i < row; i++) {
            int a = i >= bpp ? cur[i - bpp] : 0, up = prev[i], c = i >= bpp ? prev[i - bpp] : 0, v = src[i];
            switch (ft) {
            case 1: v += a; break;
            case 2: v += up; break;
            case 3: v += (a + up) / 2; break;
            case 4: {
                int pp = a + up - c, pa = abs(pp - a), pb = abs(pp - up), pc = abs(pp - c);
                v += (pa <= pb && pa <= pc) ? a : (pb <= pc ? up : c);
                break;
            }
            default: break;
            }
            cur[i] = (uint8_t)v;
        }
        memcpy(prev, cur, row);
    }
    ux_buf_reset(b);
    ux_buf_put(b, out, rows * row);
    free(out);
    free(prev);
    return b->oom ? -1 : 0;
}

static int f_lzw(const uint8_t *in, size_t n, ux_buf *out, size_t cap, int early)
{
    /* dictionary as (prefix, byte) chains; strings are rebuilt backwards */
    static const int MAXC = 4096;
    int prefix[4096], len[4096], code, old = -1, width = 9, next = 258;
    uint8_t ch[4096], first[4096], tmp[4096];
    uint32_t acc = 0;
    int bits = 0;
    size_t k = 0;
    for (code = 0; code < 256; code++) {
        prefix[code] = -1;
        ch[code] = first[code] = (uint8_t)code;
        len[code] = 1;
    }
    for (;;) {
        int c, l, i;
        while (bits < width && k < n) {
            acc = acc << 8 | in[k++];
            bits += 8;
        }
        if (bits < width) break;
        c = (int)((acc >> (bits - width)) & ((1u << width) - 1));
        bits -= width;
        if (c == 256) {
            next = 258;
            width = 9;
            old = -1;
            continue;
        }
        if (c == 257) break;
        if (old < 0) {
            if (c > 255) break;
            ux_buf_putc(out, (char)c);
            old = c;
            continue;
        }
        if (c < next) {
            l = len[c];
            for (i = l - 1, code = c; i >= 0; i--, code = prefix[code]) tmp[i] = ch[code];
            if (next < MAXC) {
                prefix[next] = old;
                ch[next] = tmp[0];
                first[next] = first[old];
                len[next] = len[old] + 1 > 4095 ? 4095 : len[old] + 1;
                next++;
            }
        } else if (c == next && next < MAXC) {
            prefix[next] = old;
            ch[next] = first[old];
            first[next] = first[old];
            len[next] = len[old] + 1 > 4095 ? 4095 : len[old] + 1;
            next++;
            l = len[c];
            for (i = l - 1, code = c; i >= 0; i--, code = prefix[code]) tmp[i] = ch[code];
        } else break;
        ux_buf_put(out, tmp, (size_t)l);
        if (out->n > cap) return UX_E_CAP;
        old = c;
        if (next + early >= (1 << width) && width < 12) width++;
    }
    return out->oom ? UX_E_NOMEM : 0;
}

static int f_ahx(const uint8_t *in, size_t n, ux_buf *out)
{
    size_t k;
    int hi = -1;
    for (k = 0; k < n && in[k] != '>'; k++) {
        int v = hexval(in[k]);
        if (v < 0) continue;
        if (hi < 0) hi = v;
        else {
            ux_buf_putc(out, (char)(hi << 4 | v));
            hi = -1;
        }
    }
    if (hi >= 0) ux_buf_putc(out, (char)(hi << 4));
    return out->oom ? UX_E_NOMEM : 0;
}

static int f_a85(const uint8_t *in, size_t n, ux_buf *out)
{
    size_t k = 0;
    uint32_t acc = 0;
    int cnt = 0, i;
    if (n >= 2 && in[0] == '<' && in[1] == '~') k = 2;
    for (; k < n; k++) {
        int c = in[k];
        if (c == '~') break;
        if (is_ws(c)) continue;
        if (c == 'z' && cnt == 0) {
            ux_buf_put(out, "\0\0\0\0", 4);
            continue;
        }
        if (c < '!' || c > 'u') continue;
        acc = acc * 85 + (uint32_t)(c - '!');
        if (++cnt == 5) {
            for (i = 3; i >= 0; i--) ux_buf_putc(out, (char)(acc >> (8 * i)));
            acc = 0;
            cnt = 0;
        }
    }
    if (cnt > 1) {
        int keep = cnt - 1;
        for (i = cnt; i < 5; i++) acc = acc * 85 + 84;
        for (i = 3; i >= 4 - keep; i--) ux_buf_putc(out, (char)(acc >> (8 * i)));
    }
    return out->oom ? UX_E_NOMEM : 0;
}

static int f_rl(const uint8_t *in, size_t n, ux_buf *out, size_t cap)
{
    size_t k = 0;
    while (k < n) {
        int l = in[k++];
        if (l == 128) break;
        if (l < 128) {
            size_t m = (size_t)l + 1;
            if (k + m > n) m = n - k;
            ux_buf_put(out, in + k, m);
            k += m;
        } else if (k < n) {
            ux_buf_repeat(out, (char)in[k++], (size_t)(257 - l));
        }
        if (out->n > cap) return UX_E_CAP;
    }
    return out->oom ? UX_E_NOMEM : 0;
}

static int one_filter(pdf *p, const char *name, pdf_obj *parms, ux_buf *cur, size_t cap)
{
    ux_buf next;
    int rc = 0;
    int pred = 1;
    ux_buf_init(&next);
    if (!strcmp(name, "FlateDecode") || !strcmp(name, "Fl")) {
        rc = ux_zlib_inflate((const uint8_t *)cur->p, cur->n, &next, cap);
        if (rc && next.n) rc = 0; /* truncated or corrupt tail: keep what decoded */
        pred = (int)pdf_int_or(p, pdf_dget_raw(parms, "Predictor"), 1);
    } else if (!strcmp(name, "LZWDecode") || !strcmp(name, "LZW")) {
        rc = f_lzw((const uint8_t *)cur->p, cur->n, &next, cap,
                   (int)pdf_int_or(p, pdf_dget_raw(parms, "EarlyChange"), 1) ? 1 : 0);
        if (rc == UX_E_CAP) rc = 0;
        pred = (int)pdf_int_or(p, pdf_dget_raw(parms, "Predictor"), 1);
    } else if (!strcmp(name, "ASCIIHexDecode") || !strcmp(name, "AHx")) {
        rc = f_ahx((const uint8_t *)cur->p, cur->n, &next);
    } else if (!strcmp(name, "ASCII85Decode") || !strcmp(name, "A85")) {
        rc = f_a85((const uint8_t *)cur->p, cur->n, &next);
    } else if (!strcmp(name, "RunLengthDecode") || !strcmp(name, "RL")) {
        rc = f_rl((const uint8_t *)cur->p, cur->n, &next, cap);
    } else if (!strcmp(name, "Crypt")) {
        ux_buf_free(&next);
        return 0;
    } else {
        ux_buf_free(&next);
        return UX_E_FMT; /* image codecs: DCT, JPX, CCITTFax, JBIG2 */
    }
    if (!rc && pred >= 2)
        if (png_predict(&next, pred, (int)pdf_int_or(p, pdf_dget_raw(parms, "Colors"), 1),
                        (int)pdf_int_or(p, pdf_dget_raw(parms, "BitsPerComponent"), 8),
                        (int)pdf_int_or(p, pdf_dget_raw(parms, "Columns"), 1)))
            rc = UX_E_NOMEM;
    ux_buf_free(cur);
    *cur = next;
    return rc;
}

int pdf_stream(pdf *p, pdf_obj *s, ux_buf *out)
{
    pdf_obj *filt, *parms;
    size_t i, nf, cap;
    int rc = 0, method;
    ux_buf cur;
    if (!s || s->t != PO_STREAM) return UX_E_FMT;
    if (s->soff > p->len || s->slen > p->len - s->soff) return UX_E_FMT;
    cap = p->budget;
    ux_buf_init(&cur);
    ux_buf_put(&cur, p->data + s->soff, s->slen);
    if (cur.oom) return UX_E_NOMEM;
    filt = pdf_dget(p, s, "Filter");
    parms = pdf_dget(p, s, "DecodeParms");
    if (!parms) parms = pdf_dget(p, s, "DP");
    method = p->stm_method;
    if (p->crypt_r && s->onum != p->encrypt_num && !pdf_is_name(pdf_dget_raw(s, "Type"), "XRef")) {
        /* a /Crypt filter naming Identity turns decryption off */
        if (filt && ((filt->t == PO_ARR && filt->u.a.n && pdf_is_name(pdf_res(p, filt->u.a.v[0]), "Crypt")) ||
                     pdf_is_name(filt, "Crypt"))) {
            pdf_obj *dp = parms && parms->t == PO_ARR && parms->u.a.n ? pdf_res(p, parms->u.a.v[0]) : parms;
            pdf_obj *nm = pdf_dget(p, dp, "Name");
            if (!nm || pdf_is_name(nm, "Identity")) method = PDF_CRYPT_NONE;
        }
        cur.n = decrypt(p, method, s->onum, s->ogen, (uint8_t *)cur.p, cur.n);
    }
    nf = !filt ? 0 : filt->t == PO_ARR ? filt->u.a.n : 1;
    for (i = 0; i < nf && !rc; i++) {
        pdf_obj *f = filt->t == PO_ARR ? pdf_res(p, filt->u.a.v[i]) : filt;
        pdf_obj *pm = parms && parms->t == PO_ARR ? (i < parms->u.a.n ? pdf_res(p, parms->u.a.v[i]) : NULL) : parms;
        if (!f || f->t != PO_NAME) break;
        rc = one_filter(p, (const char *)f->u.s.p, pm && pm->t == PO_DICT ? pm : NULL, &cur, cap);
    }
    if (cur.n > p->budget) {
        rc = UX_E_CAP;
        cur.n = p->budget;
    }
    p->budget -= cur.n;
    ux_buf_put(out, cur.p, cur.n);
    ux_buf_free(&cur);
    if (out->oom) return UX_E_NOMEM;
    return rc;
}

/* -------------------------------------------------- security handler */

static const uint8_t PAD[32] = {0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41, 0x64, 0x00, 0x4E,
                                0x56, 0xFF, 0xFA, 0x01, 0x08, 0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68,
                                0x3E, 0x80, 0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A};

static void pad_pw(const char *pw, size_t n, uint8_t out[32])
{
    if (n > 32) n = 32;
    memcpy(out, pw, n);
    memcpy(out + n, PAD, 32 - n);
}

typedef struct {
    int      r;
    size_t   keylen;
    uint8_t  o[48], u[48], oe[32], ue[32];
    size_t   olen, ulen;
    uint32_t perm;
    const uint8_t *id;
    size_t   idlen;
    int      encrypt_meta;
} sec;

/* Algorithm 2: the file key from a (padded) user password */
static void key_r4(const sec *s, const char *pw, size_t pwn, uint8_t *key)
{
    uint8_t buf[32 + 48 + 4 + 256 + 4], md[16];
    size_t n = 0, i;
    pad_pw(pw, pwn, buf);
    n = 32;
    memcpy(buf + n, s->o, 32);
    n += 32;
    buf[n++] = (uint8_t)s->perm;
    buf[n++] = (uint8_t)(s->perm >> 8);
    buf[n++] = (uint8_t)(s->perm >> 16);
    buf[n++] = (uint8_t)(s->perm >> 24);
    if (s->idlen) {
        size_t m = s->idlen > 256 ? 256 : s->idlen;
        memcpy(buf + n, s->id, m);
        n += m;
    }
    if (s->r >= 4 && !s->encrypt_meta) {
        memset(buf + n, 0xff, 4);
        n += 4;
    }
    ux_md5(buf, n, md);
    if (s->r >= 3)
        for (i = 0; i < 50; i++) ux_md5(md, s->keylen, md);
    memcpy(key, md, s->keylen);
}

/* Algorithms 4/5: check a candidate key against /U */
static int check_user_key(const sec *s, const uint8_t *key)
{
    uint8_t buf[32];
    ux_rc4 r;
    if (s->r == 2) {
        memcpy(buf, PAD, 32);
        ux_rc4_init(&r, key, s->keylen);
        ux_rc4_crypt(&r, buf, 32);
        return !memcmp(buf, s->u, 32);
    } else {
        uint8_t in[32 + 256], k2[16];
        size_t n = 32, i, j, m = s->idlen > 256 ? 256 : s->idlen;
        memcpy(in, PAD, 32);
        if (m) memcpy(in + n, s->id, m);
        n += m;
        ux_md5(in, n, buf);
        for (i = 0; i < 20; i++) {
            for (j = 0; j < s->keylen; j++) k2[j] = (uint8_t)(key[j] ^ i);
            ux_rc4_init(&r, k2, s->keylen);
            ux_rc4_crypt(&r, buf, 16);
        }
        return !memcmp(buf, s->u, 16);
    }
}

/* Algorithm 7: recover the user password from /O with the owner password */
static int try_owner_r4(const sec *s, const char *pw, size_t pwn, uint8_t *key)
{
    uint8_t pad[32], md[16], up[32], k2[16];
    size_t i, j;
    ux_rc4 r;
    pad_pw(pw, pwn, pad);
    ux_md5(pad, 32, md);
    if (s->r >= 3)
        for (i = 0; i < 50; i++) ux_md5(md, 16, md);
    memcpy(up, s->o, 32);
    if (s->r == 2) {
        ux_rc4_init(&r, md, s->keylen);
        ux_rc4_crypt(&r, up, 32);
    } else {
        for (i = 20; i-- > 0;) {
            for (j = 0; j < s->keylen; j++) k2[j] = (uint8_t)(md[j] ^ i);
            ux_rc4_init(&r, k2, s->keylen);
            ux_rc4_crypt(&r, up, 32);
        }
    }
    key_r4(s, (const char *)up, 32, key);
    return check_user_key(s, key);
}

/* Algorithm 2.B (R6) or plain SHA-256 (R5) */
static void hash_r6(int r, const char *pw, size_t pwn, const uint8_t *salt, const uint8_t *udata, size_t un,
                    uint8_t out[32])
{
    uint8_t k[64], *k1 = NULL;
    size_t klen = 32, round;
    uint8_t buf[127 + 8 + 48];
    size_t n = 0;
    memcpy(buf, pw, pwn);
    n = pwn;
    memcpy(buf + n, salt, 8);
    n += 8;
    if (un) {
        memcpy(buf + n, udata, un);
        n += un;
    }
    ux_sha256(buf, n, k);
    if (r == 5) {
        memcpy(out, k, 32);
        return;
    }
    k1 = (uint8_t *)malloc((127 + 64 + 48) * 64);
    if (!k1) {
        memcpy(out, k, 32);
        return;
    }
    for (round = 0;; round++) {
        size_t seg = pwn + klen + un, i, sum = 0;
        uint8_t *e;
        ux_aes a;
        uint8_t iv[16];
        for (i = 0; i < 64; i++) {
            memcpy(k1 + i * seg, pw, pwn);
            memcpy(k1 + i * seg + pwn, k, klen);
            if (un) memcpy(k1 + i * seg + pwn + klen, udata, un);
        }
        ux_aes_init(&a, k, 16);
        memcpy(iv, k + 16, 16);
        e = k1;
        ux_aes_cbc_encrypt(&a, iv, e, seg * 64);
        for (i = 0; i < 16; i++) sum += e[i];
        switch (sum % 3) {
        case 0: ux_sha256(e, seg * 64, k); klen = 32; break;
        case 1: ux_sha384(e, seg * 64, k); klen = 48; break;
        default: ux_sha512(e, seg * 64, k); klen = 64; break;
        }
        /* 64 rounds at least, then until the last byte <= rounds done - 32 */
        if (round >= 63 && (size_t)e[seg * 64 - 1] + 32 <= round + 1) break;
        if (round > 2000) break;
    }
    free(k1);
    memcpy(out, k, 32);
}

static int try_r6(const sec *s, const char *pw, size_t pwn, uint8_t key[32])
{
    uint8_t h[32], iv[16] = {0};
    ux_aes a;
    if (pwn > 127) pwn = 127;
    if (s->olen < 48 || s->ulen < 48) return 0;
    /* owner password */
    hash_r6(s->r, pw, pwn, s->o + 32, s->u, 48, h);
    if (!memcmp(h, s->o, 32)) {
        hash_r6(s->r, pw, pwn, s->o + 40, s->u, 48, h);
        ux_aes_init(&a, h, 32);
        memcpy(key, s->oe, 32);
        ux_aes_cbc_decrypt(&a, iv, key, 32);
        return 1;
    }
    hash_r6(s->r, pw, pwn, s->u + 32, NULL, 0, h);
    if (!memcmp(h, s->u, 32)) {
        hash_r6(s->r, pw, pwn, s->u + 40, NULL, 0, h);
        ux_aes_init(&a, h, 32);
        memcpy(key, s->ue, 32);
        ux_aes_cbc_decrypt(&a, iv, key, 32);
        return 1;
    }
    return 0;
}

static int cf_method(pdf *p, pdf_obj *enc, const char *which)
{
    pdf_obj *nm = pdf_dget(p, enc, which), *cf, *f, *cfm;
    if (!nm || nm->t != PO_NAME || pdf_is_name(nm, "Identity")) return nm ? PDF_CRYPT_NONE : -1;
    cf = pdf_dget(p, enc, "CF");
    f = pdf_dget(p, cf, (const char *)nm->u.s.p);
    cfm = pdf_dget(p, f, "CFM");
    if (pdf_is_name(cfm, "AESV2")) return PDF_CRYPT_AESV2;
    if (pdf_is_name(cfm, "AESV3")) return PDF_CRYPT_AESV3;
    if (pdf_is_name(cfm, "V2")) return PDF_CRYPT_RC4;
    if (pdf_is_name(cfm, "None")) return PDF_CRYPT_NONE;
    return -1;
}

static void copy_str(pdf_obj *o, uint8_t *dst, size_t cap, size_t *n)
{
    *n = 0;
    if (!o || o->t != PO_STR) return;
    *n = o->u.s.n < cap ? o->u.s.n : cap;
    memcpy(dst, o->u.s.p, *n);
}

static int setup_crypt(pdf *p, const ux_parse_opts *o, ux_err *err)
{
    pdf_obj *er = pdf_dget_raw(p->trailer, "Encrypt"), *enc, *id;
    sec s;
    int v;
    const char *pw = o && o->password ? o->password : "";
    size_t pwn = strlen(pw), n;
    if (!er) return 0;
    if (er->t == PO_REF) p->encrypt_num = er->u.ref.num;
    enc = pdf_res(p, er);
    if (!enc || enc->t != PO_DICT) return 0;
    if (!pdf_is_name(pdf_dget(p, enc, "Filter"), "Standard"))
        return ux_fail(err, UX_E_PASSWORD, 0, "pdf: unsupported security handler (certificate or custom encryption)");
    memset(&s, 0, sizeof s);
    v = (int)pdf_int_or(p, pdf_dget_raw(enc, "V"), 0);
    s.r = (int)pdf_int_or(p, pdf_dget_raw(enc, "R"), 2);
    s.keylen = (size_t)pdf_int_or(p, pdf_dget_raw(enc, "Length"), 40) / 8;
    if (s.r == 2 || v == 1) s.keylen = 5;
    if (s.keylen < 5 || s.keylen > 16) s.keylen = 16;
    copy_str(pdf_dget(p, enc, "O"), s.o, 48, &s.olen);
    copy_str(pdf_dget(p, enc, "U"), s.u, 48, &s.ulen);
    copy_str(pdf_dget(p, enc, "OE"), s.oe, 32, &n);
    copy_str(pdf_dget(p, enc, "UE"), s.ue, 32, &n);
    s.perm = (uint32_t)pdf_int_or(p, pdf_dget_raw(enc, "P"), 0);
    {
        pdf_obj *em = pdf_dget(p, enc, "EncryptMetadata");
        s.encrypt_meta = !(em && em->t == PO_BOOL && !em->u.b);
    }
    id = pdf_dget(p, p->trailer, "ID");
    if (id && id->t == PO_ARR && id->u.a.n) {
        pdf_obj *i0 = pdf_res(p, id->u.a.v[0]);
        if (i0 && i0->t == PO_STR) {
            s.id = i0->u.s.p;
            s.idlen = i0->u.s.n;
        }
    }
    p->crypt_r = s.r;
    if (s.r >= 5) {
        if (!try_r6(&s, pw, pwn, p->key) && !(pwn && try_r6(&s, "", 0, p->key)))
            return ux_fail(err, UX_E_PASSWORD, 0, o && o->password ? "pdf: wrong password" : "pdf: password required");
        p->keylen = 32;
        p->stm_method = p->str_method = PDF_CRYPT_AESV3;
    } else {
        if (s.r < 2 || s.olen < 32 || s.ulen < 16) return ux_fail(err, UX_E_PASSWORD, 0, "pdf: malformed encryption dictionary");
        p->keylen = s.keylen;
        key_r4(&s, pw, pwn, p->key);
        if (!check_user_key(&s, p->key) && !try_owner_r4(&s, pw, pwn, p->key) &&
            !(pwn && (key_r4(&s, "", 0, p->key), check_user_key(&s, p->key)))) /* a stray password */
            return ux_fail(err, UX_E_PASSWORD, 0, o && o->password ? "pdf: wrong password" : "pdf: password required");
        p->stm_method = p->str_method = PDF_CRYPT_RC4;
    }
    if (v >= 4) {
        int m = cf_method(p, enc, "StmF");
        p->stm_method = m < 0 ? PDF_CRYPT_NONE : m;
        m = cf_method(p, enc, "StrF");
        p->str_method = m < 0 ? PDF_CRYPT_NONE : m;
    }
    /* strings of objects cached before the key was known */
    {
        size_t k;
        for (k = 0; k < p->nx; k++)
            if (k != p->encrypt_num) p->cache[k] = NULL;
    }
    return 0;
}

/* ---------------------------------------------------------- open/close */

static size_t find_startxref(const pdf *p)
{
    size_t from = p->len > 2048 ? p->len - 2048 : 0, k = p->len, found = (size_t)-1;
    while (k > from + 9) {
        k--;
        if (p->data[k] == 's' && k + 9 <= p->len && !memcmp(p->data + k, "startxref", 9)) {
            found = k + 9;
            break;
        }
    }
    if (found == (size_t)-1) return 0;
    {
        pdf_lex l;
        size_t v, e;
        l.s = p->data;
        l.n = p->len;
        l.pos = found;
        if (peek_uint(&l, found, &v, &e)) return v;
    }
    return 0;
}

int pdf_open(pdf *p, const uint8_t *data, size_t len, const ux_parse_opts *o, ux_err *err)
{
    size_t start = 0, sx;
    uint64_t budget;
    memset(p, 0, sizeof *p);
    /* bytes before %PDF- shift every offset (mail headers, MacBinary) */
    {
        size_t k, lim = len < 1024 ? len : 1024;
        for (k = 0; k + 5 <= lim; k++)
            if (!memcmp(data + k, "%PDF-", 5)) {
                start = k;
                break;
            }
    }
    p->data = data + start;
    p->len = len - start;
    p->max_depth = o && o->max_depth > 0 ? (o->max_depth < 32 ? 32 : o->max_depth) : 64;
    budget = (uint64_t)len * 200;
    if (budget < ((uint64_t)64 << 20)) budget = (uint64_t)64 << 20;
    if (budget > ((uint64_t)2 << 30)) budget = (uint64_t)2 << 30;
    p->budget = (size_t)budget;
    ux_arena_init(&p->arena, (size_t)(budget > ((uint64_t)1 << 30) ? ((uint64_t)1 << 30) : budget));
    if (xref_grow(p, 64)) return ux_fail(err, UX_E_NOMEM, 0, "pdf: out of memory");
    sx = find_startxref(p);
    if (!sx || read_xref_chain(p, sx) || !pdf_dget_raw(p->trailer, "Root") ||
        !pdf_res(p, pdf_dget_raw(p->trailer, "Root"))) {
        if (repair(p)) return ux_fail(err, UX_E_FMT, 0, "pdf: no document catalog (damaged file)");
    }
    {
        int rc = setup_crypt(p, o, err);
        if (rc) return rc;
    }
    return 0;
}

void pdf_close(pdf *p)
{
    free(p->x);
    free(p->cache);
    free(p->busy);
    free(p->fonts);
    ux_arena_free(&p->arena);
    memset(p, 0, sizeof *p);
}
