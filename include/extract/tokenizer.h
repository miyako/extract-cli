/* tokenizer.h - vocab-only GGUF tokenizer API */
#ifndef EXTRACT_TOKENIZER_H
#define EXTRACT_TOKENIZER_H

#include <stddef.h>
#include <stdint.h>

#include "diag.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UX_TOK_NO_ID UINT32_MAX

typedef struct ux_tok ux_tok;

int ux_tok_open(const char *path, ux_tok **t, ux_err *err);
void ux_tok_close(ux_tok *t);
int ux_tok_encode(const ux_tok *t, const char *utf8, size_t len, int add_special,
                  int32_t *out, size_t cap, size_t *n_out, ux_err *err);
int ux_tok_decode(const ux_tok *t, const int32_t *ids, size_t n,
                  char **out_utf8, size_t *out_len);
uint32_t ux_tok_pad_id(const ux_tok *t);
const char *ux_tok_model(const ux_tok *t);
const char *ux_tok_pre(const ux_tok *t);

#ifdef __cplusplus
}
#endif
#endif
