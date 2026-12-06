/* zip.h - DEFLATE decoder and ZIP archive reader (no dependencies) */
#ifndef EXTRACT_ZIP_H
#define EXTRACT_ZIP_H

#include <stddef.h>
#include <stdint.h>
#include "buf.h"
#include "diag.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Raw DEFLATE (RFC 1951). Appends to out; fails with UX_E_CAP when the output
 * would exceed max_out (0 = unlimited) and UX_E_FMT on corrupt data.
 * *consumed (may be NULL) receives the number of input bytes used. */
int ux_inflate(const uint8_t *in, size_t n, ux_buf *out, size_t max_out, size_t *consumed);

/* zlib wrapper (RFC 1950) around DEFLATE, as used by PDF FlateDecode.
 * Truncated streams keep whatever was decoded and return UX_E_FMT. */
int ux_zlib_inflate(const uint8_t *in, size_t n, ux_buf *out, size_t max_out);

typedef struct {
    const char *name;     /* NUL-terminated copy owned by the archive */
    size_t      name_len;
    uint32_t    method;   /* 0 stored, 8 deflate */
    uint32_t    flags;
    uint64_t    csize, usize;
    uint64_t    local_offset;
} ux_zip_entry;

typedef struct {
    const uint8_t *data;
    size_t         len;
    ux_zip_entry  *entries;
    size_t         n_entries;
    char          *names;    /* backing store for entry names */
    uint64_t       total_usize;
} ux_zip;

int  ux_zip_open(ux_zip *z, const uint8_t *data, size_t len, ux_err *err);
void ux_zip_close(ux_zip *z);
/* Case-insensitive lookup; a leading '/' in name is ignored. */
const ux_zip_entry *ux_zip_find(const ux_zip *z, const char *name);
/* Decompress one entry into out (reset first). max_out caps the size. */
int  ux_zip_read(const ux_zip *z, const ux_zip_entry *e, ux_buf *out, size_t max_out, ux_err *err);
/* The first n bytes (or fewer) of an entry, without decompressing the rest. */
int  ux_zip_peek(const ux_zip *z, const ux_zip_entry *e, ux_buf *out, size_t n);

#ifdef __cplusplus
}
#endif
#endif
