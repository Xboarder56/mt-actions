/**
 * Load arena: see mta_arena_t in mt_actions_internal.h.
 */
#include "mt_actions_internal.h"
#include <stdlib.h>
#include <string.h>

void* mta_arena_alloc(mta_arena_t* arena, size_t size, size_t align) {
    if (arena == NULL || size == 0) return NULL;

    if (size > MTA_ARENA_CHUNK_SIZE) {
        // A chunk of its own, put behind the chunk in use, which stays in use.
        mta_arena_chunk_t* own = malloc(sizeof(mta_arena_chunk_t) + size);
        if (own == NULL) return NULL;

        own->size = 0;
        own->used = 0;

        if (arena->chunks != NULL) {
            own->next = arena->chunks->next;
            arena->chunks->next = own;
        } else {
            own->next = NULL;
            arena->chunks = own;
        }

        memset(own + 1, 0, size);
        return own + 1;
    }

    mta_arena_chunk_t* chunk = arena->chunks;
    size_t offset = 0;

    if (chunk != NULL) {
        offset = ((size_t)chunk->used + (align - 1)) & ~(align - 1);
        if (offset + size > chunk->size) chunk = NULL;
    }

    if (chunk == NULL) {
        chunk = malloc(sizeof(mta_arena_chunk_t) + MTA_ARENA_CHUNK_SIZE);
        if (chunk == NULL) return NULL;

        chunk->size = MTA_ARENA_CHUNK_SIZE;
        chunk->used = 0;
        chunk->next = arena->chunks;
        arena->chunks = chunk;
        offset = 0;
    }

    void* memory = (char*)(chunk + 1) + offset;
    chunk->used = (uint16_t)(offset + size);
    memset(memory, 0, size);
    return memory;
}

void mta_arena_free(mta_arena_t* arena) {
    if (arena == NULL) return;

    mta_arena_chunk_t* chunk = arena->chunks;

    while (chunk != NULL) {
        mta_arena_chunk_t* next = chunk->next;
        free(chunk);
        chunk = next;
    }

    arena->chunks = NULL;
}
