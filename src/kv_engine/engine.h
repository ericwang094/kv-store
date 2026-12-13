#ifndef __KVS_ENGINE_H__
#define __KVS_ENGINE_H__

/*
 * Storage engine interface, implemented in kv_engine/engine.c on top of the data
 * structures kvs_array / kvs_hash / kvs_rbtree / kvs_skiplist (kv_engine/kvs_xxx.h).
 * Callers only see engine ids, never the structures.
 */
#include "kv_engine/kvs_types.h" // kvs_traversal_cb

// all four engines live in one process, each with its own key space and memory pool.
// eng picks one; clients pick it with the command prefix (A / H / RB / S).
enum {
    KVS_ENGINE_START = 0,

    KVS_ENGINE_ARRAY = KVS_ENGINE_START,
    KVS_ENGINE_HASH,
    KVS_ENGINE_RBTREE,
    KVS_ENGINE_SKIPLIST,

    KVS_ENGINE_END,
};

struct kvs_config; // config/config.h

// create all four engines, each with its own memory pool shaped by cfg->pool.
// 0 ok, -1 on error (nothing left created)
int         kvs_engine_init(const struct kvs_config *cfg);
void        kvs_engine_destroy(void); // every engine, then its pool
int         kvs_engine_set(int eng, const char *key, size_t klen, const char *value, size_t vlen);
const char *kvs_engine_get(int eng, const char *key, size_t klen, size_t *vlen);
int         kvs_engine_del(int eng, const char *key, size_t klen);
int         kvs_engine_mod(int eng, const char *key, size_t klen, const char *value, size_t vlen);
int         kvs_engine_exist(int eng, const char *key, size_t klen);
int         kvs_engine_traversal(int eng, kvs_traversal_cb cb, void *ctx);
const char *kvs_engine_name(int eng); // "array" / "hash" / "rbtree" / "skiplist", NULL if bad eng

#endif
