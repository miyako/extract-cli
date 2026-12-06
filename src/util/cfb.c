/* cfb.c - Compound File Binary (MS-CFB) reader
 *
 * Every chain walk is bounded by the number of sectors, so cyclic FAT or
 * directory trees end instead of looping. Sectors past the end of a
 * truncated file read as missing: the chain stops there.
 */
#include <stdlib.h>
#include <string.h>

#include "extract/cfb.h"
#include "extract/utf.h"

#define FREESECT   0xFFFFFFFFu
#define ENDOFCHAIN 0xFFFFFFFEu
#define MAXREGSECT 0xFFFFFFFAu

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* pointer to sector n, or NULL if it lies outside the file */
static const uint8_t *sector(const ux_cfb *c, uint32_t n)
{
    size_t ssz = (size_t)1 << c->shift;
    size_t off;
    if (n >= MAXREGSECT) return NULL;
    off = ((size_t)n + 1) << c->shift;
    if (off / ssz != (size_t)n + 1 || off > c->len || c->len - off < ssz) {
        /* a short last sector (truncated file) is still usable */
        if (off < c->len && off / ssz == (size_t)n + 1) return c->data + off;
        return NULL;
    }
    return c->data + off;
}

static size_t sector_avail(const ux_cfb *c, uint32_t n)
{
    size_t ssz = (size_t)1 << c->shift, off = ((size_t)n + 1) << c->shift;
    if (off >= c->len) return 0;
    return c->len - off < ssz ? c->len - off : ssz;
}

/* Read a regular-sector chain into out. */
static int read_chain(const ux_cfb *c, uint32_t start, uint64_t size, ux_buf *out, size_t max)
{
    size_t ssz = (size_t)1 << c->shift, steps = 0;
    uint32_t s = start;
    if (max && size > max) return UX_E_CAP;
    if (size > c->len + ssz) size = c->len + ssz; /* cannot hold more than the file */
    if (!ux_buf_reserve(out, (size_t)size)) return UX_E_NOMEM;
    while (s < MAXREGSECT && out->n < size && steps++ <= c->n_fat) {
        const uint8_t *p = sector(c, s);
        size_t take = sector_avail(c, s), want = (size_t)size - out->n;
        if (!p || !take) break;
        ux_buf_put(out, p, take < want ? take : want);
        if (s >= c->n_fat) break;
        s = c->fat[s];
    }
    return out->oom ? UX_E_NOMEM : 0;
}

static int read_mini(const ux_cfb *c, uint32_t start, uint64_t size, ux_buf *out)
{
    size_t msz = (size_t)1 << c->mini_shift, steps = 0;
    uint32_t s = start;
    if (!ux_buf_reserve(out, (size_t)size)) return UX_E_NOMEM;
    while (s < MAXREGSECT && out->n < size && steps++ <= c->n_minifat) {
        size_t off = (size_t)s << c->mini_shift, want = (size_t)size - out->n, take;
        if (off >= c->mini.n) break;
        take = c->mini.n - off < msz ? c->mini.n - off : msz;
        ux_buf_put(out, c->mini.p + off, take < want ? take : want);
        if (s >= c->n_minifat) break;
        s = c->minifat[s];
    }
    return out->oom ? UX_E_NOMEM : 0;
}

/* load a uint32 table stored in a sector chain (directory, minifat) */
static int load_u32_chain(const ux_cfb *c, uint32_t start, uint32_t **tab, size_t *n)
{
    ux_buf b;
    int rc;
    ux_buf_init(&b);
    rc = read_chain(c, start, (uint64_t)c->len, &b, 0);
    if (rc) { ux_buf_free(&b); return rc; }
    *n = b.n / 4;
    *tab = (uint32_t *)malloc((*n ? *n : 1) * sizeof(uint32_t));
    if (!*tab) { ux_buf_free(&b); return UX_E_NOMEM; }
    {
        size_t i;
        for (i = 0; i < *n; i++) (*tab)[i] = rd32((const uint8_t *)b.p + 4 * i);
    }
    ux_buf_free(&b);
    return 0;
}

int ux_cfb_open(ux_cfb *c, const uint8_t *d, size_t len, ux_err *err)
{
    static const uint8_t magic[8] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
    uint32_t n_fat_sect, dir_start, minifat_start, difat_start, n_difat;
    uint32_t *fatsect = NULL;
    size_t n_fs = 0, cap_fs, ssz, per, i, k;
    ux_buf db;
    int rc;
    memset(c, 0, sizeof *c);
    ux_buf_init(&c->mini);
    if (len < 512 || memcmp(d, magic, 8) != 0) return ux_fail(err, UX_E_FMT, 0, "cfb: not a compound file");
    c->data = d;
    c->len = len;
    c->shift = rd16(d + 0x1E);
    c->mini_shift = rd16(d + 0x20);
    if (c->shift != 9 && c->shift != 12) return ux_fail(err, UX_E_FMT, 0x1E, "cfb: bad sector size");
    if (c->mini_shift != 6) c->mini_shift = 6;
    ssz = (size_t)1 << c->shift;
    n_fat_sect = rd32(d + 0x2C);
    dir_start = rd32(d + 0x30);
    c->mini_cutoff = rd32(d + 0x38);
    if (c->mini_cutoff != 4096) c->mini_cutoff = 4096;
    minifat_start = rd32(d + 0x3C);
    difat_start = rd32(d + 0x44);
    n_difat = rd32(d + 0x48);
    /* FAT sector list: 109 in the header, then the DIFAT chain */
    cap_fs = len / ssz + 110;
    if (n_fat_sect < cap_fs) cap_fs = (size_t)n_fat_sect + 1;
    fatsect = (uint32_t *)malloc(cap_fs * sizeof(uint32_t));
    if (!fatsect) return ux_fail(err, UX_E_NOMEM, (size_t)-1, "cfb: out of memory");
    for (i = 0; i < 109 && n_fs < cap_fs && n_fs < n_fat_sect; i++) {
        uint32_t s = rd32(d + 0x4C + 4 * i);
        if (s < MAXREGSECT) fatsect[n_fs++] = s;
    }
    per = ssz / 4 - 1;
    {
        uint32_t s = difat_start;
        size_t steps = 0;
        while (s < MAXREGSECT && n_fs < cap_fs && n_fs < n_fat_sect && steps++ < (size_t)n_difat + 1 && steps < len / ssz + 2) {
            const uint8_t *p = sector(c, s);
            if (!p || sector_avail(c, s) < ssz) break;
            for (k = 0; k < per && n_fs < cap_fs && n_fs < n_fat_sect; k++) {
                uint32_t v = rd32(p + 4 * k);
                if (v < MAXREGSECT) fatsect[n_fs++] = v;
            }
            s = rd32(p + 4 * per);
        }
    }
    c->fat = (uint32_t *)malloc((n_fs * (ssz / 4) + 1) * sizeof(uint32_t));
    if (!c->fat) { free(fatsect); return ux_fail(err, UX_E_NOMEM, (size_t)-1, "cfb: out of memory"); }
    for (i = 0; i < n_fs; i++) {
        const uint8_t *p = sector(c, fatsect[i]);
        size_t av = p ? sector_avail(c, fatsect[i]) : 0;
        for (k = 0; k < ssz / 4; k++) c->fat[c->n_fat++] = 4 * k + 4 <= av ? rd32(p + 4 * k) : FREESECT;
    }
    free(fatsect);
    if (!c->n_fat) { ux_cfb_close(c); return ux_fail(err, UX_E_FMT, 0x2C, "cfb: no allocation table"); }
    /* directory */
    ux_buf_init(&db);
    rc = read_chain(c, dir_start, (uint64_t)len, &db, 0);
    if (rc || db.n < 128) {
        ux_buf_free(&db);
        ux_cfb_close(c);
        return ux_fail(err, rc ? rc : UX_E_FMT, 0x30, "cfb: unreadable directory");
    }
    c->n_dir = db.n / 128;
    c->dir = (ux_cfb_entry *)calloc(c->n_dir, sizeof(ux_cfb_entry));
    if (!c->dir) { ux_buf_free(&db); ux_cfb_close(c); return ux_fail(err, UX_E_NOMEM, (size_t)-1, "cfb: out of memory"); }
    for (i = 0; i < c->n_dir; i++) {
        const uint8_t *e = (const uint8_t *)db.p + 128 * i;
        ux_cfb_entry *de = &c->dir[i];
        unsigned nl = rd16(e + 0x40);
        ux_buf nb;
        if (nl > 64) nl = 64;
        if (nl >= 2) nl -= 2; /* terminating NUL */
        ux_buf_init(&nb);
        ux_utf16_to_utf8(&nb, e, nl & ~1u, 0);
        if (nb.n >= sizeof de->name) nb.n = sizeof de->name - 1;
        if (nb.n) memcpy(de->name, nb.p, nb.n);
        de->name[nb.n] = '\0';
        ux_buf_free(&nb);
        de->type = e[0x42];
        de->left = rd32(e + 0x44);
        de->right = rd32(e + 0x48);
        de->child = rd32(e + 0x4C);
        de->start = rd32(e + 0x74);
        de->size = (uint64_t)rd32(e + 0x78) | (c->shift == 12 ? (uint64_t)rd32(e + 0x7C) << 32 : 0);
    }
    ux_buf_free(&db);
    if (c->dir[0].type != 5) { ux_cfb_close(c); return ux_fail(err, UX_E_FMT, 0x30, "cfb: no root entry"); }
    /* mini stream and its allocation table */
    if (minifat_start < MAXREGSECT) {
        if ((rc = load_u32_chain(c, minifat_start, &c->minifat, &c->n_minifat)) != 0) {
            ux_cfb_close(c);
            return ux_fail(err, rc, (size_t)-1, "cfb: unreadable mini FAT");
        }
        if ((rc = read_chain(c, c->dir[0].start, c->dir[0].size, &c->mini, 0)) != 0) {
            ux_cfb_close(c);
            return ux_fail(err, rc, (size_t)-1, "cfb: unreadable mini stream");
        }
    }
    return 0;
}

void ux_cfb_close(ux_cfb *c)
{
    free(c->fat);
    free(c->minifat);
    free(c->dir);
    ux_buf_free(&c->mini);
    c->fat = c->minifat = NULL;
    c->dir = NULL;
    c->n_fat = c->n_minifat = c->n_dir = 0;
}

size_t ux_cfb_children(const ux_cfb *c, uint32_t parent, uint32_t *out, size_t cap)
{
    uint32_t *stack;
    unsigned char *seen;
    size_t sp = 0, count = 0;
    uint32_t cur;
    if (parent >= c->n_dir) return 0;
    cur = c->dir[parent].child;
    stack = (uint32_t *)malloc((c->n_dir + 1) * sizeof(uint32_t));
    seen = (unsigned char *)calloc(c->n_dir, 1);
    if (!stack || !seen) { free(stack); free(seen); return 0; }
    /* in-order walk of the red-black tree, each node at most once */
    while (sp || (cur < c->n_dir && !seen[cur])) {
        while (cur < c->n_dir && !seen[cur] && sp < c->n_dir) {
            seen[cur] = 1;
            stack[sp++] = cur;
            cur = c->dir[cur].left;
        }
        if (!sp) break;
        cur = stack[--sp];
        if (c->dir[cur].type) {
            if (count < cap) out[count] = cur;
            count++;
        }
        cur = c->dir[cur].right;
    }
    free(stack);
    free(seen);
    return count;
}

static int name_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'a' && x <= 'z') x = (char)(x - 32);
        if (y >= 'a' && y <= 'z') y = (char)(y - 32);
        if (x != y) return 0;
    }
    return *a == *b;
}

uint32_t ux_cfb_find(const ux_cfb *c, uint32_t parent, const char *name)
{
    uint32_t *kids, r = UX_CFB_NONE;
    size_t n, i;
    if (parent >= c->n_dir) return UX_CFB_NONE;
    kids = (uint32_t *)malloc((c->n_dir + 1) * sizeof(uint32_t));
    if (!kids) return UX_CFB_NONE;
    n = ux_cfb_children(c, parent, kids, c->n_dir);
    for (i = 0; i < n && i < c->n_dir; i++)
        if (name_eq(c->dir[kids[i]].name, name)) { r = kids[i]; break; }
    free(kids);
    return r;
}

int ux_cfb_read(const ux_cfb *c, uint32_t idx, ux_buf *out, size_t max)
{
    const ux_cfb_entry *e;
    ux_buf_reset(out);
    if (idx >= c->n_dir) return UX_E_FMT;
    e = &c->dir[idx];
    if (e->type != 2) return UX_E_FMT;
    if (max && e->size > max) return UX_E_CAP;
    if (e->size < c->mini_cutoff && c->minifat) return read_mini(c, e->start, e->size, out);
    return read_chain(c, e->start, e->size, out, max);
}
