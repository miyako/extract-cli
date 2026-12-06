/* arena.h - bump allocator; one arena per document */
#ifndef EXTRACT_ARENA_H
#define EXTRACT_ARENA_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ux_arena_chunk ux_arena_chunk;

typedef struct {
    ux_arena_chunk *head;
    size_t          total; /* bytes handed out */
    size_t          limit; /* 0 = unlimited; allocation fails past it */
} ux_arena;

void  ux_arena_init(ux_arena *a, size_t limit);
void *ux_arena_alloc(ux_arena *a, size_t n);          /* zeroed, 16-aligned */
void *ux_arena_realloc(ux_arena *a, void *p, size_t old_n, size_t new_n);
char *ux_arena_strndup(ux_arena *a, const char *s, size_t n); /* NUL-terminated */
void  ux_arena_free(ux_arena *a);

#ifdef __cplusplus
}
#endif
#endif
