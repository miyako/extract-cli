/* serializer.h - IR to output formats */
#ifndef EXTRACT_SERIALIZER_H
#define EXTRACT_SERIALIZER_H

#include <stdint.h>
#include "buf.h"
#include "chunker.h"
#include "doc.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ux_ser_opts {
    const char *name;        /* document name: source stem */
    const char *filename;    /* source file name with extension */
    uint64_t    binary_hash; /* see ux_binary_hash */
    int         json_indent; /* default 2 */
    int         md_raw;      /* md: no escaping of & < > _ (internal use) */
    const ux_tok       *tokenizer; /* chunks: required */
    const ux_chunk_opts *chunks;   /* chunks options */
    ux_err      *err;        /* optional serializer diagnostic */
} ux_ser_opts;

typedef int (*ux_ser_fn)(const ux_doc *d, const ux_ser_opts *o, ux_buf *out);

typedef struct {
    const char *name; /* --to value */
    const char *ext;  /* output file extension */
    ux_ser_fn   fn;
} ux_serializer;

const ux_serializer *ux_serializers(void); /* {NULL}-terminated */
const ux_serializer *ux_serializer_by_name(const char *name);

int ux_ser_md(const ux_doc *, const ux_ser_opts *, ux_buf *);
int ux_ser_text(const ux_doc *, const ux_ser_opts *, ux_buf *);
int ux_ser_json(const ux_doc *, const ux_ser_opts *, ux_buf *);
int ux_ser_yaml(const ux_doc *, const ux_ser_opts *, ux_buf *);
int ux_ser_html(const ux_doc *, const ux_ser_opts *, ux_buf *);
int ux_ser_doctags(const ux_doc *, const ux_ser_opts *, ux_buf *);
int ux_ser_chunks(const ux_doc *, const ux_ser_opts *, ux_buf *);

/* Low 64 bits of SHA-256 of the input bytes (docling's binary_hash). */
uint64_t ux_binary_hash(const uint8_t *data, size_t len);
void     ux_sha256(const uint8_t *data, size_t len, uint8_t out[32]);

#ifdef __cplusplus
}
#endif
#endif
