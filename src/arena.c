#include "lolli.h"
#include <stdlib.h>
#include <string.h>

Arena *arena_new(void) { return calloc(1, sizeof(Arena)); }

void *arena_alloc(Arena *a, size_t n) {
    n = (n + 15u) & ~(size_t)15u;
    if (n == 0) n = 16;
    if (!a->head || a->head->used + n > a->head->cap) {
        size_t cap = 1 << 16;
        if (cap < n) cap = n;
        ArenaChunk *c = malloc(sizeof(ArenaChunk) + cap);
        if (!c) { fprintf(stderr, "lolli: OOM\n"); exit(1); }
        c->next = a->head; c->used = 0; c->cap = cap;
        a->head = c;
    }
    void *p = a->head->data + a->head->used;
    a->head->used += n;
    return p;
}

char *arena_strndup(Arena *a, const char *s, size_t n) {
    char *p = arena_alloc(a, n + 1);
    memcpy(p, s, n); p[n] = 0;
    return p;
}
char *arena_strdup(Arena *a, const char *s) { return arena_strndup(a, s, strlen(s)); }