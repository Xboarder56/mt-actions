/* Counting allocator for stream_test.c: the library, cJSON and the test are built with malloc,
 * calloc, realloc, free and strdup renamed to these. */
#include <stddef.h>
void* st_malloc(size_t size);
void* st_calloc(size_t count, size_t size);
void* st_realloc(void* block, size_t size);
void st_free(void* block);
char* st_strdup(const char* text);
