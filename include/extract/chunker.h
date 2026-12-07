/* chunker.h - token-accurate document chunking */
#ifndef EXTRACT_CHUNKER_H
#define EXTRACT_CHUNKER_H

#include "doc.h"
#include "tokenizer.h"
#include "buf.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UX_SHAPE_SEMANTIC,
    UX_SHAPE_FIXED
} ux_chunk_shape;

typedef struct ux_chunk_opts {
    ux_chunk_shape shape;
    uint32_t max_tokens;
    uint32_t overlap;
    double min_fill;
    int min_fill_explicit;
    int pad;
    int pad_reserve; /* -1 selects max(4, max_tokens / 64) */
    int add_special;
    int include_token_ids;
} ux_chunk_opts;

typedef struct {
    size_t page;
    size_t char_start;
    size_t char_length;
} ux_chunk_provenance;

typedef struct {
    char *text;
    size_t text_len;
    size_t token_count;
    size_t seq;
    size_t *pages;
    size_t n_pages;
    ux_chunk_provenance *provenance;
    size_t n_provenance;
    char *heading_path;
    size_t char_start;
    size_t char_length;
    int32_t *token_ids;
    size_t n_token_ids;
    int barrier_after;
} ux_chunk;

typedef struct {
    ux_chunk *items;
    size_t n, cap;
} ux_chunk_list;

struct ux_ser_opts;
int ux_chunks_build(const ux_doc *doc, const ux_tok *tok,
                    const ux_chunk_opts *opts, ux_chunk_list *out, ux_err *err);
void ux_chunks_free(ux_chunk_list *chunks);
int ux_ser_chunks(const ux_doc *doc, const struct ux_ser_opts *opts, ux_buf *out);

#ifdef __cplusplus
}
#endif
#endif
