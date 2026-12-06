#ifndef __KVS_CONFIG_H__
#define __KVS_CONFIG_H__

#include <stddef.h>

#include "kv_engine/engine.h" // KVS_ENGINE_END

/*
 * Server configuration, read once at startup from a small text file:
 *
 *   # comment
 *   mempool-size              10m    # every engine's pool
 *   mempool-block-size        128
 *   hash.mempool-size         64m    # only the hash engine's pool
 *
 * One "name value" per line. Sizes are bytes, with an optional k / m / g suffix.
 * Each engine (array, hash, rbtree, skiplist) has its own memory pool. A setting without
 * a prefix is the default for every engine; "<engine>.<setting>" overrides it for one
 * engine, wherever it appears in the file.
 */

#define KVS_CONFIG_PATH                  "kvstore.conf" // read from the working directory if present

#define KVS_DEFAULT_MEMPOOL_SIZE         (10u << 20) // 10 MB per engine
#define KVS_DEFAULT_MEMPOOL_BLOCK_SIZE   128

struct kvs_pool_config {
    size_t mempool_size;       // total bytes of the memory pool
    size_t mempool_block_size; // bytes of one pool block; larger allocations fall back to malloc
};

struct kvs_config {
    struct kvs_pool_config pool[KVS_ENGINE_END]; // indexed by KVS_ENGINE_xxx
};

extern struct kvs_config g_cfg;

/**
 * Load path into g_cfg (defaults first, then whatever the file sets).
 * must_exist = 0: a missing file is fine, the defaults stay.
 * 0 ok, -1 on error (message printed): unreadable file, unknown name or engine, bad size,
 * or settings that do not fit together (e.g. block bigger than the pool).
 */
int kvs_config_load(const char *path, int must_exist);

#endif
