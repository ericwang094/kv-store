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
 *   persistence               aof    # snapshot (default) or aof
 *
 * One "name value" per line. Sizes are bytes, with an optional k / m / g suffix.
 * Each engine (array, hash, rbtree, skiplist) has its own memory pool. A setting without
 * a prefix is the default for every engine; "<engine>.<setting>" overrides it for one
 * engine, wherever it appears in the file. persistence is one value for the whole server.
 */

#define KVS_CONFIG_PATH                  "kvstore.conf" // read from the working directory if present

#define KVS_DEFAULT_MEMPOOL_SIZE         (10u << 20) // 10 MB per engine
#define KVS_DEFAULT_MEMPOOL_BLOCK_SIZE   128

// how data survives a restart; the two modes are independent, each ignores the other's file
enum {
    KVS_PERSIST_START = 0,

    KVS_PERSIST_SNAPSHOT = KVS_PERSIST_START, // dump.kvs, written only by SAVE
    KVS_PERSIST_AOF,                          // append.aof, every write appended + fsync; no SAVE

    KVS_PERSIST_END,
};

#define KVS_DEFAULT_PERSISTENCE          KVS_PERSIST_SNAPSHOT

struct kvs_pool_config {
    size_t mempool_size;       // total bytes of the memory pool
    size_t mempool_block_size; // bytes of one pool block; larger allocations fall back to malloc
};

struct kvs_config {
    int                    persistence;          // KVS_PERSIST_xxx
    struct kvs_pool_config pool[KVS_ENGINE_END]; // indexed by KVS_ENGINE_xxx
};

extern struct kvs_config g_cfg;

/**
 * Load path into g_cfg (defaults first, then whatever the file sets).
 * must_exist = 0: a missing file is fine, the defaults stay.
 * 0 ok, -1 on error (message printed): unreadable file, unknown name or engine, bad value,
 * or settings that do not fit together (e.g. block bigger than the pool).
 */
int kvs_config_load(const char *path, int must_exist);

// "snapshot" / "aof", NULL if mode is not a KVS_PERSIST_xxx
const char *kvs_persist_name(int mode);

#endif
