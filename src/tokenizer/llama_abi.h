#ifndef EXTRACT_LLAMA_ABI_H
#define EXTRACT_LLAMA_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int ux_llama_open(const char *path, void **backend, char *message, size_t message_cap);
void ux_llama_close(void *backend);
int ux_llama_encode(void *backend, const char *text, size_t len, int add_special,
                    int32_t *ids, size_t cap, size_t *n_ids,
                    char *message, size_t message_cap);
int ux_llama_decode(void *backend, const int32_t *ids, size_t n_ids,
                    char **text, size_t *len, char *message, size_t message_cap);
uint32_t ux_llama_pad_id(const void *backend);
const char *ux_llama_model(const void *backend);
const char *ux_llama_pre(const void *backend);

#ifdef __cplusplus
}
#endif

#endif
