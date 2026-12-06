#include "extract/doc.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void ux_doc_init(ux_doc *d, size_t arena_limit)
{
    memset(d, 0, sizeof *d);
    ux_arena_init(&d->arena, arena_limit);
}

void ux_doc_free(ux_doc *d)
{
    ux_arena_free(&d->arena);
    memset(d, 0, sizeof *d);
}

ux_block *ux_doc_new_block(ux_doc *d, ux_kind kind)
{
    ux_block *b = (ux_block *)ux_arena_alloc(&d->arena, sizeof *b);
    if (!b) return NULL;
    b->kind = kind;
    b->text.p = "";
    b->lang.p = "";
    b->prov.char_start = UX_NOPOS;
    b->prov.char_len = 0;
    return b;
}

void ux_doc_push(ux_doc *d, ux_block *b)
{
    b->next = NULL;
    if (d->tail) d->tail->next = b;
    else d->head = b;
    d->tail = b;
    d->n_blocks++;
}

ux_str ux_doc_str(ux_doc *d, const char *s, size_t n)
{
    ux_str r;
    r.p = ux_arena_strndup(&d->arena, s, n);
    r.n = r.p ? n : 0;
    if (!r.p) r.p = "";
    return r;
}

ux_block *ux_doc_add_text(ux_doc *d, ux_kind kind, int level, const char *text, size_t n)
{
    ux_block *b = ux_doc_new_block(d, kind);
    if (!b) return NULL;
    b->level = level;
    b->text.p = ux_arena_strndup(&d->arena, text, n);
    if (!b->text.p) return NULL;
    b->text.n = n;
    ux_doc_push(d, b);
    return b;
}

int ux_doc_table_alloc(ux_block *b, ux_doc *d, size_t rows, size_t cols)
{
    size_t i, cells;
    if (cols && rows > ((size_t)-1) / cols / sizeof(ux_str)) return 0;
    cells = rows * cols;
    b->cells = (ux_str *)ux_arena_alloc(&d->arena, (cells ? cells : 1) * sizeof(ux_str));
    if (!b->cells) return 0;
    for (i = 0; i < cells; i++) b->cells[i].p = "";
    b->rows = rows;
    b->cols = cols;
    return 1;
}

int ux_doc_table_rich(ux_block *b, ux_doc *d)
{
    size_t i, cells = b->rows * b->cols;
    if (b->rich) return 1;
    b->rich = (ux_block **)ux_arena_alloc(&d->arena, (cells ? cells : 1) * sizeof(ux_block *));
    if (!b->rich) return 0;
    for (i = 0; i < cells; i++) b->rich[i] = NULL;
    return 1;
}

ux_block *ux_doc_cut(ux_doc *d, ux_block *mark)
{
    ux_block *first = mark ? mark->next : d->head, *b;
    if (!first) return NULL;
    for (b = first; b; b = b->next) d->n_blocks--;
    if (mark) mark->next = NULL;
    else d->head = NULL;
    d->tail = mark;
    return first;
}

unsigned ux_doc_new_list(ux_doc *d) { return ++d->next_list_id; }

void ux_doc_warn(ux_doc *d, ux_code code, size_t page, const char *fmt, ...)
{
    va_list ap;
    ux_warning *w;
    if (d->n_warnings == d->cap_warnings) {
        size_t cap = d->cap_warnings ? d->cap_warnings * 2 : 8;
        ux_warning *nw;
        if (d->cap_warnings >= 1024) return; /* cap the warning list */
        nw = (ux_warning *)ux_arena_realloc(&d->arena, d->warnings,
                                            d->cap_warnings * sizeof *nw, cap * sizeof *nw);
        if (!nw) return;
        d->warnings = nw;
        d->cap_warnings = cap;
    }
    w = &d->warnings[d->n_warnings++];
    w->code = code;
    w->page = page;
    va_start(ap, fmt);
    vsnprintf(w->detail, sizeof w->detail, fmt, ap);
    va_end(ap);
}
