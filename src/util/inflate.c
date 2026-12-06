/* inflate.c - canonical-Huffman DEFLATE decoder in the style of zlib's puff.c,
 * with a lookup table for the first 9 bits to keep it reasonably fast. */
#include <string.h>

#include "extract/zip.h"

#define MAXBITS 15
#define FAST 9

typedef struct {
    const uint8_t *in;
    size_t         n, pos;
    uint32_t       bitbuf;
    int            bitcnt;
    ux_buf        *out;
    size_t         base;   /* out->n at start: limit applies to new output */
    size_t         max_out;
    int            err;    /* 0, UX_E_FMT or UX_E_CAP / UX_E_NOMEM */
} st_t;

typedef struct {
    uint16_t count[MAXBITS + 1];
    uint16_t symbol[320];
    uint16_t fast[1 << FAST]; /* (len << 12) | symbol, 0 = slow path */
} huff;

static int need(st_t *s, int bits)
{
    while (s->bitcnt < bits) {
        if (s->pos >= s->n) { s->err = UX_E_FMT; return -1; }
        s->bitbuf |= (uint32_t)s->in[s->pos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    return 0;
}

static int bits(st_t *s, int n)
{
    int v;
    if (n == 0) return 0;
    if (need(s, n)) return -1;
    v = (int)(s->bitbuf & ((1u << n) - 1));
    s->bitbuf >>= n;
    s->bitcnt -= n;
    return v;
}

static uint32_t rev(uint32_t v, int n)
{
    uint32_t r = 0;
    while (n--) { r = (r << 1) | (v & 1); v >>= 1; }
    return r;
}

/* Build tables; returns 0 for a complete code, >0 incomplete, <0 over-subscribed */
static int build(huff *h, const uint8_t *length, int n)
{
    int sym, len, left;
    uint16_t offs[MAXBITS + 1];
    memset(h->count, 0, sizeof h->count);
    memset(h->fast, 0, sizeof h->fast);
    for (sym = 0; sym < n; sym++) h->count[length[sym]]++;
    if (h->count[0] == n) return 0;
    left = 1;
    for (len = 1; len <= MAXBITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left;
    }
    offs[1] = 0;
    for (len = 1; len < MAXBITS; len++) offs[len + 1] = (uint16_t)(offs[len] + h->count[len]);
    for (sym = 0; sym < n; sym++)
        if (length[sym]) h->symbol[offs[length[sym]]++] = (uint16_t)sym;
    /* fast table: canonical codes, reversed (DEFLATE packs Huffman codes MSB first) */
    {
        uint32_t code = 0;
        int idx = 0;
        for (len = 1; len <= FAST; len++) {
            int k;
            for (k = 0; k < h->count[len]; k++, idx++, code++) {
                uint32_t r = rev(code, len), fill;
                for (fill = r; fill < (1u << FAST); fill += 1u << len)
                    h->fast[fill] = (uint16_t)((len << 12) | h->symbol[idx]);
            }
            code <<= 1;
        }
    }
    return left;
}

static int decode(st_t *s, const huff *h)
{
    int code = 0, first = 0, index = 0, len;
    /* fast path when enough bits are buffered (or obtainable) */
    if (s->bitcnt < FAST) {
        while (s->bitcnt < FAST && s->pos < s->n) {
            s->bitbuf |= (uint32_t)s->in[s->pos++] << s->bitcnt;
            s->bitcnt += 8;
        }
    }
    if (s->bitcnt >= FAST) {
        uint16_t e = h->fast[s->bitbuf & ((1u << FAST) - 1)];
        if (e) {
            int l = e >> 12;
            s->bitbuf >>= l;
            s->bitcnt -= l;
            return e & 0xFFF;
        }
    }
    for (len = 1; len <= MAXBITS; len++) {
        int b = bits(s, 1);
        int count;
        if (b < 0) return -1;
        code |= b;
        count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    s->err = UX_E_FMT;
    return -1;
}

static int put(st_t *s, const uint8_t *p, size_t n)
{
    if (s->max_out && s->out->n - s->base + n > s->max_out) { s->err = UX_E_CAP; return -1; }
    ux_buf_put(s->out, p, n);
    if (s->out->oom) { s->err = UX_E_NOMEM; return -1; }
    return 0;
}

static const uint16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                   35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                   193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                   6145, 8193, 12289, 16385, 24577};
static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7,
                                 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static int codes(st_t *s, const huff *lc, const huff *dc)
{
    for (;;) {
        int sym = decode(s, lc);
        if (sym < 0) return -1;
        if (sym < 256) {
            uint8_t c = (uint8_t)sym;
            if (s->max_out && s->out->n - s->base + 1 > s->max_out) { s->err = UX_E_CAP; return -1; }
            if (s->out->n + 1 >= s->out->cap && !ux_buf_reserve(s->out, 1)) { s->err = UX_E_NOMEM; return -1; }
            s->out->p[s->out->n++] = (char)c;
        } else if (sym == 256) {
            return 0;
        } else {
            int len, dist, e;
            size_t from, k;
            sym -= 257;
            if (sym >= 29) { s->err = UX_E_FMT; return -1; }
            e = bits(s, lext[sym]);
            if (e < 0) return -1;
            len = lbase[sym] + e;
            sym = decode(s, dc);
            if (sym < 0) return -1;
            if (sym >= 30) { s->err = UX_E_FMT; return -1; }
            e = bits(s, dext[sym]);
            if (e < 0) return -1;
            dist = dbase[sym] + e;
            if ((size_t)dist > s->out->n - s->base) { s->err = UX_E_FMT; return -1; }
            if (s->max_out && s->out->n - s->base + (size_t)len > s->max_out) { s->err = UX_E_CAP; return -1; }
            if (!ux_buf_reserve(s->out, (size_t)len)) { s->err = UX_E_NOMEM; return -1; }
            from = s->out->n - (size_t)dist;
            for (k = 0; k < (size_t)len; k++) s->out->p[s->out->n + k] = s->out->p[from + k];
            s->out->n += (size_t)len;
        }
    }
}

static int stored(st_t *s)
{
    unsigned len, nlen;
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (s->pos + 4 > s->n) { s->err = UX_E_FMT; return -1; }
    len = s->in[s->pos] | (unsigned)s->in[s->pos + 1] << 8;
    nlen = s->in[s->pos + 2] | (unsigned)s->in[s->pos + 3] << 8;
    s->pos += 4;
    if (len != (~nlen & 0xFFFF)) { s->err = UX_E_FMT; return -1; }
    if (s->pos + len > s->n) {
        put(s, s->in + s->pos, s->n - s->pos); /* keep what is there */
        s->pos = s->n;
        if (!s->err) s->err = UX_E_FMT;
        return -1;
    }
    if (put(s, s->in + s->pos, len)) return -1;
    s->pos += len;
    return 0;
}

static int fixed(st_t *s)
{
    static huff lc, dc;
    static int built = 0;
    if (!built) { /* deterministic, so racing threads write identical data */
        uint8_t l[288];
        int k;
        huff tl, td;
        for (k = 0; k < 144; k++) l[k] = 8;
        for (; k < 256; k++) l[k] = 9;
        for (; k < 280; k++) l[k] = 7;
        for (; k < 288; k++) l[k] = 8;
        build(&tl, l, 288);
        for (k = 0; k < 30; k++) l[k] = 5;
        build(&td, l, 30);
        lc = tl;
        dc = td;
        built = 1;
    }
    return codes(s, &lc, &dc);
}

static int dynamic(st_t *s)
{
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint8_t lengths[320];
    int nlen, ndist, ncode, idx, err;
    huff lc, dc;
    nlen = bits(s, 5);
    ndist = bits(s, 5);
    ncode = bits(s, 4);
    if (nlen < 0 || ndist < 0 || ncode < 0) return -1;
    nlen += 257;
    ndist += 1;
    ncode += 4;
    if (nlen > 286 || ndist > 30) { s->err = UX_E_FMT; return -1; }
    for (idx = 0; idx < ncode; idx++) {
        int v = bits(s, 3);
        if (v < 0) return -1;
        lengths[order[idx]] = (uint8_t)v;
    }
    for (; idx < 19; idx++) lengths[order[idx]] = 0;
    if (build(&lc, lengths, 19) != 0) { s->err = UX_E_FMT; return -1; }
    idx = 0;
    while (idx < nlen + ndist) {
        int sym = decode(s, &lc), len = 0, rep;
        if (sym < 0) return -1;
        if (sym < 16) { lengths[idx++] = (uint8_t)sym; continue; }
        if (sym == 16) {
            if (idx == 0) { s->err = UX_E_FMT; return -1; }
            len = lengths[idx - 1];
            rep = bits(s, 2);
            if (rep < 0) return -1;
            rep += 3;
        } else if (sym == 17) {
            rep = bits(s, 3);
            if (rep < 0) return -1;
            rep += 3;
        } else {
            rep = bits(s, 7);
            if (rep < 0) return -1;
            rep += 11;
        }
        if (idx + rep > nlen + ndist) { s->err = UX_E_FMT; return -1; }
        while (rep--) lengths[idx++] = (uint8_t)len;
    }
    if (lengths[256] == 0) { s->err = UX_E_FMT; return -1; }
    err = build(&lc, lengths, nlen);
    if (err < 0 || (err > 0 && nlen - lc.count[0] != 1)) { s->err = UX_E_FMT; return -1; }
    err = build(&dc, lengths + nlen, ndist);
    if (err < 0 || (err > 0 && ndist - dc.count[0] != 1)) { s->err = UX_E_FMT; return -1; }
    return codes(s, &lc, &dc);
}

int ux_inflate(const uint8_t *in, size_t n, ux_buf *out, size_t max_out, size_t *consumed)
{
    st_t s;
    int last;
    memset(&s, 0, sizeof s);
    s.in = in;
    s.n = n;
    s.out = out;
    s.base = out->n;
    s.max_out = max_out;
    do {
        int type;
        last = bits(&s, 1);
        type = bits(&s, 2);
        if (last < 0 || type < 0) break;
        if (type == 0) { if (stored(&s)) break; }
        else if (type == 1) { if (fixed(&s)) break; }
        else if (type == 2) { if (dynamic(&s)) break; }
        else { s.err = UX_E_FMT; break; }
    } while (!last);
    if (consumed) *consumed = s.pos;
    if (out->p) out->p[out->n] = '\0';
    return s.err;
}

int ux_zlib_inflate(const uint8_t *in, size_t n, ux_buf *out, size_t max_out)
{
    /* Accept a zlib header when present; tolerate raw deflate otherwise. */
    if (n >= 2 && (in[0] & 0x0F) == 8 && ((in[0] << 8) | in[1]) % 31 == 0) {
        if (in[1] & 0x20) return UX_E_FMT; /* preset dictionary */
        in += 2;
        n -= 2;
    }
    return ux_inflate(in, n, out, max_out, NULL);
}
