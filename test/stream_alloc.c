/* See stream_alloc.h. Built without the renames, so these reach the C library. */
#include "stream_alloc.h"
#include <stdlib.h>
#include <string.h>

long st_live = 0;     // blocks allocated and not freed
long st_calls = 0;    // allocations asked for
long st_fail_in = -1; // fail the allocation this many calls from now (0: the next); -1: never

static int fails(void) {
    st_calls++;
    if (st_fail_in == 0) {
        st_fail_in = -1;
        return 1;
    }
    if (st_fail_in > 0) st_fail_in--;
    return 0;
}

void* st_malloc(size_t size) {
    if (fails()) return NULL;
    void* block = malloc(size);
    if (block != NULL) st_live++;
    return block;
}

void* st_calloc(size_t count, size_t size) {
    if (fails()) return NULL;
    void* block = calloc(count, size);
    if (block != NULL) st_live++;
    return block;
}

void* st_realloc(void* block, size_t size) {
    if (fails()) return NULL;
    void* moved = realloc(block, size);
    if (moved != NULL && block == NULL) st_live++;
    return moved;
}

void st_free(void* block) {
    if (block != NULL) st_live--;
    free(block);
}

char* st_strdup(const char* text) {
    size_t size = strlen(text) + 1;
    char* copy = st_malloc(size);
    if (copy != NULL) memcpy(copy, text, size);
    return copy;
}
