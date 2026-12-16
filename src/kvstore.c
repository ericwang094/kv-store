#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "net/net.h"
#include "kv_engine/engine.h"
#include "config/config.h"
#include "persistence/persist.h"
#include "protocol/resp.h"
#include "replication/repl.h"

// a pipeline stops running commands once this many reply bytes are waiting; the rest run
// after those have been sent (one reply may be bigger, e.g. GET of a big value)
#define KVS_RESPONSE_SOFT_MAX (16 * 1024)
// room for the command name and the RESP framing on top of the biggest key + value
#define KVS_REQUEST_OVERHEAD (64 * 1024)

int g_cur_fd            = -1; // see net/net.h
int g_cur_from_master   = 0;
static int g_is_replica = 0;  // 1 when this process runs as a replica (--replicaof)

enum {
    KVS_OP_START = 0,

    KVS_OP_SET = KVS_OP_START,
    KVS_OP_GET,
    KVS_OP_DEL,
    KVS_OP_MOD,
    KVS_OP_EXIST,
    KVS_OP_SAVE,
    KVS_OP_SYNC,

    KVS_OP_END,
};

struct kvs_command {
    const char *name;
    int         op;
    int         engine; // KVS_ENGINE_xxx; -1 for commands that are not about one engine
    int         argc;   // argument count, including the command name (at most KVS_MAX_ARGS)
};

static const struct kvs_command commands[] = {
    {"ASET",    KVS_OP_SET,   KVS_ENGINE_ARRAY,    3},
    {"AGET",    KVS_OP_GET,   KVS_ENGINE_ARRAY,    2},
    {"ADEL",    KVS_OP_DEL,   KVS_ENGINE_ARRAY,    2},
    {"AMOD",    KVS_OP_MOD,   KVS_ENGINE_ARRAY,    3},
    {"AEXIST",  KVS_OP_EXIST, KVS_ENGINE_ARRAY,    2},

    {"HSET",    KVS_OP_SET,   KVS_ENGINE_HASH,     3},
    {"HGET",    KVS_OP_GET,   KVS_ENGINE_HASH,     2},
    {"HDEL",    KVS_OP_DEL,   KVS_ENGINE_HASH,     2},
    {"HMOD",    KVS_OP_MOD,   KVS_ENGINE_HASH,     3},
    {"HEXIST",  KVS_OP_EXIST, KVS_ENGINE_HASH,     2},

    {"RBSET",   KVS_OP_SET,   KVS_ENGINE_RBTREE,   3},
    {"RBGET",   KVS_OP_GET,   KVS_ENGINE_RBTREE,   2},
    {"RBDEL",   KVS_OP_DEL,   KVS_ENGINE_RBTREE,   2},
    {"RBMOD",   KVS_OP_MOD,   KVS_ENGINE_RBTREE,   3},
    {"RBEXIST", KVS_OP_EXIST, KVS_ENGINE_RBTREE,   2},

    {"SSET",    KVS_OP_SET,   KVS_ENGINE_SKIPLIST, 3},
    {"SGET",    KVS_OP_GET,   KVS_ENGINE_SKIPLIST, 2},
    {"SDEL",    KVS_OP_DEL,   KVS_ENGINE_SKIPLIST, 2},
    {"SMOD",    KVS_OP_MOD,   KVS_ENGINE_SKIPLIST, 3},
    {"SEXIST",  KVS_OP_EXIST, KVS_ENGINE_SKIPLIST, 2},

    {"SAVE",    KVS_OP_SAVE,  -1,                  1}, // all engines
    {"SYNC",    KVS_OP_SYNC,  -1,                  1}, // sent by a replica
};

#define KVS_COMMAND_COUNT ((int)(sizeof(commands) / sizeof(commands[0])))

static const struct kvs_command *kvs_find_command(const char *name, size_t len) {
    for (int i = 0; i < KVS_COMMAND_COUNT; i++) {
        if (strlen(commands[i].name) == len && strncasecmp(name, commands[i].name, len) == 0) {
            return &commands[i];
        }
    }
    return NULL;
}

// a write: replicas refuse it from clients, and its key / value sizes are checked
static int kvs_is_write(int op) {
    return op == KVS_OP_SET || op == KVS_OP_MOD || op == KVS_OP_DEL;
}

// reply to a SET / DEL / MOD from the engine's return value.
// positive: SET -> the key already exists, DEL / MOD -> the key does not exist
static int kvs_reply_write(struct kvs_buf *out, int ret, const char *positive) {
    if (ret < 0) {
        return resp_add_error(out, "ERR engine error");
    }
    if (ret == 0) {
        return resp_add_status(out, "OK");
    }
    return resp_add_error(out, "%s", positive);
}

/*
 * run one command and append its RESP reply to out. 0 ok, -1 out of memory.
 *   HSET key value
 *   argv[0]: command, e.g. HSET    argv[1]: key    argv[2]: value
 * Keys and values are binary safe: always used with their lengths (argv_len), never as C strings.
 */
int kvs_filter_protocol(const struct resp_cmd *cmd, struct kvs_buf *out) {
    const struct kvs_command *c = kvs_find_command(cmd->argv[0], cmd->argv_len[0]);
    if (c == NULL) {
        // e.g. COMMAND DOCS (redis-cli) or CONFIG GET (redis-benchmark): both carry on after an error
        return resp_add_error(out, "ERR unknown command '%.*s'", (int)cmd->argv_len[0], cmd->argv[0]);
    }
    if (cmd->argc != c->argc) {
        return resp_add_error(out, "ERR wrong number of arguments for '%s' command", c->name);
    }

    if (g_is_replica) {
        // no cascading: a replica does not serve SYNC
        if (c->op == KVS_OP_SYNC) {
            return resp_add_error(out, "ERR SYNC is not available on a replica");
        }
        // writes only come from the master; clients may only read
        if (!g_cur_from_master && (kvs_is_write(c->op) || c->op == KVS_OP_SAVE)) {
            return resp_add_error(out, "READONLY You can't write against a read only replica.");
        }
    }

    int         eng   = c->engine;
    const char *key   = cmd->argc > 1 ? cmd->argv[1] : NULL;
    size_t      klen  = cmd->argc > 1 ? cmd->argv_len[1] : 0;
    const char *value = cmd->argc > 2 ? cmd->argv[2] : NULL;
    size_t      vlen  = cmd->argc > 2 ? cmd->argv_len[2] : 0;

    // size limits apply to what clients write; a master's writes are taken as they are
    if (kvs_is_write(c->op) && !g_cur_from_master) {
        if (klen > g_cfg.limit.max_key_size) {
            return resp_add_error(out, "ERR key too large (%zu bytes, max-key-size is %zu)", klen,
                                  g_cfg.limit.max_key_size);
        }
        if (vlen > g_cfg.limit.max_value_size) {
            return resp_add_error(out, "ERR value too large (%zu bytes, max-value-size is %zu)", vlen,
                                  g_cfg.limit.max_value_size);
        }
    }

    int ret = 0;
    switch (c->op) {
        // SET / DEL / MOD: kvs_aof_append writes only in aof mode (in snapshot and none mode the
        // AOF is never opened, and appending to an unopened AOF does nothing)
        case KVS_OP_SET:
            ret = kvs_engine_set(eng, key, klen, value, vlen);

            // the engine changed: replicas must change too, even if the AOF write below fails
            if (ret == 0) {
                kvs_repl_propagate(c->name, key, klen, value, vlen);
            }

            // save aof file
            if (ret == 0 && kvs_aof_append(eng, KVS_AOF_OP_SET, key, klen, value, vlen) < 0) {
                ret = -1;
            }

            return kvs_reply_write(out, ret, "ERR key exists");
        case KVS_OP_GET: {
            size_t      rlen   = 0;
            const char *result = kvs_engine_get(eng, key, klen, &rlen);
            return result == NULL ? resp_add_nil(out) : resp_add_bulk(out, result, rlen);
        }
        case KVS_OP_DEL:
            ret = kvs_engine_del(eng, key, klen);

            if (ret == 0) {
                kvs_repl_propagate(c->name, key, klen, NULL, 0);
            }

            if (ret == 0 && kvs_aof_append(eng, KVS_AOF_OP_DEL, key, klen, NULL, 0) < 0) {
                ret = -1;
            }

            return kvs_reply_write(out, ret, "ERR no such key");
        case KVS_OP_MOD:
            ret = kvs_engine_mod(eng, key, klen, value, vlen);

            if (ret == 0) {
                kvs_repl_propagate(c->name, key, klen, value, vlen);
            }

            if (ret == 0 && kvs_aof_append(eng, KVS_AOF_OP_MOD, key, klen, value, vlen) < 0) {
                ret = -1;
            }

            return kvs_reply_write(out, ret, "ERR no such key");
        case KVS_OP_EXIST:
            return resp_add_int(out, kvs_engine_exist(eng, key, klen) == 0 ? 1 : 0);
        case KVS_OP_SAVE:
            // only snapshot mode has SAVE; in aof mode every write is already on disk, and
            // none mode never writes a file
            if (g_cfg.persist.mode != KVS_PERSIST_SNAPSHOT) {
                return resp_add_error(out, "ERR SAVE is not available in %s mode", kvs_persist_name(g_cfg.persist.mode));
            }
            if (kvs_snapshot_save(g_cfg.persist.dbfilename) != 0) {
                return resp_add_error(out, "ERR snapshot save failed");
            }
            return resp_add_status(out, "OK");
        case KVS_OP_SYNC:
            // on success the reply (FULLSYNC header + snapshot) goes to the connection's
            // replication buffer, not to out: nothing is appended here
            if (kvs_repl_handle_sync(g_cur_fd) != 0) {
                return resp_add_error(out, "ERR SYNC failed");
            }
            return 0;
        default:
            return resp_add_error(out, "ERR unknown command");
    }
}

// pipeline: run every complete command in msg (RESP or inline, see protocol/resp.h), in order,
// appending one reply per command to out. An incomplete command is left unconsumed and runs
// once the rest arrives. See msg_handler in net/net.h.
int kvs_protocol(const char *msg, size_t length, struct kvs_buf *out, size_t *consumed) {
    if ((msg == NULL && length > 0) || out == NULL || consumed == NULL) {
        return -1;
    }

    // a bulk string may be as long as the biggest key or value. A master's stream is taken as
    // it is (its writes passed the limits on the master), so a replica does not refuse it.
    struct resp_limits lim;
    if (g_cur_from_master) {
        lim.max_bulk    = SIZE_MAX / 4;
        lim.max_request = SIZE_MAX / 2;
    } else {
        size_t biggest  = g_cfg.limit.max_key_size > g_cfg.limit.max_value_size ? g_cfg.limit.max_key_size
                                                                                 : g_cfg.limit.max_value_size;
        lim.max_bulk    = biggest;
        lim.max_request = g_cfg.limit.max_key_size + g_cfg.limit.max_value_size + KVS_REQUEST_OVERHEAD;
    }

    size_t pos = 0; // bytes of msg consumed
    int    ret = 0;

    while (pos < length) {
        // enough replies waiting: send them first, the remaining commands run afterwards
        if (kvs_buf_pending(out) >= KVS_RESPONSE_SOFT_MAX) {
            break;
        }

        struct resp_cmd cmd;
        const char     *err = NULL;
        ssize_t         n   = resp_parse(msg + pos, length - pos, &lim, &cmd, &err);
        if (n == 0) {
            break; // incomplete: wait for more data
        }
        if (n < 0) {
            // the stream cannot be trusted any more: reply the error, drop the rest, close
            if (resp_add_error(out, "ERR %s", err) != 0) {
                return -1;
            }
            pos = length;
            ret = 1;
            break;
        }
        pos += (size_t)n;

        if (cmd.argc == 0) {
            continue; // empty line / empty array, no reply
        }

        size_t before  = out->len;
        int    is_sync = resp_arg_is(&cmd, 0, "SYNC");
        if (kvs_filter_protocol(&cmd, out) != 0) {
            return -1; // out of memory for the reply
        }

        // a successful SYNC (no reply written) turns this connection into a replica link:
        // nothing after it on this connection is run as a command
        if (is_sync && out->len == before) {
            pos = length;
            break;
        }
    }

    *consumed = pos;
    return ret;
}

int init_kvengine(void) {
    // each engine creates its own memory pool, sized by the config file (see config/config.h)
    printf("Init KV engines:");
    for (int i = KVS_ENGINE_START; i < KVS_ENGINE_END; i++) {
        printf(" %s", kvs_engine_name(i));
    }
    printf("\n");
    return kvs_engine_init(&g_cfg);
}

static void kvs_shutdown(void) {
    kvs_aof_close();
    kvs_engine_destroy(); // also destroys the engines' pools
}

// master startup: load what the persistence mode keeps on disk. 0 ok, -1 refuse to start (printed)
static int load_local_data(void) {
    int ret;
    switch ((enum kvs_persist_mode)g_cfg.persist.mode) {
        case KVS_PERSIST_SNAPSHOT:
            ret = kvs_snapshot_load(g_cfg.persist.dbfilename);
            if (ret < 0) {
                printf("refuse to start: %s is corrupt or unreadable\n", g_cfg.persist.dbfilename);
                return -1;
            }
            if (ret == 1) {
                printf("No snapshot found, start with empty store.\n");
            }
            return 0;
        case KVS_PERSIST_AOF:
            // replay must happen before kvs_aof_open, and goes straight to the engine,
            // so replayed operations are not appended to the log again
            if (kvs_aof_load(g_cfg.persist.appendfilename) < 0) {
                printf("refuse to start: %s is corrupt or unreadable\n", g_cfg.persist.appendfilename);
                return -1;
            }
            if (kvs_aof_open(g_cfg.persist.appendfilename) != 0) {
                printf("refuse to start: cannot open %s\n", g_cfg.persist.appendfilename);
                return -1;
            }
            return 0;
        case KVS_PERSIST_NONE:
            printf("persistence none: start with an empty store\n");
            return 0;
        case KVS_PERSIST_END: // not a mode
            break;
    }
    printf("refuse to start: unknown persistence mode %d\n", g_cfg.persist.mode);
    return -1;
}

int main(int argc, char *argv[]) {
    // everything else (listen address, port, role, master) comes from the config file
    const char *config_path = NULL;
    if (argc == 3 && strcmp(argv[1], "--config") == 0) {
        config_path = argv[2];
    } else if (argc != 1) {
        printf("usage: %s [--config <file>]   (default file: %s)\n", argv[0], KVS_CONFIG_PATH);
        return -1;
    }

    // every setting comes from this file, so it must exist (no defaults)
    if (kvs_config_load(config_path ? config_path : KVS_CONFIG_PATH) != 0) {
        printf("refuse to start: bad config\n");
        return -1;
    }

    if (chdir(g_cfg.persist.dir) != 0) {
        printf("refuse to start: cannot use dir '%s': %s\n", g_cfg.persist.dir, strerror(errno));
        return -1;
    }
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        snprintf(cwd, sizeof(cwd), "%s", g_cfg.persist.dir);
    }

    kvs_snapshot_set_checksum(g_cfg.persist.snapshot_checksum);

    const char    *host_ip     = g_cfg.server.host_ip;
    unsigned short port        = g_cfg.server.port;
    int            is_replica  = g_cfg.repl.role == KVS_ROLE_REPLICA;
    const char    *master_host = g_cfg.repl.master_ip;
    int            master_port = g_cfg.repl.master_port;

    printf("config: listen %s:%d\n", host_ip, port);
    if (is_replica) {
        printf("config: role replica of %s:%d\n", master_host, master_port);
    } else {
        printf("config: role master\n");
    }
    if (g_cfg.persist.mode == KVS_PERSIST_NONE) {
        printf("config: persistence none, dir %s\n", cwd); // the file names may be unset
    } else {
        printf("config: persistence %s, dir %s, dbfilename %s, appendfilename %s\n",
               kvs_persist_name(g_cfg.persist.mode), cwd, g_cfg.persist.dbfilename, g_cfg.persist.appendfilename);
    }
    printf("config: snapshot-checksum %s\n", g_cfg.persist.snapshot_checksum ? "yes" : "no");
    printf("config: mempool-size %zu, mempool-block-size %zu (each engine)\n", g_cfg.pool.mempool_size,
           g_cfg.pool.mempool_block_size);
    printf("config: max-key-size %zu, max-value-size %zu\n", g_cfg.limit.max_key_size,
           g_cfg.limit.max_value_size);

    g_is_replica = is_replica;
    int ret = init_kvengine();
    if (ret != 0) {
        return -1;
    }

    int master_fd = -1;
    if (is_replica) {
        master_fd = kvs_repl_replicaof(master_host, master_port);
        if (master_fd < 0) {
            printf("refuse to start: full sync from %s:%d failed\n", master_host, master_port);
            kvs_shutdown();
            return -1;
        }
    } else if (load_local_data() != 0) {
        kvs_shutdown();
        return -1;
    }

    // reactor (epoll) or proactor (io_uring), chosen by NET_SRC in the Makefile
    net_start(host_ip, port, kvs_protocol, master_fd);

    kvs_shutdown();
    return -1; // net_start only returns on error
}
