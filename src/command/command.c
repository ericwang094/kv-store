#include <string.h>
#include <strings.h>

#include "command/command.h"
#include "kv_engine/engine.h"

static const struct kvs_command commands[] = {
    {"ASET", KVS_OP_SET, KVS_ENGINE_ARRAY, 3},
    {"AGET", KVS_OP_GET, KVS_ENGINE_ARRAY, 2},
    {"ADEL", KVS_OP_DEL, KVS_ENGINE_ARRAY, 2},
    {"AMOD", KVS_OP_MOD, KVS_ENGINE_ARRAY, 3},
    {"AEXIST", KVS_OP_EXIST, KVS_ENGINE_ARRAY, 2},

    {"HSET", KVS_OP_SET, KVS_ENGINE_HASH, 3},
    {"HGET", KVS_OP_GET, KVS_ENGINE_HASH, 2},
    {"HDEL", KVS_OP_DEL, KVS_ENGINE_HASH, 2},
    {"HMOD", KVS_OP_MOD, KVS_ENGINE_HASH, 3},
    {"HEXIST", KVS_OP_EXIST, KVS_ENGINE_HASH, 2},

    {"RBSET", KVS_OP_SET, KVS_ENGINE_RBTREE, 3},
    {"RBGET", KVS_OP_GET, KVS_ENGINE_RBTREE, 2},
    {"RBDEL", KVS_OP_DEL, KVS_ENGINE_RBTREE, 2},
    {"RBMOD", KVS_OP_MOD, KVS_ENGINE_RBTREE, 3},
    {"RBEXIST", KVS_OP_EXIST, KVS_ENGINE_RBTREE, 2},

    {"SSET", KVS_OP_SET, KVS_ENGINE_SKIPLIST, 3},
    {"SGET", KVS_OP_GET, KVS_ENGINE_SKIPLIST, 2},
    {"SDEL", KVS_OP_DEL, KVS_ENGINE_SKIPLIST, 2},
    {"SMOD", KVS_OP_MOD, KVS_ENGINE_SKIPLIST, 3},
    {"SEXIST", KVS_OP_EXIST, KVS_ENGINE_SKIPLIST, 2},

    {"SAVE", KVS_OP_SAVE, -1, 1}, // all engines
    {"SYNC", KVS_OP_SYNC, -1, 1}, // sent by a replica
};

#define KVS_COMMAND_COUNT ((int)(sizeof(commands) / sizeof(commands[0])))

const struct kvs_command *kvs_find_command(const char *name, size_t len) {
    for (int i = 0; i < KVS_COMMAND_COUNT; i++) {
        if (strlen(commands[i].name) == len && strncasecmp(name, commands[i].name, len) == 0) {
            return &commands[i];
        }
    }
    return NULL;
}

int kvs_is_write(int op) { return op == KVS_OP_SET || op == KVS_OP_MOD || op == KVS_OP_DEL; }

int kvs_command_exec_write(const struct kvs_command *c, const char *key, size_t klen,
                           const char *value, size_t vlen) {
    switch (c->op) {
    case KVS_OP_SET:
        return kvs_engine_set(c->engine, key, klen, value, vlen);
    case KVS_OP_MOD:
        return kvs_engine_mod(c->engine, key, klen, value, vlen);
    case KVS_OP_DEL:
        return kvs_engine_del(c->engine, key, klen);
    }
    return -1; // not a write
}
