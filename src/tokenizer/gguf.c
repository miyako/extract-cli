#include "extract/tokenizer.h"

#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "extract/buf.h"
#include "extract/doc.h"
#include "extract/utf.h"
#ifdef EXTRACT_USE_LLAMA_CPP
#include "llama_abi.h"
#endif

#define GGUF_LIMIT ((size_t)256 << 20)
#define GGUF_ARRAY_LIMIT 2000000u
#define GGUF_STRING_LIMIT ((size_t)1 << 20)

enum { GGUF_U8, GGUF_I8, GGUF_U16, GGUF_I16, GGUF_U32, GGUF_I32,
       GGUF_F32, GGUF_BOOL, GGUF_STRING, GGUF_ARRAY, GGUF_U64, GGUF_I64, GGUF_F64 };

typedef struct {
    uint64_t hash;
    uint32_t id;
} tok_slot;

typedef struct {
    uint64_t hash;
    size_t rank;
    char *key;
} merge_slot;

struct ux_tok {
    char *model, *pre;
    char **pieces;
    size_t n_pieces;
    tok_slot *vocab;
    size_t vocab_cap;
    merge_slot *merges;
    size_t merge_cap;
    uint32_t bos, eos, pad;
    int add_bos, add_eos;
    char *bos_name, *eos_name, *pad_name;
#ifdef EXTRACT_USE_LLAMA_CPP
    void *llama_backend;
#endif
};

static uint64_t hash_bytes(const char *s, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    size_t i;
    for (i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; }
    return h ? h : 1;
}

static int read_bytes(FILE *f, void *p, size_t n)
{
    return n == 0 || fread(p, 1, n, f) == n ? 0 : -1;
}

static int read_u8(FILE *f, uint8_t *v) { return read_bytes(f, v, 1); }

static int read_u32(FILE *f, uint32_t *v)
{
    uint8_t b[4];
    if (read_bytes(f, b, 4)) return -1;
    *v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return 0;
}

static int read_u64(FILE *f, uint64_t *v)
{
    uint8_t b[8];
    unsigned i;
    if (read_bytes(f, b, 8)) return -1;
    *v = 0;
    for (i = 0; i < 8; i++) *v |= (uint64_t)b[i] << (8 * i);
    return 0;
}

static int read_gguf_string(FILE *f, char **out)
{
    uint64_t n;
    char *s;
    if (read_u64(f, &n) || n > GGUF_STRING_LIMIT || n > SIZE_MAX - 1) return -1;
    s = (char *)malloc((size_t)n + 1);
    if (!s) return -2;
    if (read_bytes(f, s, (size_t)n)) { free(s); return -1; }
    if (memchr(s, 0, (size_t)n) || !ux_utf8_valid((const uint8_t *)s, (size_t)n)) {
        free(s);
        return -1;
    }
    s[n] = 0;
    *out = s;
    return 0;
}

static int skip_bytes(FILE *f, uint64_t n)
{
    long p = ftell(f);
    if (p < 0 || n > LONG_MAX || p > LONG_MAX - (long)n) return -1;
    return fseek(f, p + (long)n, SEEK_SET) == 0 ? 0 : -1;
}

static int skip_value(FILE *f, uint32_t type);

static int skip_array(FILE *f)
{
    uint32_t type;
    uint64_t n, width = 0, i;
    if (read_u32(f, &type) || read_u64(f, &n) || n > GGUF_ARRAY_LIMIT) return -1;
    switch (type) {
    case GGUF_U8: case GGUF_I8: case GGUF_BOOL: width = 1; break;
    case GGUF_U16: case GGUF_I16: width = 2; break;
    case GGUF_U32: case GGUF_I32: case GGUF_F32: width = 4; break;
    case GGUF_U64: case GGUF_I64: case GGUF_F64: width = 8; break;
    case GGUF_STRING:
        for (i = 0; i < n; i++) {
            char *s = NULL;
            int rc = read_gguf_string(f, &s);
            free(s);
            if (rc) return rc;
        }
        return 0;
    default: return -1;
    }
    if (n && width > UINT64_MAX / n) return -1;
    return skip_bytes(f, n * width);
}

static int skip_value(FILE *f, uint32_t type)
{
    switch (type) {
    case GGUF_U8: case GGUF_I8: case GGUF_BOOL: return skip_bytes(f, 1);
    case GGUF_U16: case GGUF_I16: return skip_bytes(f, 2);
    case GGUF_U32: case GGUF_I32: case GGUF_F32: return skip_bytes(f, 4);
    case GGUF_U64: case GGUF_I64: case GGUF_F64: return skip_bytes(f, 8);
    case GGUF_STRING: {
        uint64_t n;
        if (read_u64(f, &n) || n > GGUF_LIMIT) return -1;
        return skip_bytes(f, n);
    }
    case GGUF_ARRAY: return skip_array(f);
    default: return -1;
    }
}

static int read_string_array(FILE *f, char ***out, size_t *out_n)
{
    uint32_t elem;
    uint64_t n, i;
    char **v;
    if (read_u32(f, &elem) || read_u64(f, &n) || elem != GGUF_STRING || n > GGUF_ARRAY_LIMIT ||
        n > SIZE_MAX / sizeof *v) return -1;
    v = (char **)calloc((size_t)n, sizeof *v);
    if (!v && n) return -2;
    for (i = 0; i < n; i++) {
        int rc = read_gguf_string(f, &v[i]);
        if (rc) {
            while (i) free(v[--i]);
            free(v);
            return rc;
        }
    }
    *out = v;
    *out_n = (size_t)n;
    return 0;
}

static int read_scalar_u32(FILE *f, uint32_t type, uint32_t *out)
{
    if (type == GGUF_U32) return read_u32(f, out);
    if (type == GGUF_U64) {
        uint64_t x;
        if (read_u64(f, &x) || x > UINT32_MAX) return -1;
        *out = (uint32_t)x;
        return 0;
    }
    return -1;
}

static int read_scalar_bool(FILE *f, uint32_t type, int *out)
{
    uint8_t v;
    if (type != GGUF_BOOL || read_u8(f, &v) || v > 1) return -1;
    *out = v != 0;
    return 0;
}

static int vocab_build(ux_tok *t)
{
    size_t cap = 1, i;
    while (cap < t->n_pieces * 2) {
        if (cap > SIZE_MAX / 2) return -1;
        cap *= 2;
    }
    t->vocab = (tok_slot *)calloc(cap, sizeof *t->vocab);
    if (!t->vocab) return -1;
    t->vocab_cap = cap;
    for (i = 0; i < t->n_pieces; i++) {
        uint64_t h = hash_bytes(t->pieces[i], strlen(t->pieces[i]));
        size_t at = (size_t)h & (cap - 1);
        while (t->vocab[at].hash) at = (at + 1) & (cap - 1);
        t->vocab[at].hash = h;
        t->vocab[at].id = (uint32_t)i;
    }
    return 0;
}

static int merges_build(ux_tok *t, char **items, size_t n)
{
    size_t cap = 1, i;
    while (cap < n * 2) {
        if (cap > SIZE_MAX / 2) return -1;
        cap *= 2;
    }
    t->merges = (merge_slot *)calloc(cap, sizeof *t->merges);
    if (!t->merges) return -1;
    t->merge_cap = cap;
    for (i = 0; i < n; i++) {
        uint64_t h = hash_bytes(items[i], strlen(items[i]));
        size_t at = (size_t)h & (cap - 1);
        while (t->merges[at].hash) at = (at + 1) & (cap - 1);
        t->merges[at].hash = h;
        t->merges[at].rank = i;
        t->merges[at].key = (char *)malloc(strlen(items[i]) + 1);
        if (!t->merges[at].key) return -1;
        strcpy(t->merges[at].key, items[i]);
    }
    return 0;
}

static uint32_t vocab_find(const ux_tok *t, const char *s, size_t n)
{
    uint64_t h = hash_bytes(s, n);
    size_t at = (size_t)h & (t->vocab_cap - 1);
    while (t->vocab[at].hash) {
        uint32_t id = t->vocab[at].id;
        if (t->vocab[at].hash == h && strlen(t->pieces[id]) == n && !memcmp(t->pieces[id], s, n)) return id;
        at = (at + 1) & (t->vocab_cap - 1);
    }
    return UX_TOK_NO_ID;
}

static size_t merge_find(const ux_tok *t, const char *s, size_t n)
{
    uint64_t h = hash_bytes(s, n);
    size_t at = (size_t)h & (t->merge_cap - 1);
    while (t->merges[at].hash) {
        if (t->merges[at].hash == h && strlen(t->merges[at].key) == n &&
            !memcmp(t->merges[at].key, s, n)) return t->merges[at].rank;
        at = (at + 1) & (t->merge_cap - 1);
    }
    return SIZE_MAX;
}

void ux_tok_close(ux_tok *t)
{
    size_t i;
    if (!t) return;
#ifdef EXTRACT_USE_LLAMA_CPP
    ux_llama_close(t->llama_backend);
#endif
    for (i = 0; i < t->n_pieces; i++) free(t->pieces[i]);
    free(t->pieces);
    free(t->model);
    free(t->pre);
    free(t->vocab);
    if (t->merges) {
        for (i = 0; i < t->merge_cap; i++) free(t->merges[i].key);
    }
    free(t->merges);
    free(t->bos_name);
    free(t->eos_name);
    free(t->pad_name);
    free(t);
}

int ux_tok_open(const char *path, ux_tok **out, ux_err *err)
{
    FILE *f = NULL;
    long size;
    uint8_t magic[4];
    uint32_t version, type;
    uint64_t tensor_count, kv_count, i;
    ux_tok *t = NULL;
    char **merges = NULL;
    size_t n_merges = 0, n_scores = 0, n_types = 0;
    int has_merges = 0;
    float *scores = NULL;
    int32_t *types = NULL;
    int rc = UX_E_TOKENIZER;
    if (out) *out = NULL;
    if (!path || !out) return     ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "tokenizer path is missing");
#ifdef EXTRACT_USE_LLAMA_CPP
    {
        char message[UX_DETAIL_MAX] = {0};
        int llama_rc;
        t = (ux_tok *)calloc(1, sizeof *t);
        if (!t) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate tokenizer");
        llama_rc = ux_llama_open(path, &t->llama_backend, message, sizeof message);
        if (llama_rc) {
            free(t);
            return ux_fail(err, (ux_code)llama_rc, UX_NOPOS, "%s",
                           message[0] ? message : "llama.cpp could not load tokenizer");
        }
        *out = t;
        return UX_OK;
    }
#endif
    f = fopen(path, "rb");
    if (!f) return ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "cannot open GGUF tokenizer");
    if (fseek(f, 0, SEEK_END) || (size = ftell(f)) < 0 || (size_t)size > GGUF_LIMIT || fseek(f, 0, SEEK_SET)) {
        ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "GGUF tokenizer exceeds 256 MiB or cannot be read");
        goto done;
    }
    if (read_bytes(f, magic, 4) || memcmp(magic, "GGUF", 4) || read_u32(f, &version) ||
        (version != 2 && version != 3) || read_u64(f, &tensor_count) || read_u64(f, &kv_count) ||
        kv_count > GGUF_ARRAY_LIMIT) {
        ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "malformed GGUF header");
        goto done;
    }
    (void)tensor_count;
    t = (ux_tok *)calloc(1, sizeof *t);
    if (!t) { rc = UX_E_NOMEM; goto done; }
    t->bos = t->eos = t->pad = UX_TOK_NO_ID;
    for (i = 0; i < kv_count; i++) {
        char *name = NULL;
        int rr = read_gguf_string(f, &name);
        if (rr || read_u32(f, &type)) {
            free(name);
            ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "malformed GGUF metadata entry");
            goto done;
        }
        if (!strcmp(name, "tokenizer.ggml.model") || !strcmp(name, "tokenizer.ggml.pre") ||
            !strcmp(name, "tokenizer.ggml.bos_token") || !strcmp(name, "tokenizer.ggml.eos_token") ||
            !strcmp(name, "tokenizer.ggml.pad_token")) {
            char *s = NULL;
            if (type != GGUF_STRING || read_gguf_string(f, &s)) {
                free(name);
                ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "malformed tokenizer string metadata");
                goto done;
            }
            if (!strcmp(name, "tokenizer.ggml.model")) t->model = s;
            else if (!strcmp(name, "tokenizer.ggml.pre")) t->pre = s;
            else if (!strcmp(name, "tokenizer.ggml.bos_token")) t->bos_name = s;
            else if (!strcmp(name, "tokenizer.ggml.eos_token")) t->eos_name = s;
            else t->pad_name = s;
        } else if (!strcmp(name, "tokenizer.ggml.tokens")) {
            char **v = NULL;
            size_t n = 0;
            if (type != GGUF_ARRAY || read_string_array(f, &v, &n)) {
                free(name);
                ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "malformed tokenizer token vocabulary");
                goto done;
            }
            t->pieces = v; t->n_pieces = n;
        } else if (!strcmp(name, "tokenizer.ggml.merges")) {
            if (type != GGUF_ARRAY || read_string_array(f, &merges, &n_merges)) {
                free(name);
                ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "malformed tokenizer BPE merges");
                goto done;
            }
            has_merges = 1;
        } else if (!strcmp(name, "tokenizer.ggml.scores")) {
            uint64_t cnt;
            uint32_t elem;
            if (type != GGUF_ARRAY || read_u32(f, &elem) || read_u64(f, &cnt) ||
                cnt > GGUF_ARRAY_LIMIT || elem != GGUF_F32) {
                free(name);
                ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "malformed tokenizer scores");
                goto done;
            }
            scores = (float *)malloc((size_t)cnt * sizeof *scores);
            if (cnt && !scores) { free(name); rc = UX_E_NOMEM; goto done; }
            n_scores = (size_t)cnt;
            for (size_t j = 0; j < n_scores; j++) {
                uint32_t bits;
                if (read_u32(f, &bits)) { free(name); ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "truncated tokenizer scores"); goto done; }
                memcpy(&scores[j], &bits, sizeof bits);
            }
        } else if (!strcmp(name, "tokenizer.ggml.token_type")) {
            uint64_t cnt;
            uint32_t elem;
            if (type != GGUF_ARRAY || read_u32(f, &elem) || read_u64(f, &cnt) ||
                cnt > GGUF_ARRAY_LIMIT || elem != GGUF_I32) {
                free(name);
                ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "malformed tokenizer token types");
                goto done;
            }
            types = (int32_t *)malloc((size_t)cnt * sizeof *types);
            if (cnt && !types) { free(name); rc = UX_E_NOMEM; goto done; }
            n_types = (size_t)cnt;
            for (size_t j = 0; j < n_types; j++) {
                uint32_t bits;
                if (read_u32(f, &bits)) { free(name); ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "truncated tokenizer token types"); goto done; }
                memcpy(&types[j], &bits, sizeof bits);
            }
        } else if (!strcmp(name, "tokenizer.ggml.bos_token_id") ||
                   !strcmp(name, "tokenizer.ggml.eos_token_id") ||
                   !strcmp(name, "tokenizer.ggml.pad_token_id")) {
            uint32_t id;
            if (read_scalar_u32(f, type, &id)) {
                free(name);
                ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "malformed tokenizer special token id");
                goto done;
            }
            if (!strcmp(name, "tokenizer.ggml.bos_token_id")) t->bos = id;
            else if (!strcmp(name, "tokenizer.ggml.eos_token_id")) t->eos = id;
            else t->pad = id;
        } else if (!strcmp(name, "tokenizer.ggml.add_bos_token") ||
                   !strcmp(name, "tokenizer.ggml.add_eos_token")) {
            int v;
            if (read_scalar_bool(f, type, &v)) {
                free(name);
                ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "malformed tokenizer special token flag");
                goto done;
            }
            if (!strcmp(name, "tokenizer.ggml.add_bos_token")) t->add_bos = v;
            else t->add_eos = v;
        } else if (skip_value(f, type)) {
            free(name);
            ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "malformed GGUF metadata value");
            goto done;
        }
        free(name);
    }
    /* Tensor data is intentionally not read. The KV table ends here. */
    if (!t->model || !t->pre || !t->pieces || !t->n_pieces || !has_merges) {
        ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "GGUF lacks required BPE tokenizer metadata");
        goto done;
    }
    if (strcmp(t->model, "gpt2") || strcmp(t->pre, "gpt2")) {
        ux_fail(err, UX_E_TOKENIZER, UX_NOPOS,
                "unsupported GGUF tokenizer family: exact support is gpt2 BPE with gpt2 pre-tokenizer");
        goto done;
    }
    if ((n_scores && n_scores != t->n_pieces) || (n_types && n_types != t->n_pieces) ||
        vocab_build(t) || merges_build(t, merges, n_merges)) {
        ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "inconsistent GGUF tokenizer vocabulary metadata");
        goto done;
    }
    if (t->bos == UX_TOK_NO_ID && t->bos_name)
        t->bos = vocab_find(t, t->bos_name, strlen(t->bos_name));
    if (t->eos == UX_TOK_NO_ID && t->eos_name)
        t->eos = vocab_find(t, t->eos_name, strlen(t->eos_name));
    if (t->pad == UX_TOK_NO_ID && t->pad_name)
        t->pad = vocab_find(t, t->pad_name, strlen(t->pad_name));
    if ((t->bos != UX_TOK_NO_ID && t->bos >= t->n_pieces) ||
        (t->eos != UX_TOK_NO_ID && t->eos >= t->n_pieces) ||
        (t->pad != UX_TOK_NO_ID && t->pad >= t->n_pieces)) {
        ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "special token id is outside the vocabulary");
        goto done;
    }
    *out = t;
    t = NULL;
    rc = UX_OK;
done:
    if (f) fclose(f);
    if (merges) {
        for (i = 0; i < n_merges; i++) free(merges[i]);
        free(merges);
    }
    free(scores);
    free(types);
    ux_tok_close(t);
    return rc;
}

static size_t utf8_put(uint32_t cp, char *out)
{
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xc0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 63)); return 2;
    }
    out[0] = (char)(0xe0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 63));
    out[2] = (char)(0x80 | (cp & 63)); return 3;
}

static uint32_t byte_to_gpt2(unsigned b)
{
    unsigned i, skipped = 0;
    for (i = 0; i < b; i++) {
        if (!((i >= 33 && i <= 126) || (i >= 161 && i <= 172) || (i >= 174 && i <= 255))) skipped++;
    }
    if ((b >= 33 && b <= 126) || (b >= 161 && b <= 172) || (b >= 174 && b <= 255)) return b;
    return 256 + skipped;
}

typedef struct {
    size_t rank, left, right;
} merge_candidate;

typedef struct {
    merge_candidate *v;
    size_t n, cap;
} merge_heap;

static int candidate_before(const merge_candidate *a, const merge_candidate *b)
{
    return a->rank < b->rank || (a->rank == b->rank && a->left < b->left);
}

static int heap_push(merge_heap *h, merge_candidate item)
{
    size_t i;
    if (h->n == h->cap) {
        size_t cap = h->cap ? h->cap * 2 : 32;
        merge_candidate *v;
        if (cap < h->cap || cap > SIZE_MAX / sizeof *v) return -1;
        v = (merge_candidate *)realloc(h->v, cap * sizeof *v);
        if (!v) return -1;
        h->v = v;
        h->cap = cap;
    }
    i = h->n++;
    while (i) {
        size_t p = (i - 1) / 2;
        if (!candidate_before(&item, &h->v[p])) break;
        h->v[i] = h->v[p];
        i = p;
    }
    h->v[i] = item;
    return 0;
}

static merge_candidate heap_pop(merge_heap *h)
{
    merge_candidate result = h->v[0], tail = h->v[--h->n];
    size_t i = 0;
    while (i * 2 + 1 < h->n) {
        size_t c = i * 2 + 1;
        if (c + 1 < h->n && candidate_before(&h->v[c + 1], &h->v[c])) c++;
        if (!candidate_before(&h->v[c], &tail)) break;
        h->v[i] = h->v[c];
        i = c;
    }
    if (h->n) h->v[i] = tail;
    return result;
}

typedef struct {
    size_t start, end, prev, next;
    int active;
} bpe_symbol;

static size_t merge_rank_for(const ux_tok *t, const char *encoded,
                             const bpe_symbol *symbols, size_t left, char *key)
{
    size_t a = symbols[left].end - symbols[left].start;
    size_t b = symbols[symbols[left].next].end - symbols[symbols[left].next].start;
    memcpy(key, encoded + symbols[left].start, a);
    key[a] = ' ';
    memcpy(key + a + 1, encoded + symbols[symbols[left].next].start, b);
    return merge_find(t, key, a + b + 1);
}

static int queue_pair(const ux_tok *t, const char *encoded, bpe_symbol *symbols,
                      size_t left, char *key, merge_heap *heap)
{
    size_t rank;
    if (left == SIZE_MAX || !symbols[left].active || symbols[left].next == SIZE_MAX) return 0;
    rank = merge_rank_for(t, encoded, symbols, left, key);
    if (rank == SIZE_MAX) return 0;
    {
        merge_candidate item = {rank, left, symbols[left].next};
        return heap_push(heap, item);
    }
}

static int add_id(int32_t *out, size_t cap, size_t *n, uint32_t id)
{
    if (*n >= cap) return -1;
    out[(*n)++] = (int32_t)id;
    return 0;
}

static int bpe_segment(const ux_tok *t, const char *s, size_t n,
                       int32_t *out, size_t cap, size_t *n_out)
{
    char *encoded;
    char *key = NULL;
    bpe_symbol *syms = NULL;
    merge_heap heap = {0};
    size_t i, enc_n = 0, count = n, first = 0;
    int rc = UX_E_TOKENIZER;
    if (n > (SIZE_MAX - 1) / 3 || n > SIZE_MAX / sizeof *syms) return UX_E_TOKENIZER;
    encoded = (char *)malloc(n * 3 + 1);
    syms = (bpe_symbol *)malloc((n ? n : 1) * sizeof *syms);
    if (!encoded || !syms) { free(encoded); free(syms); return UX_E_NOMEM; }
    for (i = 0; i < n; i++) {
        syms[i].start = enc_n;
        enc_n += utf8_put(byte_to_gpt2((unsigned char)s[i]), encoded + enc_n);
        syms[i].end = enc_n;
        syms[i].prev = i ? i - 1 : SIZE_MAX;
        syms[i].next = i + 1 < n ? i + 1 : SIZE_MAX;
        syms[i].active = 1;
    }
    encoded[enc_n] = 0;
    key = (char *)malloc(enc_n + 2);
    if (!key) { rc = UX_E_NOMEM; goto done; }
    for (i = 0; i + 1 < n; i++)
        if (queue_pair(t, encoded, syms, i, key, &heap)) { rc = UX_E_NOMEM; goto done; }
    while (heap.n) {
        merge_candidate item = heap_pop(&heap);
        size_t left = item.left, right = item.right, prev, next;
        if (!syms[left].active || !syms[right].active || syms[left].next != right) continue;
        if (merge_rank_for(t, encoded, syms, left, key) != item.rank) continue;
        prev = syms[left].prev;
        next = syms[right].next;
        syms[left].end = syms[right].end;
        syms[left].next = next;
        if (next != SIZE_MAX) syms[next].prev = left;
        syms[right].active = 0;
        if (prev != SIZE_MAX) {
            if (queue_pair(t, encoded, syms, prev, key, &heap)) { rc = UX_E_NOMEM; goto done; }
        } else first = left;
        if (queue_pair(t, encoded, syms, left, key, &heap)) { rc = UX_E_NOMEM; goto done; }
        count--;
    }
    for (i = first; i != SIZE_MAX; i = syms[i].next) {
        uint32_t id = vocab_find(t, encoded + syms[i].start, syms[i].end - syms[i].start);
        if (id == UX_TOK_NO_ID) goto done;
        if (add_id(out, cap, n_out, id)) { rc = UX_E_CAP; goto done; }
    }
    (void)count;
    rc = UX_OK;
done:
    free(heap.v);
    free(key);
    free(encoded);
    free(syms);
    return rc;
}

static int ascii_class(unsigned char c)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) return 1;
    if (c >= '0' && c <= '9') return 2;
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') return 3;
    return 4;
}

static size_t contraction(const char *s, size_t n)
{
    static const char *const suff[] = {"'s", "'t", "'m", "'d", "'re", "'ve", "'ll"};
    static const char *const upper[] = {"'S", "'T", "'M", "'D", "'RE", "'VE", "'LL"};
    size_t i;
    for (i = 0; i < sizeof suff / sizeof suff[0]; i++) {
        size_t k = strlen(suff[i]);
        if (n >= k && (!memcmp(s, suff[i], k) || !memcmp(s, upper[i], k))) return k;
    }
    return 0;
}

static int encode_piece(const ux_tok *t, const char *s, size_t n, int32_t *out,
                        size_t cap, size_t *n_out)
{
    size_t pos = 0;
    while (pos < n) {
        size_t end = pos, k;
        int cls;
        if ((k = contraction(s + pos, n - pos)) != 0) end = pos + k;
        else if (s[pos] == ' ' && pos + 1 < n && ascii_class((unsigned char)s[pos + 1]) != 3) {
            cls = ascii_class((unsigned char)s[pos + 1]);
            end = pos + 1;
            if (cls == 2) {
                size_t digits = 0;
                while (end < n && ascii_class((unsigned char)s[end]) == 2 && digits < 3) { end++; digits++; }
            } else {
                while (end < n && ascii_class((unsigned char)s[end]) == cls) end++;
            }
        } else if (ascii_class((unsigned char)s[pos]) == 3) {
            end = pos + 1;
            while (end < n && ascii_class((unsigned char)s[end]) == 3) end++;
            if (end < n && end - pos > 1) end--;
        } else {
            cls = ascii_class((unsigned char)s[pos]);
            end = pos + 1;
            if (cls == 2) {
                size_t digits = 1;
                while (end < n && ascii_class((unsigned char)s[end]) == 2 && digits < 3) { end++; digits++; }
            } else {
                while (end < n && ascii_class((unsigned char)s[end]) == cls &&
                       !(cls == 4 && contraction(s + end, n - end))) end++;
            }
        }
        if (end <= pos) return UX_E_INTERNAL;
        {
            int rc = bpe_segment(t, s + pos, end - pos, out, cap, n_out);
            if (rc) return rc;
        }
        pos = end;
    }
    return UX_OK;
}

int ux_tok_encode(const ux_tok *t, const char *utf8, size_t len, int add_special,
                  int32_t *out, size_t cap, size_t *n_out, ux_err *err)
{
    size_t i, n = 0;
    int rc;
    if (n_out) *n_out = 0;
    if (!t || !out || !n_out || (!utf8 && len))
        return ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "invalid tokenizer encode arguments");
#ifdef EXTRACT_USE_LLAMA_CPP
    if (t->llama_backend) {
        char message[UX_DETAIL_MAX] = {0};
        rc = ux_llama_encode(t->llama_backend, utf8, len, add_special, out, cap,
                             n_out, message, sizeof message);
        if (rc) return ux_fail(err, (ux_code)rc, UX_NOPOS, "%s",
                               message[0] ? message : "llama.cpp tokenization failed");
        return UX_OK;
    }
#endif
    for (i = 0; i < len; i++) {
        if ((unsigned char)utf8[i] >= 0x80)
            return ux_fail(err, UX_E_TOKENIZER, i, "gpt2 pre-tokenizer currently supports ASCII text only");
    }
    if (add_special && t->add_bos) {
        if (t->bos == UX_TOK_NO_ID) return ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "GGUF requests BOS but has no BOS token id");
        if (add_id(out, cap, &n, t->bos)) return ux_fail(err, UX_E_CAP, UX_NOPOS, "token output buffer is too small");
    }
    rc = encode_piece(t, utf8 ? utf8 : "", len, out, cap, &n);
    if (rc) return ux_fail(err, (ux_code)rc, UX_NOPOS, rc == UX_E_CAP ? "token output buffer is too small" : "text cannot be encoded exactly by GGUF tokenizer");
    if (add_special && t->add_eos) {
        if (t->eos == UX_TOK_NO_ID) return ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "GGUF requests EOS but has no EOS token id");
        if (add_id(out, cap, &n, t->eos)) return ux_fail(err, UX_E_CAP, UX_NOPOS, "token output buffer is too small");
    }
    *n_out = n;
    return UX_OK;
}

static int gpt2_byte(uint32_t cp)
{
    unsigned b, skipped = 0;
    for (b = 0; b < 256; b++) {
        if (byte_to_gpt2(b) == cp) return (int)b;
        if (!((b >= 33 && b <= 126) || (b >= 161 && b <= 172) || (b >= 174 && b <= 255))) skipped++;
    }
    (void)skipped;
    return -1;
}

int ux_tok_decode(const ux_tok *t, const int32_t *ids, size_t n, char **out_utf8, size_t *out_len)
{
    ux_buf b;
    size_t i;
    if (!t || !ids || !out_utf8 || !out_len) return UX_E_TOKENIZER;
    *out_utf8 = NULL; *out_len = 0;
#ifdef EXTRACT_USE_LLAMA_CPP
    if (t->llama_backend) {
        char message[UX_DETAIL_MAX] = {0};
        int rc = ux_llama_decode(t->llama_backend, ids, n, out_utf8, out_len,
                                 message, sizeof message);
        return rc;
    }
#endif
    ux_buf_init(&b);
    for (i = 0; i < n; i++) {
        int32_t id = ids[i];
        const char *piece;
        size_t len, pos = 0;
        if (id < 0 || (size_t)id >= t->n_pieces) { ux_buf_free(&b); return UX_E_TOKENIZER; }
        piece = t->pieces[id]; len = strlen(piece);
        while (pos < len) {
            uint32_t cp;
            size_t k = ux_utf8_next((const uint8_t *)piece + pos, len - pos, &cp);
            int byte = k == 1 && (unsigned char)piece[pos] < 0x80 ? (unsigned char)piece[pos] : gpt2_byte(cp);
            if (byte < 0) {
                /* Special tokens have no GPT-2 byte encoding; preserve their spelling. */
                ux_buf_put(&b, piece + pos, len - pos);
                break;
            }
            ux_buf_putc(&b, byte);
            pos += k;
        }
    }
    if (b.oom) { ux_buf_free(&b); return UX_E_NOMEM; }
    *out_utf8 = b.p;
    *out_len = b.n;
    return UX_OK;
}

uint32_t ux_tok_pad_id(const ux_tok *t)
{
#ifdef EXTRACT_USE_LLAMA_CPP
    if (t && t->llama_backend) return ux_llama_pad_id(t->llama_backend);
#endif
    return t ? t->pad : UX_TOK_NO_ID;
}

const char *ux_tok_model(const ux_tok *t)
{
#ifdef EXTRACT_USE_LLAMA_CPP
    if (t && t->llama_backend) return ux_llama_model(t->llama_backend);
#endif
    return t ? t->model : NULL;
}

const char *ux_tok_pre(const ux_tok *t)
{
#ifdef EXTRACT_USE_LLAMA_CPP
    if (t && t->llama_backend) return ux_llama_pre(t->llama_backend);
#endif
    return t ? t->pre : NULL;
}
