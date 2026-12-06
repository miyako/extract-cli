#include "extract/arena.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct ux_arena_chunk {
    struct ux_arena_chunk *next;
    size_t used, cap;
    /* data follows, 16-byte aligned */
};

#define UX_ALIGN 16u
#define UX_HDR (((sizeof(ux_arena_chunk)) + UX_ALIGN - 1) & ~(size_t)(UX_ALIGN - 1))
#define UX_CHUNK_MIN ((size_t)64 * 1024)

void ux_arena_init(ux_arena *a, size_t limit)
{
    a->head = NULL;
    a->total = 0;
    a->limit = limit;
}

void *ux_arena_alloc(ux_arena *a, size_t n)
{
    ux_arena_chunk *c = a->head;
    size_t need;
    unsigned char *p;

    if (n == 0) n = 1;
    if (n > SIZE_MAX - UX_ALIGN - UX_HDR) return NULL;
    need = (n + UX_ALIGN - 1) & ~(size_t)(UX_ALIGN - 1);
    if (a->limit && (need > a->limit || a->total > a->limit - need)) return NULL;

    if (!c || c->cap - c->used < need) {
        size_t cap = need > UX_CHUNK_MIN ? need : UX_CHUNK_MIN;
        c = (ux_arena_chunk *)malloc(UX_HDR + cap);
        if (!c) return NULL;
        c->used = 0;
        c->cap = cap;
        c->next = a->head;
        a->head = c;
    }
    p = (unsigned char *)c + UX_HDR + c->used;
    c->used += need;
    a->total += need;
    memset(p, 0, n);
    return p;
}

void *ux_arena_realloc(ux_arena *a, void *p, size_t old_n, size_t new_n)
{
    void *q;
    if (new_n <= old_n && p) return p;
    q = ux_arena_alloc(a, new_n);
    if (q && p && old_n) memcpy(q, p, old_n);
    return q;
}

char *ux_arena_strndup(ux_arena *a, const char *s, size_t n)
{
    char *d;
    if (n == SIZE_MAX) return NULL;
    d = (char *)ux_arena_alloc(a, n + 1);
    if (!d) return NULL;
    if (n) memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

void ux_arena_free(ux_arena *a)
{
    ux_arena_chunk *c = a->head;
    while (c) {
        ux_arena_chunk *next = c->next;
        free(c);
        c = next;
    }
    a->head = NULL;
    a->total = 0;
}
