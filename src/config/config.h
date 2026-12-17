#ifndef __KVS_CONFIG_H__
#define __KVS_CONFIG_H__

#include <limits.h>
#include <netinet/in.h>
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
 *   persistence               aof        # required: snapshot, aof or none
 *   dir                       ./data     # required: directory of the persistence files; must exist
 *   dbfilename                dump.kvs   # required unless persistence is none: snapshot file name in dir (no '/')
 *   appendfilename            append.aof # required unless persistence is none: AOF file name in dir (no '/')
 *   snapshot-checksum         yes        # required: yes or no (Redis: rdbchecksum)
 *   aof-load-truncated        yes        # required for persistence aof: yes or no (as in Redis)
 *   mempool-size              10m        # required: size of each engine's pool
 *   mempool-block-size        128        # required
 *   max-key-size              1m         # required: largest key a client may write
 *   max-value-size            512m       # required: largest value a client may write
 */

#define KVS_CONFIG_PATH                  "kvstore.conf" // the file used without --config, in the working directory

enum kvs_persist_mode {
    KVS_PERSIST_START = 0,

    KVS_PERSIST_SNAPSHOT = KVS_PERSIST_START, // dbfilename, written only by SAVE
    KVS_PERSIST_AOF,                          // appendfilename, every write appended + fsync; no SAVE
    KVS_PERSIST_NONE,                         // nothing is saved or loaded: every start is empty; no SAVE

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

struct kvs_persist_config {
    int  mode;                         // KVS_PERSIST_xxx
    char dir[PATH_MAX];                // directory of the persistence files; the server chdir()s into it
    char dbfilename[NAME_MAX + 1];     // snapshot file name inside dir, no '/'; "" = not set (none only)
    char appendfilename[NAME_MAX + 1]; // AOF file name inside dir, no '/'; "" = not set (none only)
    int  snapshot_checksum;            // 1: a snapshot gets a crc and is checked on load; 0: crc 0, not checked.
                                       // Every mode: a master writes repl.kvs for a full sync in any mode
    int  aof_load_truncated;           // an AOF whose last command is incomplete: 1 drop that command and
                                       // load the rest, 0 refuse to start. -1 = not set (aof mode needs it)
};

// one engine's memory pool; every engine gets a pool of this shape
struct kvs_pool_config {
    size_t mempool_size;       // total bytes of the memory pool
    size_t mempool_block_size; // bytes of one pool block; larger allocations fall back to malloc
};

// size limits of what a client may write; only client writes are checked (the protocol layer).
struct kvs_limit_config {
    size_t max_key_size;   // bytes
    size_t max_value_size; // bytes
};

struct kvs_config {
    struct kvs_server_config  server;
    struct kvs_repl_config    repl;
    struct kvs_persist_config persist;
    struct kvs_pool_config    pool; // used for each engine's own pool
    struct kvs_limit_config   limit;
};

extern struct kvs_config g_cfg;

int kvs_config_load(const char *path);

// "snapshot" / "aof" / "none", NULL if mode is not a KVS_PERSIST_xxx
const char *kvs_persist_name(int mode);

// "master" / "replica", NULL if role is not a KVS_ROLE_xxx
const char *kvs_role_name(int role);

#endif
