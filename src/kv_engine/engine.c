#include <stdio.h>

#include "config/config.h"
#include "kv_engine/engine.h"
#include "kv_engine/kvs_array.h"
#include "kv_engine/kvs_hash.h"
#include "kv_engine/kvs_rbtree.h"
#include "kv_engine/kvs_skiplist.h"

/*
 * All four engines in one process. Each has one static instance, its own memory pool
 * (pools[eng], sized by the config) and a row in engines[];
 * kvs_engine_xxx(eng, ...) dispatches through that row. The small wrappers below bind an
 * instance to the generic signature (calling through a cast function pointer would be UB).
 */

static kvs_array_t    g_array;
static kvs_hash_t     g_hash;
static kvs_rbtree_t   g_rbtree;
static kvs_skiplist_t g_skiplist;

// one pool per engine, all shaped by cfg->pool: created right before the engine, destroyed right
// after it
static mempool_t pools[KVS_ENGINE_END];

#define KVS_HASH_SLOTS 1024

// ---- array ----
static int array_set(const char *k, size_t kl, const char *v, size_t vl) {
    return kvs_array_set(&g_array, k, kl, v, vl);
}
static const char *array_get(const char *k, size_t kl, size_t *vl) {
    return kvs_array_get(&g_array, k, kl, vl);
}
static int array_del(const char *k, size_t kl) { return kvs_array_del(&g_array, k, kl); }
static int array_mod(const char *k, size_t kl, const char *v, size_t vl) {
    return kvs_array_mod(&g_array, k, kl, v, vl);
}
static int array_exist(const char *k, size_t kl) { return kvs_array_exist(&g_array, k, kl); }
static int array_traversal(kvs_traversal_cb cb, void *ctx) {
    return kvs_array_traversal(&g_array, cb, ctx);
}
static int array_create(mempool_t *m) {
    // one slot per two blocks of the array's own pool (each key/value pair takes at least two)
    return kvs_array_create(m, &g_array, (int)(m->block_count / 2));
}
static void array_destroy(void) { kvs_array_destory(&g_array); }

// ---- hash ----
static int hash_set(const char *k, size_t kl, const char *v, size_t vl) {
    return kvs_hash_set(&g_hash, k, kl, v, vl);
}
static const char *hash_get(const char *k, size_t kl, size_t *vl) {
    return kvs_hash_get(&g_hash, k, kl, vl);
}
static int hash_del(const char *k, size_t kl) { return kvs_hash_del(&g_hash, k, kl); }
static int hash_mod(const char *k, size_t kl, const char *v, size_t vl) {
    return kvs_hash_mod(&g_hash, k, kl, v, vl);
}
static int hash_exist(const char *k, size_t kl) { return kvs_hash_exist(&g_hash, k, kl); }
static int hash_traversal(kvs_traversal_cb cb, void *ctx) {
    return kvs_hash_traversal(&g_hash, cb, ctx);
}
static int  hash_create(mempool_t *m) { return kvs_hash_create(m, &g_hash, KVS_HASH_SLOTS); }
static void hash_destroy(void) { kvs_hash_destory(&g_hash); }

// ---- rbtree ----
static int rbtree_set(const char *k, size_t kl, const char *v, size_t vl) {
    return kvs_rbtree_set(&g_rbtree, k, kl, v, vl);
}
static const char *rbtree_get(const char *k, size_t kl, size_t *vl) {
    return kvs_rbtree_get(&g_rbtree, k, kl, vl);
}
static int rbtree_del(const char *k, size_t kl) { return kvs_rbtree_del(&g_rbtree, k, kl); }
static int rbtree_mod(const char *k, size_t kl, const char *v, size_t vl) {
    return kvs_rbtree_mod(&g_rbtree, k, kl, v, vl);
}
static int rbtree_exist(const char *k, size_t kl) { return kvs_rbtree_exist(&g_rbtree, k, kl); }
static int rbtree_traversal(kvs_traversal_cb cb, void *ctx) {
    return kvs_rbtree_traversal(&g_rbtree, cb, ctx);
}
static int  rbtree_create(mempool_t *m) { return kvs_rbtree_create(m, &g_rbtree); }
static void rbtree_destroy(void) { kvs_rbtree_destory(&g_rbtree); }

// ---- skiplist ----
static int skiplist_set(const char *k, size_t kl, const char *v, size_t vl) {
    return kvs_skiplist_set(&g_skiplist, k, kl, v, vl);
}
static const char *skiplist_get(const char *k, size_t kl, size_t *vl) {
    return kvs_skiplist_get(&g_skiplist, k, kl, vl);
}
static int skiplist_del(const char *k, size_t kl) { return kvs_skiplist_del(&g_skiplist, k, kl); }
static int skiplist_mod(const char *k, size_t kl, const char *v, size_t vl) {
    return kvs_skiplist_mod(&g_skiplist, k, kl, v, vl);
}
static int skiplist_exist(const char *k, size_t kl) {
    return kvs_skiplist_exist(&g_skiplist, k, kl);
}
static int skiplist_traversal(kvs_traversal_cb cb, void *ctx) {
    return kvs_skiplist_traversal(&g_skiplist, cb, ctx);
}
static int  skiplist_create(mempool_t *m) { return kvs_skiplist_create(m, &g_skiplist); }
static void skiplist_destroy(void) { kvs_skiplist_destory(&g_skiplist); }

struct kvs_engine_ops {
    const char *name;
    int (*create)(mempool_t *m);
    void (*destroy)(void);
    int (*set)(const char *k, size_t kl, const char *v, size_t vl);
    const char *(*get)(const char *k, size_t kl, size_t *vl);
    int (*del)(const char *k, size_t kl);
    int (*mod)(const char *k, size_t kl, const char *v, size_t vl);
    int (*exist)(const char *k, size_t kl);
    int (*traversal)(kvs_traversal_cb cb, void *ctx);
};

// indexed by KVS_ENGINE_xxx
static const struct kvs_engine_ops engines[KVS_ENGINE_END] = {
    [KVS_ENGINE_ARRAY] = {"array", array_create, array_destroy, array_set, array_get, array_del,
                          array_mod, array_exist, array_traversal},
    [KVS_ENGINE_HASH]  = {"hash", hash_create, hash_destroy, hash_set, hash_get, hash_del, hash_mod,
                          hash_exist, hash_traversal},
    [KVS_ENGINE_RBTREE]   = {"rbtree", rbtree_create, rbtree_destroy, rbtree_set, rbtree_get,
                             rbtree_del, rbtree_mod, rbtree_exist, rbtree_traversal},
    [KVS_ENGINE_SKIPLIST] = {"skiplist", skiplist_create, skiplist_destroy, skiplist_set,
                             skiplist_get, skiplist_del, skiplist_mod, skiplist_exist,
                             skiplist_traversal},
};

static const struct kvs_engine_ops *engine_of(int eng) {
    return (eng >= KVS_ENGINE_START && eng < KVS_ENGINE_END) ? &engines[eng] : NULL;
}

// engine first (it frees its strings into the pool), then its pool
static void engine_teardown(int eng) {
    engines[eng].destroy();
    memp_destroy(&pools[eng]);
}

int kvs_engine_init(const struct kvs_config *cfg) {
    if (cfg == NULL)
        return -1;

    for (int i = KVS_ENGINE_START; i < KVS_ENGINE_END; i++) {
        const struct kvs_pool_config *pc = &cfg->pool; // same size for every engine

        int ret = memp_create(&pools[i], pc->mempool_size, pc->mempool_block_size);
        if (ret != 0) {
            fprintf(stderr, "cannot create the %s memory pool (%zu bytes, %zu-byte blocks): %d\n",
                    engines[i].name, pc->mempool_size, pc->mempool_block_size, ret);
        } else if (engines[i].create(&pools[i]) != 0) {
            fprintf(stderr, "cannot create engine %s\n", engines[i].name);
            memp_destroy(&pools[i]);
            ret = -1;
        }

        if (ret != 0) {
            while (--i >= KVS_ENGINE_START)
                engine_teardown(i);
            return -1;
        }
    }
    return 0;
}

void kvs_engine_destroy(void) {
    for (int i = KVS_ENGINE_START; i < KVS_ENGINE_END; i++)
        engine_teardown(i);
}

int kvs_engine_set(int eng, const char *key, size_t klen, const char *value, size_t vlen) {
    const struct kvs_engine_ops *e = engine_of(eng);
    return e ? e->set(key, klen, value, vlen) : -1;
}

const char *kvs_engine_get(int eng, const char *key, size_t klen, size_t *vlen) {
    const struct kvs_engine_ops *e = engine_of(eng);
    return e ? e->get(key, klen, vlen) : NULL;
}

int kvs_engine_del(int eng, const char *key, size_t klen) {
    const struct kvs_engine_ops *e = engine_of(eng);
    return e ? e->del(key, klen) : -1;
}

int kvs_engine_mod(int eng, const char *key, size_t klen, const char *value, size_t vlen) {
    const struct kvs_engine_ops *e = engine_of(eng);
    return e ? e->mod(key, klen, value, vlen) : -1;
}

int kvs_engine_exist(int eng, const char *key, size_t klen) {
    const struct kvs_engine_ops *e = engine_of(eng);
    return e ? e->exist(key, klen) : -1;
}

int kvs_engine_traversal(int eng, kvs_traversal_cb cb, void *ctx) {
    const struct kvs_engine_ops *e = engine_of(eng);
    return e ? e->traversal(cb, ctx) : -1;
}

const char *kvs_engine_name(int eng) {
    const struct kvs_engine_ops *e = engine_of(eng);
    return e ? e->name : NULL;
}
