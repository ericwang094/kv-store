#ifndef __KVS_RBTREE_H__
#define __KVS_RBTREE_H__

// red-black tree ordered by key
#include "mem_pool/mem_pool.h"
#include "kv_engine/kvs_types.h"

#define RED 1
#define BLACK 2

#define ENABLE_KEY_CHAR 1

#if ENABLE_KEY_CHAR
typedef char *KEY_TYPE;
#else
typedef int KEY_TYPE; // key
#endif

typedef struct _rbtree_node {
    unsigned char        color;
    struct _rbtree_node *right;
    struct _rbtree_node *left;
    struct _rbtree_node *parent;
    KEY_TYPE             key;
    size_t               klen;
    char                *value;
    size_t               vlen;
} rbtree_node;

typedef struct _rbtree {
    rbtree_node *root;
    rbtree_node *nil;   // sentinel: every leaf and root->parent point here
    mempool_t   *pool;  // pool for nodes and key/value strings
    int          count; // number of keys stored
} rbtree;

typedef struct _rbtree kvs_rbtree_t;

/**
 * mempool_t *m        pool used for every node and key/value string of this tree
 * kvs_rbtree_t *inst  rbtree instance
 */
int   kvs_rbtree_create(mempool_t *m, kvs_rbtree_t *inst);
void  kvs_rbtree_destory(kvs_rbtree_t *inst);
// keys and values are binary safe: (pointer, length), see kv_engine/kvs_types.h
int         kvs_rbtree_set(kvs_rbtree_t *inst, const char *key, size_t klen, const char *value, size_t vlen);
const char *kvs_rbtree_get(kvs_rbtree_t *inst, const char *key, size_t klen, size_t *vlen);
int         kvs_rbtree_del(kvs_rbtree_t *inst, const char *key, size_t klen);
int         kvs_rbtree_mod(kvs_rbtree_t *inst, const char *key, size_t klen, const char *value, size_t vlen);
int         kvs_rbtree_exist(kvs_rbtree_t *inst, const char *key, size_t klen);
int   kvs_rbtree_count(kvs_rbtree_t *inst);
int   kvs_rbtree_traversal(kvs_rbtree_t *inst, kvs_traversal_cb cb, void *ctx);

#endif
