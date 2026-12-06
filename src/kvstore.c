#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h> // close

#include "net/net.h"
#include "kv_engine/engine.h"
#include "config/config.h"
#include "persistence/persist.h"
#include "replication/repl.h"

#define KVS_MAX_TOKENS 128
// a pipeline batch needs room for one more reply before running the next line; every reply
// is one line, only GET's carries a value
#define KVS_RESP_RESERVE 64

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
    int         argc;   // token count, including the command name
};

// the prefix picks the engine: A array, H hash, RB rbtree, S skiplist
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

static const struct kvs_command *kvs_find_command(const char *name) {
    for (int i = 0; i < KVS_COMMAND_COUNT; i++) {
        if (strcmp(name, commands[i].name) == 0) {
            return &commands[i];
        }
    }
    return NULL;
}

// split one line into tokens. Returns the token count, -1 if there are more than KVS_MAX_TOKENS
int kvs_split_token(char *msg, char *tokens[]) {
    if (msg == NULL || tokens == NULL) {
        return -1;
    }

    int idx = 0;

    // 1. First call passes the string
    char *token = strtok(msg, " \r\n");

    // 2. Loop until tokens remain
    while (token != NULL) {
        if (idx == KVS_MAX_TOKENS) {
            return -1; // too many tokens, tokens[] is full
        }
        tokens[idx++] = token;
        token = strtok(NULL, " \r\n");
    }

    return idx;
}

// write one reply line; if it doesn't fit in cap, write "ERROR\r\n" instead.
// cap is always >= KVS_RESP_RESERVE here, so the ERROR line itself always fits
static int kvs_reply(char *response, int cap, const char *fmt, const char *arg) {
    int n = snprintf(response, cap, fmt, arg);
    if (n < 0 || n >= cap) {
        n = snprintf(response, cap, "ERROR\r\n");
    }
    return n;
}

// reply to a SET / DEL / MOD from the engine's return value.
// positive: SET -> the key already exists, DEL / MOD -> the key does not exist
static int kvs_reply_write(char *response, int cap, int ret, const char *positive) {
    if (ret < 0) {
        return kvs_reply(response, cap, "ERROR\r\n", NULL);
    }
    if (ret == 0) {
        return kvs_reply(response, cap, "OK\r\n", NULL);
    }
    return kvs_reply(response, cap, positive, NULL);
}

// HSET key value
// tokens[0]: command, e.g. HSET
// tokens[1]: key
// tokens[2]: value
// cap: space left in response
int kvs_filter_protocol(char **tokens, int count, char *response, int cap) {
    if (tokens == NULL || count <= 0 || tokens[0] == NULL || response == NULL || cap <= 0) {
        return -1;
    }

    // unknown command, or wrong number of arguments
    const struct kvs_command *cmd = kvs_find_command(tokens[0]);
    if (cmd == NULL || count != cmd->argc) {
        return kvs_reply(response, cap, "ERROR\r\n", NULL);
    }

    if (g_is_replica) {
        // no cascading: a replica does not serve SYNC
        if (cmd->op == KVS_OP_SYNC) {
            return kvs_reply(response, cap, "ERROR\r\n", NULL);
        }
        // writes only come from the master; clients may only read
        if (!g_cur_from_master &&
            (cmd->op == KVS_OP_SET || cmd->op == KVS_OP_MOD || cmd->op == KVS_OP_DEL || cmd->op == KVS_OP_SAVE)) {
            return kvs_reply(response, cap, "ERROR READONLY\r\n", NULL);
        }
    }

    int   length = 0;
    int   ret    = 0;
    int   eng    = cmd->engine;
    char *key    = tokens[1];
    char *value  = tokens[2];

    switch (cmd->op) {
        // SET / DEL / MOD: kvs_aof_append writes only in aof mode (in snapshot mode the AOF is
        // never opened, and appending to an unopened AOF does nothing)
        case KVS_OP_SET:
            ret = kvs_engine_set(eng, key, value);

            // the engine changed: replicas must change too, even if the AOF write below fails
            if (ret == 0) {
                kvs_repl_propagate(cmd->name, key, value);
            }

            // save aof file
            if (ret == 0 && kvs_aof_append(eng, KVS_AOF_OP_SET, key, value) < 0) {
                ret = -1;
            }

            length = kvs_reply_write(response, cap, ret, "EXIST\r\n");
            break;
        case KVS_OP_GET: {
            char *result = kvs_engine_get(eng, key);

            if (result == NULL) {
                length = kvs_reply(response, cap, "NO EXIST\r\n", NULL);
            } else {
                // a long value may not fit: GET has no side effect, so ERROR is safe
                length = kvs_reply(response, cap, "%s\r\n", result);
            }
            break;
        }
        case KVS_OP_DEL:
            ret = kvs_engine_del(eng, key);

            if (ret == 0) {
                kvs_repl_propagate(cmd->name, key, NULL);
            }

            if (ret == 0 && kvs_aof_append(eng, KVS_AOF_OP_DEL, key, NULL) < 0) {
                ret = -1;
            }

            length = kvs_reply_write(response, cap, ret, "NO EXIST\r\n");
            break;
        case KVS_OP_MOD:
            ret = kvs_engine_mod(eng, key, value);

            if (ret == 0) {
                kvs_repl_propagate(cmd->name, key, value);
            }

            if (ret == 0 && kvs_aof_append(eng, KVS_AOF_OP_MOD, key, value) < 0) {
                ret = -1;
            }

            length = kvs_reply_write(response, cap, ret, "NO EXIST\r\n");
            break;
        case KVS_OP_EXIST:
            ret = kvs_engine_exist(eng, key);

            if (ret == 0) {
                length = kvs_reply(response, cap, "EXIST\r\n", NULL);
            } else {
                length = kvs_reply(response, cap, "NO EXIST\r\n", NULL);
            }
            break;
        case KVS_OP_SAVE:
            // only snapshot mode has SAVE; in aof mode every write is already on disk
            if (g_cfg.persistence != KVS_PERSIST_SNAPSHOT) {
                length = kvs_reply(response, cap, "ERROR\r\n", NULL);
                break;
            }
            ret = kvs_snapshot_save(KVS_SNAPSHOT_PATH);
            if (ret == 0) {
                length = kvs_reply(response, cap, "OK\r\n", NULL);
            } else {
                length = kvs_reply(response, cap, "ERROR\r\n", NULL);
            }
            break;
        case KVS_OP_SYNC:
            // on success the reply (FULLSYNC header + snapshot) goes to the connection's
            // replication buffer, not to response, so length stays 0
            if (kvs_repl_handle_sync(g_cur_fd) != 0) {
                length = kvs_reply(response, cap, "ERROR\r\n", NULL);
            }
            break;
        default:
            length = kvs_reply(response, cap, "ERROR\r\n", NULL);
            break;
    }

    return length;
}

// pipeline: run every complete line in msg, one reply line per command, in order.
// A line without '\n' is a partial command (TCP may split it across recvs): it is left
// unconsumed and runs once the rest arrives. See msg_handler in net/net.h.
int kvs_protocol(char *msg, int length, char *response, int *consumed) {

    if (msg == NULL || length < 0 || response == NULL || consumed == NULL) {
        return -1;
    }

    int out = 0; // bytes written to response
    int pos = 0; // bytes of msg consumed

    while (pos < length) {
        char *line = msg + pos;
        char *nl   = memchr(line, '\n', length - pos);
        if (nl == NULL) {
            break; // partial line: wait for more data
        }

        // not enough response space for another reply: stop here, the remaining
        // lines stay in the buffer and run after this response has been sent
        if (KVS_RESPONSE_MAX - out < KVS_RESP_RESERVE) {
            break;
        }

        *nl = '\0';
        if (nl > line && nl[-1] == '\r') {  // nl[-1] == *(nl - 1), get the previous char
            nl[-1] = '\0';
        }
        pos = (int)(nl - msg) + 1;

        char *tokens[KVS_MAX_TOKENS] = {0};
        int   count = kvs_split_token(line, tokens);
        if (count == 0) {
            continue; // empty line, no reply
        }

        int n;
        int is_sync = count > 0 && strcmp(tokens[0], "SYNC") == 0;
        if (count < 0) {
            n = kvs_reply(response + out, KVS_RESPONSE_MAX - out, "ERROR\r\n", NULL);
        } else {
            n = kvs_filter_protocol(tokens, count, response + out, KVS_RESPONSE_MAX - out);
        }
        if (n > 0) {
            out += n;
        }

        // a successful SYNC turns this connection into a replica link:
        // nothing after it on this connection is run as a command
        if (is_sync && n == 0) {
            pos = length;
            break;
        }
    }

    *consumed = pos;
    return out;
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

// persistence (config "persistence"), each mode touches only its own file:
//   snapshot: master loads dump.kvs; only SAVE writes it
//   aof:      master replays append.aof, then opens it so every write is appended
// replica: skips the local files (the master's snapshot replaces them anyway) and never opens
//          the AOF; after the full sync, snapshot mode saves the synced data to dump.kvs
int main(int argc, char *argv[]) {
    int         is_replica  = 0;
    const char *master_host = NULL;
    int         master_port = 0;
    const char *config_path = NULL;

    int args_ok = argc >= 2;
    for (int i = 2; args_ok && i < argc; i++) {
        if (strcmp(argv[i], "--replicaof") == 0 && i + 2 < argc) {
            is_replica  = 1;
            master_host = argv[i + 1];
            master_port = atoi(argv[i + 2]);
            i += 2;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_path = argv[i + 1];
            i += 1;
        } else {
            args_ok = 0;
        }
    }
    if (!args_ok) {
        printf("usage: %s <port> [--config <file>] [--replicaof <master_host> <master_port>]\n", argv[0]);
        return -1;
    }

    // --config must exist; the default kvstore.conf is optional
    if (kvs_config_load(config_path ? config_path : KVS_CONFIG_PATH, config_path != NULL) != 0) {
        printf("refuse to start: bad config\n");
        return -1;
    }
    printf("config: persistence %s\n", kvs_persist_name(g_cfg.persistence));
    for (int i = KVS_ENGINE_START; i < KVS_ENGINE_END; i++) {
        printf("config: %-8s mempool-size %zu, mempool-block-size %zu\n", kvs_engine_name(i),
               g_cfg.pool[i].mempool_size, g_cfg.pool[i].mempool_block_size);
    }

    int port     = atoi(argv[1]);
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
        // like SAVE: dump.kvs now holds the master's data
        if (g_cfg.persistence == KVS_PERSIST_SNAPSHOT && kvs_snapshot_save(KVS_SNAPSHOT_PATH) != 0) {
            printf("refuse to start: cannot save the synced data to %s\n", KVS_SNAPSHOT_PATH);
            close(master_fd);
            kvs_shutdown();
            return -1;
        }
    } else if (g_cfg.persistence == KVS_PERSIST_SNAPSHOT) {
        ret = kvs_snapshot_load(KVS_SNAPSHOT_PATH);
        if (ret < 0) {
            printf("refuse to start: %s is corrupt or unreadable\n", KVS_SNAPSHOT_PATH);
            kvs_shutdown();
            return -1;
        }
        if (ret == 1) {
            printf("No snapshot found, start with empty store.\n");
        }
    } else {
        // replay must happen before kvs_aof_open, and goes straight to the engine,
        // so replayed operations are not appended to the log again
        ret = kvs_aof_load(KVS_AOF_PATH);
        if (ret < 0) {
            printf("refuse to start: %s is corrupt or unreadable\n", KVS_AOF_PATH);
            kvs_shutdown();
            return -1;
        }
        if (kvs_aof_open(KVS_AOF_PATH) != 0) {
            printf("refuse to start: cannot open %s\n", KVS_AOF_PATH);
            kvs_shutdown();
            return -1;
        }
    }

    // reactor (epoll) or proactor (io_uring), chosen by NET_SRC in the Makefile
    net_start(port, kvs_protocol, master_fd);

    kvs_shutdown();
    return -1; // net_start only returns on error
}
