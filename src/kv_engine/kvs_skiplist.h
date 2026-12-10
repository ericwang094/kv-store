#ifndef __KVS_SKIPLIST_H__
#define __KVS_SKIPLIST_H__

// skiplist ordered by key
#include "mem_pool/mem_pool.h"
#include "kv_engine/kvs_types.h"

#define KVS_SKIPLIST_MAX_LEVEL 16

typedef struct skiplist_node_s {
    char                   *key;
    size_t                  klen;
    char                   *value;
    size_t                  vlen;
    int                     level;     // number of forward pointers
    struct skiplist_node_s *forward[]; // forward[i]: next node on level i
} skiplist_node_t;

typedef struct kvs_skiplist_s {
    skiplist_node_t *header; // dummy head with KVS_SKIPLIST_MAX_LEVEL levels
    mempool_t       *pool;   // pool for nodes and key/value strings
    int              level;  // current highest level in use (>= 1)
    int              count;  // number of keys stored
} kvs_skiplist_t;

/**
 * mempool_t *m          pool used for every node and key/value string of this list
 * kvs_skiplist_t *inst  skiplist instance
 */
int   kvs_skiplist_create(mempool_t *m, kvs_skiplist_t *inst);
void  kvs_skiplist_destory(kvs_skiplist_t *inst);
// keys and values are binary safe: (pointer, length), see kv_engine/kvs_types.h
int         kvs_skiplist_set(kvs_skiplist_t *inst, const char *key, size_t klen, const char *value, size_t vlen);
const char *kvs_skiplist_get(kvs_skiplist_t *inst, const char *key, size_t klen, size_t *vlen);
int         kvs_skiplist_del(kvs_skiplist_t *inst, const char *key, size_t klen);
int         kvs_skiplist_mod(kvs_skiplist_t *inst, const char *key, size_t klen, const char *value, size_t vlen);
int         kvs_skiplist_exist(kvs_skiplist_t *inst, const char *key, size_t klen);
int   kvs_skiplist_count(kvs_skiplist_t *inst);
int   kvs_skiplist_traversal(kvs_skiplist_t *inst, kvs_traversal_cb cb, void *ctx);

#endif
