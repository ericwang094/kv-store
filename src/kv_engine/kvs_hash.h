#ifndef __KVS_HASH_H__
#define __KVS_HASH_H__

// hash table with separate chaining
#include "mem_pool/mem_pool.h"
#include "kv_engine/kvs_types.h"

typedef struct hashnode_s {
    char              *key;
    size_t             klen;
    char              *value;
    size_t             vlen;
    struct hashnode_s *next;

} hashnode_t;

typedef struct hashtable_s {

    hashnode_t **nodes;
    mempool_t   *pool;      // pool for nodes and key/value strings

    int max_slots;          // number of buckets (length of the nodes array)
    int count;              // number of keys stored

} kvs_hash_t;

/**
 * mempool_t *m     pool used for every node and key/value string of this table
 * kvs_hash_t *hash hash table instance
 * int max_slots    number of buckets
 */
int   kvs_hash_create(mempool_t *m, kvs_hash_t *hash, int max_slots);
void  kvs_hash_destory(kvs_hash_t *hash);
// keys and values are binary safe: (pointer, length), see kv_engine/kvs_types.h
int         kvs_hash_set(kvs_hash_t *hash, const char *key, size_t klen, const char *value, size_t vlen);
const char *kvs_hash_get(kvs_hash_t *hash, const char *key, size_t klen, size_t *vlen);
int         kvs_hash_mod(kvs_hash_t *hash, const char *key, size_t klen, const char *value, size_t vlen);
int         kvs_hash_del(kvs_hash_t *hash, const char *key, size_t klen);
int         kvs_hash_exist(kvs_hash_t *hash, const char *key, size_t klen);
int   kvs_hash_count(kvs_hash_t *hash);
int   kvs_hash_traversal(kvs_hash_t *hash, kvs_traversal_cb cb, void *ctx);

#endif
