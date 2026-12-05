#include "kvstore.h"
#include "config/config.h"
#include "persistence/persist.h"
#include "replication/repl.h"

static mempool_t g_pool;

int g_cur_fd            = -1; // see kvstore.h
int g_cur_from_master   = 0;
int g_is_replica        = 0;

void *kvs_malloc(mempool_t *m, size_t size) {
    if (size > m->block_size) {
        return malloc(size); // bigger than a pool block: normal, no warning
    }
    void *ptr = memp_alloc(m, size);
    if (ptr == NULL) {
        printf("Failed to allocate a memory from memp.\n");
        ptr = malloc(size);
    }
    return ptr;
}

void kvs_free(mempool_t *m, void *ptr) {
    int ret = memp_free(m, ptr); 
    if (ret == -2) {
        // ret == -2 mean this ptr is not from the mempool, we need to clean it anyway
        free(ptr);
    }
}

const char *command[] = {
    "SET",
    "GET",
    "DEL",
    "MOD",
    "EXIST",
    "SAVE",
    "SYNC",
};


enum {
    KVS_CMD_START = 0,

    KVS_CMD_SET = KVS_CMD_START,
    KVS_CMD_GET,
    KVS_CMD_DEL,
    KVS_CMD_MOD,
    KVS_CMD_EXIST,
    KVS_CMD_SAVE,
    KVS_CMD_SYNC,

    KVS_CMD_COUNT,
};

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

// minimum token count (including the command name) for each command
static const int command_argc[] = {
    3, // SET key value
    2, // GET key
    2, // DEL key
    3, // MOD key value
    2, // EXIST key
    1, // SAVE
    1, // SYNC (sent by a replica)
};

// SET key value
// tokens[0]: SET
// tokens[1]: Key
// tokens[2]: Value
// cap: space left in response
int kvs_filter_protocol(char **tokens, int count, char *response, int cap) {
    if (tokens == NULL || count <= 0 || tokens[0] == NULL || response == NULL || cap <= 0) {
        return -1;
    }

    int cmd = KVS_CMD_START;
    for (cmd = KVS_CMD_START; cmd < KVS_CMD_COUNT; cmd++) {
        if (strcmp(tokens[0], command[cmd]) == 0) {
            break;
        }
    }

    // unknown command, or wrong number of arguments
    if (cmd == KVS_CMD_COUNT || count != command_argc[cmd]) {
        return kvs_reply(response, cap, "ERROR\r\n", NULL);
    }

    if (g_is_replica) {
        // no cascading: a replica does not serve SYNC
        if (cmd == KVS_CMD_SYNC) {
            return kvs_reply(response, cap, "ERROR\r\n", NULL);
        }
        // writes only come from the master; clients may only read
        if (!g_cur_from_master &&
            (cmd == KVS_CMD_SET || cmd == KVS_CMD_MOD || cmd == KVS_CMD_DEL || cmd == KVS_CMD_SAVE)) {
            return kvs_reply(response, cap, "ERROR READONLY\r\n", NULL);
        }
    }

    int   length = 0;
    int   ret    = 0;
    char *key    = tokens[1];
    char *value  = tokens[2];

    switch(cmd) {
        case KVS_CMD_SET:
            ret = kvs_engine_set(key, value);

            // the engine changed: replicas must change too, even if the AOF write below fails
            if (ret == 0) {
                kvs_repl_propagate("SET", key, value);
            }

            // save aof file
            if (ret == 0 && kvs_aof_append(KVS_AOF_OP_SET, key, value) < 0) {
                ret = -1;
            }

            if (ret < 0) {
                length = kvs_reply(response, cap, "ERROR\r\n", NULL);
            } else if (ret == 0) {
                length = kvs_reply(response, cap, "OK\r\n", NULL);
            } else {
                length = kvs_reply(response, cap, "EXIST\r\n", NULL);
            }
            break;
        case KVS_CMD_GET: {
            char *result = kvs_engine_get(key);

            if (result == NULL) {
                length = kvs_reply(response, cap, "NO EXIST\r\n", NULL);
            } else {
                // a long value may not fit: GET has no side effect, so ERROR is safe
                length = kvs_reply(response, cap, "%s\r\n", result);
            }
            break;
        }
        case KVS_CMD_DEL:
            ret = kvs_engine_del(key);

            if (ret == 0) {
                kvs_repl_propagate("DEL", key, NULL);
            }

            if (ret == 0 && kvs_aof_append(KVS_AOF_OP_DEL, key, NULL) < 0) {
                ret = -1;
            }

            if (ret < 0) {
                length = kvs_reply(response, cap, "ERROR\r\n", NULL);
            } else if (ret == 0) {
                length = kvs_reply(response, cap, "OK\r\n", NULL);
            } else {
                length = kvs_reply(response, cap, "NO EXIST\r\n", NULL);
            }
            break;
        case KVS_CMD_MOD:
            ret = kvs_engine_mod(key, value);

            if (ret == 0) {
                kvs_repl_propagate("MOD", key, value);
            }

            if (ret == 0 && kvs_aof_append(KVS_AOF_OP_MOD, key, value) < 0) {
                ret = -1;
            }

            if (ret < 0) {
                length = kvs_reply(response, cap, "ERROR\r\n", NULL);
            } else if (ret == 0) {
                length = kvs_reply(response, cap, "OK\r\n", NULL);
            } else {
                length = kvs_reply(response, cap, "NO EXIST\r\n", NULL);
            }
            break;
        case KVS_CMD_EXIST:
            ret = kvs_engine_exist(key);

            if (ret == 0) {
                length = kvs_reply(response, cap, "EXIST\r\n", NULL);
            } else {
                length = kvs_reply(response, cap, "NO EXIST\r\n", NULL);
            }
            break;
        case KVS_CMD_SAVE:
            ret = kvs_snapshot_save(KVS_SNAPSHOT_PATH);
            // order matters: the log is cleared only after the snapshot is safely on disk.
            // a crash in between just replays the full log on top of the snapshot, which is correct
            if (ret == 0 && kvs_aof_reset() != 0) {
                fprintf(stderr, "warning: snapshot saved but aof reset failed, log kept\n");
            }
            if (ret == 0) {
                length = kvs_reply(response, cap, "OK\r\n", NULL);
            } else {
                length = kvs_reply(response, cap, "ERROR\r\n", NULL);
            }
            break;
        case KVS_CMD_SYNC:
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
// unconsumed and runs once the rest arrives. See msg_handler in kvstore.h.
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
        int is_sync = count > 0 && strcmp(tokens[0], command[KVS_CMD_SYNC]) == 0;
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
    // pool sizes come from the config file (see config/config.h)
    int mem_ret = memp_create(&g_pool, g_cfg.mempool_size, g_cfg.mempool_block_size);
    if (mem_ret != 0) {
        printf("cannot create memory pool (%zu bytes, %zu-byte blocks): %d\n",
               g_cfg.mempool_size, g_cfg.mempool_block_size, mem_ret);
        return -1;
    }
    printf("Init KV engine: %s\n", kvs_engine_name());
    return kvs_engine_init(&g_pool);
}

static void kvs_shutdown(void) {
    kvs_aof_close();
    kvs_engine_destroy();
    memp_destroy(&g_pool);
}

// master:  load dump.kvs + append.aof, then open the AOF
// replica: skip the local files (the master's snapshot replaces them anyway),
//          open the AOF (needed by kvs_aof_reset now and kvs_aof_append later), then full sync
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
    printf("config: mempool-size %zu, mempool-block-size %zu\n", g_cfg.mempool_size, g_cfg.mempool_block_size);

    int port     = atoi(argv[1]);
    g_is_replica = is_replica;
    int ret = init_kvengine();
    if (ret != 0) {
        return -1;
    }

    if (!is_replica) {
        ret = kvs_snapshot_load(KVS_SNAPSHOT_PATH);
        if (ret < 0) {
            printf("refuse to start: %s is corrupt or unreadable\n", KVS_SNAPSHOT_PATH);
            kvs_shutdown();
            return -1;
        }

        if (ret == 1) {
            printf("No snapshot found, start with empty store.\n");
        }

        // replay must happen before kvs_aof_open, and goes straight to the engine,
        // so replayed operations are not appended to the log again
        ret = kvs_aof_load(KVS_AOF_PATH);
        if (ret < 0) {
            printf("refuse to start: %s is corrupt or unreadable\n", KVS_AOF_PATH);
            kvs_shutdown();
            return -1;
        }
    }

    if (kvs_aof_open(KVS_AOF_PATH) != 0) {
        printf("refuse to start: cannot open %s\n", KVS_AOF_PATH);
        kvs_shutdown();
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
    }

    // reactor (epoll) or proactor (io_uring), chosen by NET_SRC in the Makefile
    net_start(port, kvs_protocol, master_fd);

    kvs_shutdown();
    return -1; // net_start only returns on error
}
