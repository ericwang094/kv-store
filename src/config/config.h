#ifndef __KVS_CONFIG_H__
#define __KVS_CONFIG_H__

#include <netinet/in.h> // INET_ADDRSTRLEN
#include <stddef.h>

/*
 * Server configuration, read once at startup from a small text file:
 *
 *   # comment
 *   host-ip                   0.0.0.0    # required: address to listen on (0.0.0.0 = every interface)
 *   port                      9000       # required
 *   role                      replica    # optional: master (if missing) or replica
 *   master-ip                 127.0.0.1  # role replica only, required for it
 *   master-port               9000       # role replica only, required for it
 *   persistence               aof        # required: snapshot or aof
 *   mempool-size              10m        # required: size of each engine's pool
 *   mempool-block-size        128        # required
 *   max-key-size              1m         # required: largest key a client may write
 *   max-value-size            512m       # required: largest value a client may write
 *
 * One "name value" per line; '#' starts a comment, also after a value.
 * Sizes are bytes, with an optional k / m / g suffix.
 * Each engine (array, hash, rbtree, skiplist) has its own memory pool; all four pools use
 * the same mempool-size and mempool-block-size.
 */

#define KVS_CONFIG_PATH                  "kvstore.conf" // the file used without --config, in the working directory

// how data survives a restart; the two modes are independent, each ignores the other's file
enum {
    KVS_PERSIST_START = 0,

    KVS_PERSIST_SNAPSHOT = KVS_PERSIST_START, // dump.kvs, written only by SAVE
    KVS_PERSIST_AOF,                          // append.aof, every write appended + fsync; no SAVE

    KVS_PERSIST_END,
};

enum {
    KVS_ROLE_START = 0,

    KVS_ROLE_MASTER = KVS_ROLE_START, // serves reads and writes (also when role is not in the file)
    KVS_ROLE_REPLICA,                 // full-syncs from master-ip:master-port, then follows it; read-only

    KVS_ROLE_END,
};

struct kvs_server_config {
    char           host_ip[INET_ADDRSTRLEN]; // IPv4 address to listen on
    unsigned short port;                     // 0 = not set (the config check refuses that)
};

struct kvs_repl_config {
    int            role;                       // KVS_ROLE_xxx
    char           master_ip[INET_ADDRSTRLEN]; // role replica only; "" = not set
    unsigned short master_port;                // role replica only; 0 = not set
};

// one engine's memory pool; every engine gets a pool of this shape
struct kvs_pool_config {
    size_t mempool_size;       // total bytes of the memory pool
    size_t mempool_block_size; // bytes of one pool block; larger allocations fall back to malloc
};

// size limits of what a client may write; only client writes are checked (the protocol layer).
// Data loaded from dump.kvs / append.aof and a master's writes on a replica are taken as they are
struct kvs_limit_config {
    size_t max_key_size;   // bytes
    size_t max_value_size; // bytes
};

struct kvs_config {
    struct kvs_server_config server;
    struct kvs_repl_config   repl;
    int                      persistence; // KVS_PERSIST_xxx
    struct kvs_pool_config   pool;        // used for each engine's own pool
    struct kvs_limit_config  limit;
};

extern struct kvs_config g_cfg;

int kvs_config_load(const char *path);

// "snapshot" / "aof", NULL if mode is not a KVS_PERSIST_xxx
const char *kvs_persist_name(int mode);

// "master" / "replica", NULL if role is not a KVS_ROLE_xxx
const char *kvs_role_name(int role);

#endif
