/* zip.c - ZIP reader over an in-memory archive (central directory based,
 * ZIP64 aware). Only stored and deflate entries are supported. */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "extract/zip.h"

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }

#define ZIP_MAX_ENTRIES 200000

int ux_zip_open(ux_zip *z, const uint8_t *d, size_t len, ux_err *err)
{
    size_t eocd = (size_t)-1, i, lim, names_len = 0, off;
    uint64_t cd_off, cd_size, count;
    memset(z, 0, sizeof *z);
    z->data = d;
    z->len = len;
    if (len < 22) return ux_fail(err, UX_E_FMT, 0, "zip: too short");
    lim = len - 22 > 65535 ? len - 22 - 65535 : 0;
    for (i = len - 22 + 1; i-- > lim;)
        if (d[i] == 'P' && d[i + 1] == 'K' && d[i + 2] == 5 && d[i + 3] == 6) { eocd = i; break; }
    if (eocd == (size_t)-1) return ux_fail(err, UX_E_FMT, 0, "zip: end of central directory not found");
    count = rd16(d + eocd + 10);
    cd_size = rd32(d + eocd + 12);
    cd_off = rd32(d + eocd + 16);
    if ((count == 0xFFFF || cd_off == 0xFFFFFFFFu || cd_size == 0xFFFFFFFFu) && eocd >= 20 &&
        rd32(d + eocd - 20) == 0x07064b50) {
        uint64_t z64 = rd64(d + eocd - 20 + 8);
        if (z64 + 56 <= len && rd32(d + z64) == 0x06064b50) {
            count = rd64(d + z64 + 32);
            cd_size = rd64(d + z64 + 40);
            cd_off = rd64(d + z64 + 48);
        }
    }
    if (cd_off > len || cd_size > len - cd_off) {
        /* archives with a prefix (self-extractors): central dir right before EOCD */
        if (cd_size <= eocd) cd_off = eocd - cd_size;
        else return ux_fail(err, UX_E_FMT, eocd, "zip: central directory out of range");
    }
    if (count > ZIP_MAX_ENTRIES) return ux_fail(err, UX_E_CAP, eocd, "zip: %llu entries", (unsigned long long)count);
    z->entries = (ux_zip_entry *)calloc(count ? (size_t)count : 1, sizeof(ux_zip_entry));
    if (!z->entries) return ux_fail(err, UX_E_NOMEM, 0, "zip: out of memory");
    /* first pass: name sizes */
    for (off = (size_t)cd_off, i = 0; i < count; i++) {
        size_t nl, el, cl;
        if (off + 46 > len || rd32(d + off) != 0x02014b50) break;
        nl = rd16(d + off + 28);
        el = rd16(d + off + 30);
        cl = rd16(d + off + 32);
        names_len += nl + 1;
        off += 46 + nl + el + cl;
    }
    z->names = (char *)malloc(names_len ? names_len : 1);
    if (!z->names) { ux_zip_close(z); return ux_fail(err, UX_E_NOMEM, 0, "zip: out of memory"); }
    names_len = 0;
    for (off = (size_t)cd_off, i = 0; i < count; i++) {
        ux_zip_entry *e = &z->entries[z->n_entries];
        size_t nl, el, cl, x;
        if (off + 46 > len || rd32(d + off) != 0x02014b50) break;
        nl = rd16(d + off + 28);
        el = rd16(d + off + 30);
        cl = rd16(d + off + 32);
        if (off + 46 + nl + el > len) break;
        e->flags = rd16(d + off + 8);
        e->method = rd16(d + off + 10);
        e->csize = rd32(d + off + 20);
        e->usize = rd32(d + off + 24);
        e->local_offset = rd32(d + off + 42);
        memcpy(z->names + names_len, d + off + 46, nl);
        z->names[names_len + nl] = '\0';
        e->name = z->names + names_len;
        e->name_len = nl;
        names_len += nl + 1;
        /* ZIP64 extra field */
        for (x = off + 46 + nl; x + 4 <= off + 46 + nl + el;) {
            uint32_t id = rd16(d + x), sz = rd16(d + x + 2);
            size_t p = x + 4;
            if (x + 4 + sz > off + 46 + nl + el) break;
            if (id == 1) {
                if (e->usize == 0xFFFFFFFFu && p + 8 <= x + 4 + sz) { e->usize = rd64(d + p); p += 8; }
                if (e->csize == 0xFFFFFFFFu && p + 8 <= x + 4 + sz) { e->csize = rd64(d + p); p += 8; }
                if (e->local_offset == 0xFFFFFFFFu && p + 8 <= x + 4 + sz) e->local_offset = rd64(d + p);
            }
            x += 4 + sz;
        }
        z->total_usize += e->usize;
        z->n_entries++;
        off += 46 + nl + el + cl;
    }
    if (!z->n_entries && count) { ux_zip_close(z); return ux_fail(err, UX_E_FMT, (size_t)cd_off, "zip: corrupt central directory"); }
    return 0;
}

void ux_zip_close(ux_zip *z)
{
    free(z->entries);
    free(z->names);
    memset(z, 0, sizeof *z);
}

const ux_zip_entry *ux_zip_find(const ux_zip *z, const char *name)
{
    size_t i, n;
    while (*name == '/') name++;
    n = strlen(name);
    for (i = 0; i < z->n_entries; i++) {
        const ux_zip_entry *e = &z->entries[i];
        const char *en = e->name;
        size_t el = e->name_len, k;
        if (el && en[0] == '/') { en++; el--; }
        if (el != n) continue;
        for (k = 0; k < n; k++) {
            char a = en[k] == '\\' ? '/' : en[k];
            if (tolower((unsigned char)a) != tolower((unsigned char)name[k])) break;
        }
        if (k == n) return e;
    }
    return NULL;
}

int ux_zip_read(const ux_zip *z, const ux_zip_entry *e, ux_buf *out, size_t max_out, ux_err *err)
{
    uint64_t lo = e->local_offset;
    size_t start;
    int rc;
    ux_buf_reset(out);
    if (e->flags & 1) return ux_fail(err, UX_E_PASSWORD, (size_t)lo, "zip: %s is encrypted", e->name);
    if (lo + 30 > z->len || rd32(z->data + lo) != 0x04034b50)
        return ux_fail(err, UX_E_FMT, (size_t)lo, "zip: bad local header for %s", e->name);
    start = (size_t)lo + 30 + rd16(z->data + lo + 26) + rd16(z->data + lo + 28);
    if (start > z->len || e->csize > z->len - start)
        return ux_fail(err, UX_E_FMT, start, "zip: %s is truncated", e->name);
    if (max_out && e->usize > max_out)
        return ux_fail(err, UX_E_CAP, start, "zip: %s expands to %llu bytes", e->name, (unsigned long long)e->usize);
    if (e->method == 0) {
        ux_buf_put(out, z->data + start, (size_t)e->csize);
        return out->oom ? ux_fail(err, UX_E_NOMEM, start, "zip: out of memory") : 0;
    }
    if (e->method != 8)
        return ux_fail(err, UX_E_FMT, start, "zip: %s uses unsupported method %u", e->name, (unsigned)e->method);
    if (e->usize && !ux_buf_reserve(out, (size_t)(e->usize < ((size_t)1 << 30) ? e->usize : 0)))
        return ux_fail(err, UX_E_NOMEM, start, "zip: out of memory");
    rc = ux_inflate(z->data + start, (size_t)e->csize, out, max_out, NULL);
    if (rc == UX_E_CAP) return ux_fail(err, UX_E_CAP, start, "zip: %s exceeds the expansion cap", e->name);
    if (rc == UX_E_NOMEM) return ux_fail(err, UX_E_NOMEM, start, "zip: out of memory");
    if (rc) return ux_fail(err, UX_E_FMT, start, "zip: %s: corrupt deflate data", e->name);
    return 0;
}

int ux_zip_peek(const ux_zip *z, const ux_zip_entry *e, ux_buf *out, size_t n)
{
    uint64_t lo = e->local_offset;
    size_t start;
    int rc;
    ux_buf_reset(out);
    if ((e->flags & 1) || lo + 30 > z->len || rd32(z->data + lo) != 0x04034b50) return UX_E_FMT;
    start = (size_t)lo + 30 + rd16(z->data + lo + 26) + rd16(z->data + lo + 28);
    if (start > z->len || e->csize > z->len - start) return UX_E_FMT;
    if (e->method == 0) {
        ux_buf_put(out, z->data + start, (size_t)(e->csize < n ? e->csize : n));
        return out->oom ? UX_E_NOMEM : 0;
    }
    if (e->method != 8) return UX_E_FMT;
    /* a stored block or a match that crosses the cap is not written: leave room for one */
    rc = ux_inflate(z->data + start, (size_t)e->csize, out, n + 65536, NULL);
    if (rc == UX_E_CAP || (rc == UX_E_FMT && out->n >= n)) rc = 0;
    if (out->n > n) out->n = n;
    return rc;
}
