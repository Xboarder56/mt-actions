#include "mt_actions_internal.h"
#include <stdlib.h>
#include <string.h>

void mta_string_pool_init(mta_string_pool_t* pool) {
    if (pool == NULL) return;
    pool->strings = NULL;
    pool->count = 0;
    pool->capacity = 0;
    pool->fixed = 0;
    pool->arena = NULL;
    pool->failed = false;
}

void mta_string_pool_free(mta_string_pool_t* pool) {
    if (pool == NULL) return;

    if (pool->strings != NULL) {
        // The first `fixed` texts belong to the load arena.
        for (uint16_t i = pool->fixed; i < pool->count; i++) {
            free(pool->strings[i]);
        }

        free(pool->strings);
    }

    pool->strings = NULL;
    pool->count = 0;
    pool->capacity = 0;
    pool->fixed = 0;
    pool->arena = NULL;
    pool->failed = false;
}

void mta_string_pool_truncate(mta_string_pool_t* pool, uint16_t count) {
    if (pool == NULL || count >= pool->count) return;

    for (uint16_t i = count; i < pool->count; i++) {
        if (i >= pool->fixed) free(pool->strings[i]);
        pool->strings[i] = NULL;
    }

    pool->count = count;
    if (pool->fixed > count) pool->fixed = count;
}

const char* mta_string_get(mta_string_pool_t* pool, uint16_t id) {
    if (pool == NULL || id >= pool->count) return NULL;
    return pool->strings[id];
}

uint16_t mta_string_intern(mta_string_pool_t* pool, const char* str) {
    if (pool == NULL || str == NULL) return 0;

    for (uint16_t i = 0; i < pool->count; i++) {
        if (pool->strings[i] != NULL && !strcmp(pool->strings[i], str)) return i;
    }

    if (pool->count == pool->capacity) {
        uint16_t capacity = pool->count + 8;
        char** strings = realloc(pool->strings, capacity * sizeof(char*));
        if (strings == NULL) {
            pool->failed = true;
            return pool->count;
        }

        pool->strings = strings;
        pool->capacity = capacity;
    }

    // From the load arena while the plugin loads, as long as every string before is from it.
    bool fixed = pool->arena != NULL && pool->fixed == pool->count;
    size_t size = strlen(str) + 1;
    char* copy = fixed ? mta_arena_alloc(pool->arena, size, 1) : malloc(size);
    if (copy == NULL) {
        pool->failed = true;
        return pool->count;
    }

    memcpy(copy, str, size);

    uint16_t id = pool->count;
    pool->strings[id] = copy;
    pool->count++;
    if (fixed) pool->fixed = pool->count;
    return id;
}
