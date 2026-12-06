/* cfb.h - Compound File Binary (OLE2) reader: legacy Office and Outlook .msg */
#ifndef EXTRACT_CFB_H
#define EXTRACT_CFB_H

#include <stddef.h>
#include <stdint.h>
#include "buf.h"
#include "diag.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UX_CFB_NONE ((uint32_t)0xFFFFFFFFu)

typedef struct {
    char     name[100]; /* UTF-8 */
    uint8_t  type;      /* 1 storage, 2 stream, 5 root */
    uint32_t left, right, child;
    uint32_t start;
    uint64_t size;
} ux_cfb_entry;

typedef struct {
    const uint8_t *data;
    size_t         len;
    unsigned       shift, mini_shift;
    uint32_t       mini_cutoff;
    uint32_t      *fat;
    size_t         n_fat;
    uint32_t      *minifat;
    size_t         n_minifat;
    ux_cfb_entry  *dir;
    size_t         n_dir;
    ux_buf         mini; /* the root entry's mini stream */
} ux_cfb;

int  ux_cfb_open(ux_cfb *c, const uint8_t *data, size_t len, ux_err *err);
void ux_cfb_close(ux_cfb *c);
/* Child of storage `parent` (0 = root) named `name`, ASCII case folded.
 * Returns the directory index or UX_CFB_NONE. */
uint32_t ux_cfb_find(const ux_cfb *c, uint32_t parent, const char *name);
/* Children of a storage in directory-tree order; returns the count (at
 * most cap stored in out). */
size_t ux_cfb_children(const ux_cfb *c, uint32_t parent, uint32_t *out, size_t cap);
/* Read a stream into out (reset first). Fails with UX_E_CAP above max
 * bytes (0 = unlimited). A chain that ends early yields what was read. */
int  ux_cfb_read(const ux_cfb *c, uint32_t idx, ux_buf *out, size_t max);

#ifdef __cplusplus
}
#endif
#endif
