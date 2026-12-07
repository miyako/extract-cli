#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "extract/chunker.h"
#include "extract/jsonw.h"
#include "extract/serializer.h"

typedef struct {
    char *text;
    size_t len;
    char *separator;
    size_t separator_len;
    size_t page;
    size_t char_start;
    size_t char_len;
} sem_piece;

typedef struct {
    ux_buf text;
    sem_piece *pieces;
    size_t n_pieces, cap_pieces;
    size_t overlap_pieces;
    char *heading;
    size_t *pages;
    size_t n_pages, cap_pages;
    size_t char_start;
    size_t char_len;
} sem_state;

static char *dup_n(const char *s, size_t n)
{
    char *p;
    if (n == SIZE_MAX) return NULL;
    p = (char *)malloc(n + 1);
    if (!p) return NULL;
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static void chunk_clear(ux_chunk *c)
{
    free(c->text);
    free(c->pages);
    free(c->provenance);
    free(c->heading_path);
    free(c->token_ids);
    memset(c, 0, sizeof *c);
}

void ux_chunks_free(ux_chunk_list *chunks)
{
    size_t i;
    if (!chunks) return;
    for (i = 0; i < chunks->n; i++) chunk_clear(&chunks->items[i]);
    free(chunks->items);
    memset(chunks, 0, sizeof *chunks);
}

static int list_reserve(ux_chunk_list *list)
{
    if (list->n == list->cap) {
        size_t cap = list->cap ? list->cap * 2 : 8;
        ux_chunk *p;
        if (cap < list->cap || cap > SIZE_MAX / sizeof *p) return -1;
        p = (ux_chunk *)realloc(list->items, cap * sizeof *p);
        if (!p) return -1;
        list->items = p;
        list->cap = cap;
    }
    return 0;
}

static int tokenize(const ux_tok *tok, const char *text, size_t len,
                    const ux_chunk_opts *opts, int32_t **ids, size_t *n_ids, ux_err *err)
{
    size_t cap, n = 0;
    int32_t *p;
    int rc;
    if (len > SIZE_MAX - 2 || len + 2 > SIZE_MAX / sizeof *p)
        return ux_fail(err, UX_E_CAP, UX_NOPOS, "chunk text is too large to tokenize");
    cap = len + 2;
    p = (int32_t *)malloc(cap * sizeof *p);
    if (!p) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate token buffer");
    rc = ux_tok_encode(tok, text, len, opts->add_special, p, cap, &n, err);
    if (rc) { free(p); return rc; }
    *ids = p;
    *n_ids = n;
    return UX_OK;
}

static int page_add(ux_chunk *c, size_t page)
{
    size_t i;
    if (!page) return 0;
    for (i = 0; i < c->n_pages; i++) if (c->pages[i] == page) return 0;
    {
        size_t *p = (size_t *)realloc(c->pages, (c->n_pages + 1) * sizeof *p);
        if (!p) return -1;
        c->pages = p;
        c->pages[c->n_pages++] = page;
    }
    return 0;
}

static int provenance_add(ux_chunk *c, ux_chunk_provenance provenance)
{
    ux_chunk_provenance *p;
    if (c->n_provenance == SIZE_MAX / sizeof *p) return -1;
    p = (ux_chunk_provenance *)realloc(c->provenance,
                                       (c->n_provenance + 1) * sizeof *p);
    if (!p) return -1;
    c->provenance = p;
    c->provenance[c->n_provenance++] = provenance;
    return 0;
}

static int chunk_from_ids(const ux_tok *tok, const ux_chunk_opts *opts,
                          const int32_t *ids, size_t n_ids, size_t n_content,
                          const char *heading, const size_t *pages, size_t n_pages,
                          const ux_chunk_provenance *provenance, size_t n_provenance,
                          size_t char_start, size_t char_len, ux_chunk_list *list,
                          ux_err *err)
{
    ux_chunk c;
    size_t i;
    int rc;
    memset(&c, 0, sizeof c);
    if (n_content > n_ids) return UX_E_INTERNAL;
    rc = ux_tok_decode(tok, ids, n_content, &c.text, &c.text_len);
    if (rc) return ux_fail(err, (ux_code)rc, UX_NOPOS, "cannot decode chunk tokens");
    {
        int32_t *check = NULL;
        size_t n_check = 0;
        rc = tokenize(tok, c.text, c.text_len, opts, &check, &n_check, err);
        free(check);
        if (rc) { chunk_clear(&c); return rc; }
        c.token_count = n_check;
    }
    c.seq = list->n;
    c.heading_path = dup_n(heading ? heading : "", heading ? strlen(heading) : 0);
    c.char_start = char_start;
    c.char_length = char_len;
    if (!c.heading_path) { chunk_clear(&c); return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate chunk heading"); }
    for (i = 0; i < n_pages; i++) {
        if (page_add(&c, pages[i])) { chunk_clear(&c); return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate chunk pages"); }
    }
    for (i = 0; i < n_provenance; i++) {
        if (provenance_add(&c, provenance[i])) {
            chunk_clear(&c);
            return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate chunk provenance");
        }
    }
    if (opts->include_token_ids && n_ids) {
        c.token_ids = (int32_t *)malloc(n_ids * sizeof *c.token_ids);
        if (!c.token_ids) { chunk_clear(&c); return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate chunk token ids"); }
        memcpy(c.token_ids, ids, n_ids * sizeof *ids);
        c.n_token_ids = n_ids;
    }
    if (list_reserve(list)) { chunk_clear(&c); return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate chunk list"); }
    list->items[list->n++] = c;
    return UX_OK;
}

static void sem_state_init(sem_state *s)
{
    memset(s, 0, sizeof *s);
    ux_buf_init(&s->text);
    s->char_start = s->char_len = UX_NOPOS;
}

static void sem_state_free(sem_state *s)
{
    size_t i;
    for (i = 0; i < s->n_pieces; i++) {
        free(s->pieces[i].text);
        free(s->pieces[i].separator);
    }
    free(s->pieces);
    free(s->heading);
    free(s->pages);
    ux_buf_free(&s->text);
    memset(s, 0, sizeof *s);
}

static int sem_page_add(sem_state *s, size_t page)
{
    size_t i;
    if (!page) return 0;
    for (i = 0; i < s->n_pages; i++) if (s->pages[i] == page) return 0;
    if (s->n_pages == s->cap_pages) {
        size_t cap = s->cap_pages ? s->cap_pages * 2 : 4;
        size_t *p;
        if (cap < s->cap_pages || cap > SIZE_MAX / sizeof *p) return -1;
        p = (size_t *)realloc(s->pages, cap * sizeof *p);
        if (!p) return -1;
        s->pages = p;
        s->cap_pages = cap;
    }
    s->pages[s->n_pages++] = page;
    return 0;
}

static int sem_piece_push(sem_state *s, const char *separator, size_t separator_len,
                          const char *text, size_t len,
                          size_t page, size_t char_start, size_t char_len)
{
    sem_piece *p;
    if (s->n_pieces == s->cap_pieces) {
        size_t cap = s->cap_pieces ? s->cap_pieces * 2 : 8;
        sem_piece *np;
        if (cap < s->cap_pieces || cap > SIZE_MAX / sizeof *np) return -1;
        np = (sem_piece *)realloc(s->pieces, cap * sizeof *np);
        if (!np) return -1;
        s->pieces = np;
        s->cap_pieces = cap;
    }
    p = &s->pieces[s->n_pieces];
    p->text = dup_n(text, len);
    p->separator = dup_n(separator, separator_len);
    if (!p->text || !p->separator) { free(p->text); free(p->separator); return -1; }
    p->len = len;
    p->separator_len = separator_len;
    p->page = page;
    p->char_start = char_start;
    p->char_len = char_len;
    if (s->text.n) ux_buf_put(&s->text, separator, separator_len);
    ux_buf_put(&s->text, text, len);
    if (s->text.oom) { free(p->text); free(p->separator); return -1; }
    if (!s->n_pieces) {
        if (char_start == UX_NOPOS || char_len == UX_NOPOS) {
            s->char_start = s->char_len = UX_NOPOS;
        } else {
            s->char_start = char_start;
            s->char_len = char_len;
        }
    } else if (s->char_start == UX_NOPOS || s->char_len == UX_NOPOS ||
               char_start == UX_NOPOS || char_len == UX_NOPOS ||
               char_start > SIZE_MAX - char_len || char_start + char_len < s->char_start) {
        s->char_start = s->char_len = UX_NOPOS;
    } else {
        size_t end = char_start + char_len;
        if (end >= s->char_start) s->char_len = end - s->char_start;
    }
    if (sem_page_add(s, page)) { free(p->text); free(p->separator); return -1; }
    s->n_pieces++;
    return 0;
}

static int emit_sem_state(const ux_tok *tok, const ux_chunk_opts *opts,
                          sem_state *s, ux_chunk_list *list, ux_err *err)
{
    int32_t *ids = NULL;
    ux_chunk_provenance *provenance = NULL;
    size_t n_ids = 0;
    size_t i;
    int rc;
    if (!s->text.n) return UX_OK;
    if (s->n_pieces) {
        if (s->n_pieces > SIZE_MAX / sizeof *provenance)
            return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "chunk provenance is too large");
        provenance = (ux_chunk_provenance *)malloc(s->n_pieces * sizeof *provenance);
        if (!provenance) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate chunk provenance");
        for (i = 0; i < s->n_pieces; i++) {
            provenance[i].page = s->pieces[i].page;
            provenance[i].char_start = s->pieces[i].char_start;
            provenance[i].char_length = s->pieces[i].char_len;
        }
    }
    rc = tokenize(tok, s->text.p, s->text.n, opts, &ids, &n_ids, err);
    if (rc) { free(provenance); return rc; }
    rc = chunk_from_ids(tok, opts, ids, n_ids, n_ids, s->heading,
                        s->pages, s->n_pages, provenance, s->n_pieces, s->char_start,
                        s->char_len,
                        list, err);
    free(ids);
    free(provenance);
    return rc;
}

static int append_sem_piece(sem_state *s, const char *separator, size_t separator_len,
                            const char *text, size_t len,
                            size_t page, size_t char_start, size_t char_len)
{
    return sem_piece_push(s, separator, separator_len, text, len, page, char_start, char_len);
}

static int sem_candidate_count(const ux_tok *tok, const ux_chunk_opts *opts,
                               const sem_state *s, const char *separator, size_t separator_len,
                               const char *text, size_t len,
                               size_t *count, ux_err *err)
{
    ux_buf b;
    int32_t *ids = NULL;
    size_t n_ids = 0;
    int rc;
    ux_buf_init(&b);
    if (s->text.n) ux_buf_puts(&b, s->text.p);
    if (b.n) ux_buf_put(&b, separator, separator_len);
    ux_buf_put(&b, text, len);
    if (b.oom) { ux_buf_free(&b); return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate semantic chunk text"); }
    rc = tokenize(tok, b.p ? b.p : "", b.n, opts, &ids, &n_ids, err);
    free(ids);
    ux_buf_free(&b);
    if (rc) return rc;
    *count = n_ids;
    return UX_OK;
}

static int sem_start_overlap(const ux_tok *tok, const ux_chunk_opts *opts,
                             const sem_state *previous, sem_state *next, ux_err *err)
{
    size_t first = previous->n_pieces, overlap_start, blocks = 0, total = 0, limit = opts->max_tokens / 4;
    int32_t *ids = NULL;
    size_t n_ids = 0;
    int rc;
    free(next->heading);
    next->heading = dup_n(previous->heading ? previous->heading : "",
                          previous->heading ? strlen(previous->heading) : 0);
    if (!next->heading) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate chunk heading");
    if (!opts->overlap || !previous->n_pieces) return UX_OK;
    while (first && blocks < opts->overlap) {
        const sem_piece *p = &previous->pieces[first - 1];
        rc = tokenize(tok, p->text, p->len, opts, &ids, &n_ids, err);
        free(ids); ids = NULL;
        if (rc) return rc;
        if (total + n_ids > limit) break;
        total += n_ids;
        first--;
        blocks++;
    }
    overlap_start = first;
    for (; first < previous->n_pieces; first++) {
        const sem_piece *p = &previous->pieces[first];
        if (append_sem_piece(next,
                             first == overlap_start ? "" : p->separator,
                             first == overlap_start ? 0 : p->separator_len,
                             p->text, p->len, p->page, p->char_start, p->char_len))
            return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot copy semantic overlap");
    }
    next->overlap_pieces = next->n_pieces;
    return UX_OK;
}

static int sem_add_piece(const ux_tok *tok, const ux_chunk_opts *opts,
                         sem_state *s, const char *separator, size_t separator_len,
                         const char *text, size_t len,
                         size_t page, size_t char_start, size_t char_len,
                         ux_chunk_list *list, ux_err *err)
{
    size_t count = 0;
    int rc;
    rc = sem_candidate_count(tok, opts, s, separator, separator_len, text, len, &count, err);
    if (rc) return rc;
    if (count > opts->max_tokens && s->text.n) {
        sem_state next;
        rc = emit_sem_state(tok, opts, s, list, err);
        if (rc) return rc;
        sem_state_init(&next);
        rc = sem_start_overlap(tok, opts, s, &next, err);
        if (rc) { sem_state_free(&next); return rc; }
        sem_state_free(s);
        *s = next;
        rc = sem_candidate_count(tok, opts, s, separator, separator_len, text, len, &count, err);
        if (rc) return rc;
        if (count > opts->max_tokens) {
            char *heading = dup_n(s->heading ? s->heading : "", s->heading ? strlen(s->heading) : 0);
            if (!heading) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate chunk heading");
            sem_state_free(s);
            sem_state_init(s);
            s->heading = heading;
            rc = sem_candidate_count(tok, opts, s, separator, separator_len,
                                     text, len, &count, err);
            if (rc) return rc;
            if (count > opts->max_tokens)
                return ux_fail(err, UX_E_INTERNAL, UX_NOPOS, "semantic piece exceeds max-token budget after reset");
        }
    }
    if (count > opts->max_tokens) return ux_fail(err, UX_E_INTERNAL, UX_NOPOS, "oversize semantic piece was not split");
    if (append_sem_piece(s, separator, separator_len, text, len, page, char_start, char_len))
        return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate semantic chunk text");
    return UX_OK;
}

static int hard_split_semantic(const ux_tok *tok, const ux_chunk_opts *opts,
                               const char *separator, size_t separator_len,
                               const char *text, size_t len, size_t page,
                               sem_state *s, ux_chunk_list *list, ux_err *err)
{
    int32_t *ids = NULL;
    size_t n_ids = 0, start = 0, step;
    int rc = tokenize(tok, text, len, opts, &ids, &n_ids, err);
    if (rc) return rc;
    step = opts->max_tokens > opts->overlap ? opts->max_tokens - opts->overlap : 0;
    if (!step) { free(ids); return ux_fail(err, UX_E_ARGS, UX_NOPOS, "semantic token overlap must be smaller than max tokens"); }
    while (start < n_ids) {
        size_t n = n_ids - start;
        char *part = NULL;
        size_t part_len = 0;
        if (n > opts->max_tokens) n = opts->max_tokens;
        rc = ux_tok_decode(tok, ids + start, n, &part, &part_len);
        if (rc) { free(ids); return ux_fail(err, (ux_code)rc, UX_NOPOS, "cannot decode semantic token window"); }
        rc = sem_add_piece(tok, opts, s,
                           start == 0 ? separator : "",
                           start == 0 ? separator_len : 0,
                           part, part_len, page, UX_NOPOS, UX_NOPOS, list, err);
        free(part);
        if (rc) { free(ids); return rc; }
        if (start + n >= n_ids) break;
        start += step;
    }
    free(ids);
    return UX_OK;
}

static int add_semantic_block(const ux_tok *tok, const ux_chunk_opts *opts,
                              const char *separator, size_t separator_len,
                              const char *text, size_t text_len, size_t page,
                              size_t char_start, size_t char_len, sem_state *s, ux_chunk_list *list,
                              ux_err *err)
{
    size_t i, part_start;
    int32_t *ids = NULL;
    size_t n_ids = 0;
    int rc;
    if (!text_len) return UX_OK;
    rc = tokenize(tok, text, text_len, opts, &ids, &n_ids, err);
    free(ids);
    if (rc) return rc;
    if (n_ids <= opts->max_tokens)
        return sem_add_piece(tok, opts, s, separator, separator_len,
                             text, text_len, page, char_start, char_len, list, err);

    /* Prefer sentence boundaries; only a still-oversize sentence is cut by tokens. */
    part_start = 0;
    for (i = 0; i < text_len; i++) {
        int sentence_end = (text[i] == '.' || text[i] == '!' || text[i] == '?') &&
                           (i + 1 == text_len || text[i + 1] == ' ' ||
                            text[i + 1] == '\n' || text[i + 1] == '\t');
        if (sentence_end || i + 1 == text_len) {
            size_t end = i + 1, n;
            while (end < text_len && (text[end] == ' ' || text[end] == '\n' || text[end] == '\t')) end++;
            n = end - part_start;
            rc = tokenize(tok, text + part_start, n, opts, &ids, &n_ids, err);
            free(ids); ids = NULL;
            if (rc) return rc;
            if (n_ids > opts->max_tokens)
                rc = hard_split_semantic(tok, opts,
                                         part_start == 0 ? separator : "",
                                         part_start == 0 ? separator_len : 0,
                                         text + part_start, n, page, s, list, err);
            else
                rc = sem_add_piece(tok, opts, s,
                                   part_start == 0 ? separator : "",
                                   part_start == 0 ? separator_len : 0,
                                   text + part_start, n, page,
                                   char_start == UX_NOPOS || char_len != text_len ||
                                     char_start > SIZE_MAX - part_start ?
                                     UX_NOPOS : char_start + part_start,
                                   char_len == text_len ? n : UX_NOPOS, list, err);
            if (rc) return rc;
            part_start = end;
        }
    }
    if (part_start < text_len)
        return hard_split_semantic(tok, opts, "", 0, text + part_start,
                                   text_len - part_start, page, s, list, err);
    return UX_OK;
}

static char *heading_path(char **levels)
{
    ux_buf b;
    size_t i;
    ux_buf_init(&b);
    for (i = 0; i < 6; i++) {
        if (!levels[i]) continue;
        if (b.n) ux_buf_puts(&b, " > ");
        ux_buf_put(&b, levels[i], strlen(levels[i]));
    }
    if (b.oom) { ux_buf_free(&b); return NULL; }
    if (!b.p) return dup_n("", 0);
    return b.p;
}

static int block_text(const ux_block *b, ux_buf *out)
{
    size_t r, c;
    if (b->kind == UX_TABLE) {
        for (r = 0; r < b->rows; r++) {
            if (r) ux_buf_putc(out, '\n');
            for (c = 0; c < b->cols; c++) {
                if (c) ux_buf_puts(out, " | ");
                ux_buf_put(out, b->cells[r * b->cols + c].p, b->cells[r * b->cols + c].n);
            }
        }
    } else if (b->kind == UX_PICTURE && b->desc.n) {
        ux_buf_put(out, b->desc.p, b->desc.n);
    } else if (b->kind != UX_PAGEBREAK && b->text.n) {
        ux_buf_put(out, b->text.p, b->text.n);
    }
    return out->oom ? -1 : 0;
}

static int append_fixed_text(const ux_doc *doc, ux_buf *text)
{
    const ux_block *b;
    for (b = doc->head; b; b = b->next) {
        ux_buf part;
        ux_buf_init(&part);
        if (b->layer != UX_LAYER_BODY || b->kind == UX_PAGEBREAK) {
            ux_buf_free(&part);
            if (b->kind == UX_PAGEBREAK && text->n) ux_buf_puts(text, "\n\n");
            continue;
        }
        if (block_text(b, &part)) { ux_buf_free(&part); return -1; }
        if (part.n && text->n) ux_buf_puts(text, "\n\n");
        if (part.n) ux_buf_put(text, part.p, part.n);
        ux_buf_free(&part);
    }
    return text->oom ? -1 : 0;
}

static int chunks_fixed(const ux_doc *doc, const ux_tok *tok, const ux_chunk_opts *opts,
                        ux_chunk_list *out, ux_err *err)
{
    ux_buf text;
    int32_t *ids = NULL;
    size_t n_ids = 0, start = 0, reserve, capacity, step;
    int rc;
    ux_buf_init(&text);
    if (append_fixed_text(doc, &text)) { ux_buf_free(&text); return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate fixed chunk source text"); }
    rc = tokenize(tok, text.p ? text.p : "", text.n, opts, &ids, &n_ids, err);
    if (rc) { ux_buf_free(&text); return rc; }
    reserve = opts->pad_reserve >= 0 ? (size_t)opts->pad_reserve : (opts->max_tokens / 64 > 4 ? opts->max_tokens / 64 : 4);
    if (reserve >= opts->max_tokens) {
        free(ids); ux_buf_free(&text);
        return ux_fail(err, UX_E_ARGS, UX_NOPOS, "pad reserve must be smaller than max tokens");
    }
    capacity = opts->max_tokens - reserve;
    if (opts->overlap >= capacity) {
        free(ids); ux_buf_free(&text);
        return ux_fail(err, UX_E_ARGS, UX_NOPOS, "fixed token overlap must be smaller than chunk capacity");
    }
    step = capacity - opts->overlap;
    if (opts->pad && ux_tok_pad_id(tok) == UX_TOK_NO_ID) {
        free(ids); ux_buf_free(&text);
        return ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "fixed padding requested but GGUF has no pad token id");
    }
    while (start < n_ids) {
        size_t content = n_ids - start, n_ids_out;
        size_t char_start = UX_NOPOS, char_len = UX_NOPOS;
        char *prefix = NULL, *window_text = NULL;
        size_t prefix_len = 0, window_len = 0;
        int32_t *window;
        ux_chunk_provenance provenance;
        if (content > capacity) content = capacity;
        if (opts->min_fill_explicit && out->n &&
            content < opts->max_tokens * opts->min_fill) break;
        n_ids_out = opts->pad ? opts->max_tokens : content;
        window = (int32_t *)malloc(n_ids_out * sizeof *window);
        if (!window) { free(ids); ux_buf_free(&text); return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate fixed token window"); }
        memcpy(window, ids + start, content * sizeof *window);
        if (opts->pad) {
            size_t p;
            for (p = content; p < n_ids_out; p++) window[p] = (int32_t)ux_tok_pad_id(tok);
        }
        if (ux_tok_decode(tok, ids, start, &prefix, &prefix_len) == UX_OK &&
            ux_tok_decode(tok, ids + start, content, &window_text, &window_len) == UX_OK) {
            char_start = prefix_len;
            char_len = window_len;
        }
        free(prefix);
        free(window_text);
        provenance.page = 0;
        provenance.char_start = char_start;
        provenance.char_length = char_len;
        rc = chunk_from_ids(tok, opts, window, n_ids_out, content, "", NULL, 0,
                            &provenance, 1, char_start, char_len, out, err);
        free(window);
        if (rc) { free(ids); ux_buf_free(&text); return rc; }
        if (start + content >= n_ids) break;
        start += step;
    }
    free(ids);
    ux_buf_free(&text);
    return UX_OK;
}

static int chunks_semantic(const ux_doc *doc, const ux_tok *tok, const ux_chunk_opts *opts,
                           ux_chunk_list *out, ux_err *err)
{
    const ux_block *b;
    char *levels[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
    sem_state state;
    int rc = UX_OK;
    sem_state_init(&state);
    for (b = doc->head; b; b = b->next) {
        if (b->layer != UX_LAYER_BODY) continue;
        if (b->kind == UX_PAGEBREAK) {
            rc = emit_sem_state(tok, opts, &state, out, err);
            if (rc) goto done;
            if (out->n) out->items[out->n - 1].barrier_after = 1;
            sem_state_free(&state);
            sem_state_init(&state);
            state.heading = heading_path(levels);
            if (!state.heading) { rc = ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate heading path"); goto done; }
            continue;
        }
        if (b->kind == UX_HEADING || b->kind == UX_SECTION) {
            size_t level = b->kind == UX_SECTION ? (size_t)(b->level + 1) : (size_t)b->level;
            char *path;
            if (level < 1) level = 1;
            if (level > 6) level = 6;
            rc = emit_sem_state(tok, opts, &state, out, err);
            if (rc) goto done;
            sem_state_free(&state);
            sem_state_init(&state);
            free(levels[level - 1]);
            levels[level - 1] = dup_n(b->text.p ? b->text.p : "", b->text.n);
            if (!levels[level - 1]) { rc = ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate heading path"); goto done; }
            {
                size_t i;
                for (i = level; i < 6; i++) { free(levels[i]); levels[i] = NULL; }
            }
            path = heading_path(levels);
            if (!path) { rc = ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate heading path"); goto done; }
            free(state.heading);
            state.heading = path;
            continue;
        }
        {
            ux_buf part;
            ux_buf_init(&part);
            if (block_text(b, &part)) {
                ux_buf_free(&part);
                rc = ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot allocate semantic block text");
                goto done;
            }
            if (part.n) {
                int32_t *ids = NULL;
                size_t n_ids = 0;
                rc = tokenize(tok, part.p, part.n, opts, &ids, &n_ids, err);
                free(ids);
                if (!rc) {
                    if (n_ids > opts->max_tokens)
                        rc = add_semantic_block(tok, opts, "\n\n", 2, part.p, part.n, b->prov.page,
                                                b->prov.char_start,
                                                b->kind == UX_TABLE ? UX_NOPOS : b->prov.char_len,
                                                &state, out, err);
                    else
                        rc = sem_add_piece(tok, opts, &state, "\n\n", 2, part.p, part.n,
                                           b->prov.page, b->prov.char_start,
                                           b->kind == UX_TABLE ? UX_NOPOS : b->prov.char_len, out, err);
                }
            }
            ux_buf_free(&part);
            if (rc) goto done;
        }
    }
    rc = emit_sem_state(tok, opts, &state, out, err);
    if (rc) goto done;
    if (out->n > 1 && opts->min_fill > 0) {
        ux_chunk *last = &out->items[out->n - 1], *prev = &out->items[out->n - 2];
        if (!prev->barrier_after && last->token_count < opts->max_tokens * opts->min_fill &&
            strcmp(prev->heading_path, last->heading_path) == 0) {
            ux_buf merged;
            int32_t *ids = NULL;
            size_t n_ids = 0, p, merged_char_len = UX_NOPOS;
            ux_chunk_list temporary = {0};
            ux_buf_init(&merged);
            ux_buf_put(&merged, prev->text, prev->text_len);
            if (state.overlap_pieces && state.overlap_pieces < state.n_pieces) {
                for (p = state.overlap_pieces; p < state.n_pieces; p++) {
                    if (merged.n)
                        ux_buf_put(&merged, state.pieces[p].separator,
                                   state.pieces[p].separator_len);
                    ux_buf_put(&merged, state.pieces[p].text, state.pieces[p].len);
                }
            } else {
                if (merged.n) ux_buf_puts(&merged, "\n\n");
                ux_buf_put(&merged, last->text, last->text_len);
            }
            if (merged.oom) { ux_buf_free(&merged); rc = ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot merge final semantic chunks"); goto done; }
            rc = tokenize(tok, merged.p, merged.n, opts, &ids, &n_ids, err);
            if (rc) { free(ids); ux_buf_free(&merged); goto done; }
            if (prev->char_start != UX_NOPOS && last->char_start != UX_NOPOS &&
                last->char_length != UX_NOPOS && last->char_start <= SIZE_MAX - last->char_length) {
                size_t end = last->char_start + last->char_length;
                if (end >= prev->char_start) merged_char_len = end - prev->char_start;
            }
            if (n_ids <= opts->max_tokens) {
                ux_chunk replacement;
                memset(&replacement, 0, sizeof replacement);
                rc = chunk_from_ids(tok, opts, ids, n_ids, n_ids, prev->heading_path,
                                    NULL, 0, NULL, 0, prev->char_start,
                                    merged_char_len,
                                    &temporary, err);
                if (!rc) {
                    replacement = temporary.items[0];
                    free(temporary.items);
                    temporary.items = NULL;
                    temporary.n = temporary.cap = 0;
                    for (p = 0; p < prev->n_pages; p++) {
                        if (page_add(&replacement, prev->pages[p])) { rc = UX_E_NOMEM; break; }
                    }
                    for (p = 0; !rc && p < last->n_pages; p++) {
                        if (page_add(&replacement, last->pages[p])) { rc = UX_E_NOMEM; break; }
                    }
                    for (p = 0; !rc && p < prev->n_provenance; p++) {
                        if (provenance_add(&replacement, prev->provenance[p])) { rc = UX_E_NOMEM; break; }
                    }
                    if (state.overlap_pieces && state.overlap_pieces < state.n_pieces) {
                        size_t i;
                        for (i = state.overlap_pieces; !rc && i < state.n_pieces; i++) {
                            ux_chunk_provenance provenance = {
                                state.pieces[i].page,
                                state.pieces[i].char_start,
                                state.pieces[i].char_len
                            };
                            if (provenance_add(&replacement, provenance)) rc = UX_E_NOMEM;
                        }
                    } else {
                        for (p = 0; !rc && p < last->n_provenance; p++) {
                            if (provenance_add(&replacement, last->provenance[p])) { rc = UX_E_NOMEM; break; }
                        }
                    }
                    if (rc) {
                        chunk_clear(&replacement);
                        free(ids);
                        ux_buf_free(&merged);
                        rc = ux_fail(err, UX_E_NOMEM, UX_NOPOS, "cannot merge chunk page lists");
                        goto done;
                    }
                    chunk_clear(prev);
                    chunk_clear(last);
                    out->items[out->n - 2] = replacement;
                    out->n--;
                    out->items[out->n - 1].seq = out->n - 1;
                }
            }
            ux_chunks_free(&temporary);
            free(ids);
            ux_buf_free(&merged);
        }
    }
done:
    {
        size_t i;
        for (i = 0; i < 6; i++) free(levels[i]);
    }
    sem_state_free(&state);
    return rc;
}

int ux_chunks_build(const ux_doc *doc, const ux_tok *tok,
                    const ux_chunk_opts *opts, ux_chunk_list *out, ux_err *err)
{
    ux_chunk_opts defaults;
    if (!doc || !tok || !out) return ux_fail(err, UX_E_TOKENIZER, UX_NOPOS, "chunking requires a document and GGUF tokenizer");
    memset(&defaults, 0, sizeof defaults);
    defaults.shape = UX_SHAPE_SEMANTIC;
    defaults.max_tokens = 512;
    defaults.min_fill = 0.20;
    defaults.pad_reserve = -1;
    if (!opts) opts = &defaults;
    memset(out, 0, sizeof *out);
    if (!opts->max_tokens || opts->min_fill < 0 || opts->min_fill > 1 ||
        (opts->shape != UX_SHAPE_SEMANTIC && opts->shape != UX_SHAPE_FIXED))
        return ux_fail(err, UX_E_ARGS, UX_NOPOS, "invalid chunking options");
    return opts->shape == UX_SHAPE_FIXED
         ? chunks_fixed(doc, tok, opts, out, err)
         : chunks_semantic(doc, tok, opts, out, err);
}

int ux_ser_chunks(const ux_doc *doc, const ux_ser_opts *opts, ux_buf *out)
{
    ux_chunk_list chunks;
    ux_err local_err;
    ux_err *err = opts && opts->err ? opts->err : &local_err;
    size_t i, j;
    int rc;
    if (!opts || !opts->tokenizer || !opts->chunks) return UX_E_TOKENIZER;
    memset(err, 0, sizeof *err);
    rc = ux_chunks_build(doc, opts->tokenizer, opts->chunks, &chunks, err);
    if (rc) return rc;
    for (i = 0; i < chunks.n; i++) {
        ux_chunk *c = &chunks.items[i];
        ux_jw w;
        ux_jw_init(&w, out, 0);
        ux_jw_obj(&w);
        ux_jw_key(&w, "seq"); ux_jw_uint(&w, c->seq);
        ux_jw_key(&w, "text"); ux_jw_str(&w, c->text, c->text_len);
        ux_jw_key(&w, "token_count"); ux_jw_uint(&w, c->token_count);
        ux_jw_key(&w, "heading_path");
        if (c->heading_path && c->heading_path[0]) ux_jw_cstr(&w, c->heading_path);
        else ux_jw_null(&w);
        ux_jw_key(&w, "pages"); ux_jw_arr(&w);
        for (j = 0; j < c->n_pages; j++) ux_jw_uint(&w, c->pages[j]);
        ux_jw_arr_end(&w);
        ux_jw_key(&w, "provenance"); ux_jw_arr(&w);
        for (j = 0; j < c->n_provenance; j++) {
            const ux_chunk_provenance *p = &c->provenance[j];
            ux_jw_obj(&w);
            ux_jw_key(&w, "page");
            if (p->page) ux_jw_uint(&w, p->page); else ux_jw_null(&w);
            ux_jw_key(&w, "char_start");
            if (p->char_start == UX_NOPOS) ux_jw_null(&w); else ux_jw_uint(&w, p->char_start);
            ux_jw_key(&w, "char_length");
            if (p->char_length == UX_NOPOS) ux_jw_null(&w); else ux_jw_uint(&w, p->char_length);
            ux_jw_obj_end(&w);
        }
        ux_jw_arr_end(&w);
        ux_jw_key(&w, "char_start");
        if (c->char_start == UX_NOPOS) ux_jw_null(&w); else ux_jw_uint(&w, c->char_start);
        ux_jw_key(&w, "char_length");
        if (c->char_length == UX_NOPOS) ux_jw_null(&w); else ux_jw_uint(&w, c->char_length);
        if (opts->chunks->include_token_ids) {
            ux_jw_key(&w, "token_ids"); ux_jw_arr(&w);
            for (j = 0; j < c->n_token_ids; j++) ux_jw_int(&w, c->token_ids[j]);
            ux_jw_arr_end(&w);
        }
        ux_jw_obj_end(&w);
        ux_buf_putc(out, '\n');
        if (w.overflow || out->oom) { rc = out->oom ? UX_E_NOMEM : UX_E_INTERNAL; break; }
    }
    ux_chunks_free(&chunks);
    return rc;
}
