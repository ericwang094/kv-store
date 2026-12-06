#ifndef __KVS_ARRAY_H__
#define __KVS_ARRAY_H__

// fixed-size array of key/value slots; linear search
#include "mem_pool/mem_pool.h"
#include "kv_engine/kvs_types.h"

typedef struct kvs_array_item_s {
    char *key;
    char *value;
} kvs_array_item_t;

typedef struct kvs_array_s {
    kvs_array_item_t *table;
    int               kvs_array_size; // number of slots
    mempool_t        *pool;           // pool for key/value strings
    int               total;          // high-water mark: every slot at or after it is empty
    int               count;          // number of keys stored
} kvs_array_t;

/**
 * mempool_t *m mempool
 * kvs_array_t kvs_array_t *inst kvs array instance
 * int kvs_array_size total number of elements
 */
int  kvs_array_create(mempool_t *m, kvs_array_t *inst, int kvs_array_size);
void kvs_array_destory(kvs_array_t *inst);

int   kvs_array_set(kvs_array_t *inst, char *key, char *value);
char *kvs_array_get(kvs_array_t *inst, char *key);
int   kvs_array_del(kvs_array_t *inst, char *key);
int   kvs_array_mod(kvs_array_t *inst, char *key, char *value);
int   kvs_array_exist(kvs_array_t *inst, char *key);
int   kvs_array_count(kvs_array_t *inst);
int   kvs_array_traversal(kvs_array_t *inst, kvs_traversal_cb cb, void *ctx);

#endif
