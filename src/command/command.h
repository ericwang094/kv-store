#ifndef __KVS_COMMAND_H__
#define __KVS_COMMAND_H__

#include <stddef.h>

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
    int         engine;
    int         argc; // argument count, including the command name (at most KVS_MAX_ARGS)
};

const struct kvs_command *kvs_find_command(const char *name, size_t len);

// write operations, such as SET / MOD / DEL
int kvs_is_write(int op);

int kvs_command_exec_write(const struct kvs_command *c, const char *key, size_t klen,
                           const char *value, size_t vlen);

#endif
