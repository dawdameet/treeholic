#ifndef TREEHOLIC_ARENA_H
#define TREEHOLIC_ARENA_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct ArenaBlock {
    struct ArenaBlock *next;
    size_t cap;
    size_t used;
    uint8_t data[];
} ArenaBlock;

typedef struct {
    ArenaBlock *head;
    ArenaBlock *current;
    size_t default_block_size;
} Arena;

static inline void arena_init(Arena *a, size_t block_size) {
    a->head = NULL;
    a->current = NULL;
    a->default_block_size = block_size ? block_size : (64u * 1024u);
}

static inline void arena_reset(Arena *a) {
    for (ArenaBlock *b = a->head; b; b = b->next) {
        b->used = 0;
    }
    a->current = a->head;
}

static inline void arena_free(Arena *a) {
    ArenaBlock *b = a->head;
    while (b) {
        ArenaBlock *next = b->next;
        free(b);
        b = next;
    }
    a->head = NULL;
    a->current = NULL;
}

static inline void *arena_alloc_aligned(Arena *a, size_t size, size_t align) {
    if (align < sizeof(void *)) align = sizeof(void *);
    if (size == 0) size = 1;

    if (a->current) {
        uintptr_t base = (uintptr_t)(a->current->data + a->current->used);
        size_t pad = (align - (base % align)) % align;
        if (a->current->used + pad + size <= a->current->cap) {
            void *ptr = a->current->data + a->current->used + pad;
            a->current->used += pad + size;
            return ptr;
        }
        /* Try next pre-allocated block after reset */
        for (ArenaBlock *b = a->current->next; b; b = b->next) {
            uintptr_t bbase = (uintptr_t)(b->data + b->used);
            size_t bpad = (align - (bbase % align)) % align;
            if (b->used + bpad + size <= b->cap) {
                a->current = b;
                void *ptr = b->data + b->used + bpad;
                b->used += bpad + size;
                return ptr;
            }
        }
    }

    size_t cap = a->default_block_size;
    if (size + align > cap) cap = size + align;
    ArenaBlock *nb = (ArenaBlock *)malloc(sizeof(ArenaBlock) + cap);
    if (!nb) return NULL;
    nb->next = NULL;
    nb->cap = cap;
    nb->used = 0;

    if (!a->head) {
        a->head = nb;
    } else {
        ArenaBlock *tail = a->head;
        while (tail->next) tail = tail->next;
        tail->next = nb;
    }
    a->current = nb;

    uintptr_t base = (uintptr_t)nb->data;
    size_t pad = (align - (base % align)) % align;
    void *ptr = nb->data + pad;
    nb->used = pad + size;
    return ptr;
}

static inline void *arena_alloc(Arena *a, size_t size) {
    return arena_alloc_aligned(a, size, 8);
}

static inline void *arena_calloc(Arena *a, size_t count, size_t size) {
    size_t total = count * size;
    void *p = arena_alloc_aligned(a, total, 8);
    if (p) memset(p, 0, total);
    return p;
}

static inline char *arena_strndup(Arena *a, const char *s, size_t n) {
    char *p = (char *)arena_alloc_aligned(a, n + 1, 1);
    if (!p) return NULL;
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

#endif
