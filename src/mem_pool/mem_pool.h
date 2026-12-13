#ifndef __MEM_POOL_H__
#define __MEM_POOL_H__

#include <stdlib.h>

typedef struct mempool_s {
    size_t mempool_size;    // total size of the pool (bytes)
    size_t block_size;  // size of each block
    size_t block_count; // number of blocks
    size_t free_count;  // number of blocks still available
    char *free_ptr;     // the next free slot
    char *mem;
} mempool_t;

int memp_create(mempool_t *m, size_t request_size, size_t block_size);
void memp_destroy(mempool_t *m);
int *memp_alloc(mempool_t *m, size_t size);
int memp_free(mempool_t *m, void *ptr);

// what the data structures call: the pool first; a request bigger than a block, or a full
// pool, falls back to malloc. kvs_free gives either kind back to where it came from.
void *kvs_malloc(mempool_t *m, size_t size);
void  kvs_free(mempool_t *m, void *ptr);

// copy len bytes (any bytes, '\0' included) with kvs_malloc, plus a '\0' after them so the
// copy is easy to print while debugging. NULL if out of memory.
char *kvs_memdup(mempool_t *m, const char *data, size_t len);

#endif
