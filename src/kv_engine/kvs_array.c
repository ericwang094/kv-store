#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kv_engine/kvs_array.h"

/*
 * Array engine: an unsorted table of key/value slots, every operation is a linear scan.
 *
 * A deleted slot is left as a hole (key == NULL) and reused by the next SET.
 *   count: keys stored
 *   total: high-water mark, every slot at or after total is empty. Scans stop there.
 */

static char *_dup_string(mempool_t *m, const char *str) {
    size_t len  = strlen(str);
    char  *copy = kvs_malloc(m, len + 1);
    if (copy == NULL)
        return NULL;
    memcpy(copy, str, len + 1); // includes the trailing '\0'
    return copy;
}

// index of key, -1 if not stored
static int _find(kvs_array_t *inst, const char *key) {
    for (int i = 0; i < inst->total; i++) {
        if (inst->table[i].key != NULL && strcmp(inst->table[i].key, key) == 0) {
            return i;
        }
    }
    return -1;
}

int kvs_array_create(mempool_t *m, kvs_array_t *inst, int kvs_array_size) {
    if (!inst || !m || kvs_array_size <= 0)
        return -1;
    if (inst->table) // already created
        return -1;

    inst->table = calloc(kvs_array_size, sizeof(kvs_array_item_t));
    if (!inst->table)
        return -1;

    inst->pool           = m;
    inst->kvs_array_size = kvs_array_size;
    inst->total          = 0;
    inst->count          = 0;

    return 0;
}

void kvs_array_destory(kvs_array_t *inst) {
    if (!inst || !inst->table)
        return;

    for (int i = 0; i < inst->total; i++) {
        if (inst->table[i].key != NULL) {
            kvs_free(inst->pool, inst->table[i].key);
            kvs_free(inst->pool, inst->table[i].value);
        }
    }

    free(inst->table);
    inst->table          = NULL;
    inst->pool           = NULL;
    inst->kvs_array_size = 0;
    inst->total          = 0;
    inst->count          = 0;
}

// return < 0 error (-1 also when the table is full), == 0 success, > 0 already exists
int kvs_array_set(kvs_array_t *inst, char *key, char *value) {
    if (!inst || !inst->table || !key || !value)
        return -1;

    if (_find(inst, key) >= 0)
        return 1;

    // first hole below the high-water mark, else the slot right after it
    int slot = -1;
    for (int i = 0; i < inst->total; i++) {
        if (inst->table[i].key == NULL) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        if (inst->total == inst->kvs_array_size)
            return -1; // full
        slot = inst->total;
    }

    char *kcopy = _dup_string(inst->pool, key);
    if (kcopy == NULL)
        return -2;

    char *kvalue = _dup_string(inst->pool, value);
    if (kvalue == NULL) {
        kvs_free(inst->pool, kcopy);
        return -2;
    }

    inst->table[slot].key   = kcopy;
    inst->table[slot].value = kvalue;
    if (slot == inst->total)
        inst->total++;
    inst->count++;

    return 0;
}

char *kvs_array_get(kvs_array_t *inst, char *key) {
    if (!inst || !inst->table || !key)
        return NULL;

    int i = _find(inst, key);
    return i >= 0 ? inst->table[i].value : NULL;
}

// return < 0 error, == 0 success, > 0 not exist
int kvs_array_del(kvs_array_t *inst, char *key) {
    if (!inst || !inst->table || !key)
        return -1;

    int i = _find(inst, key);
    if (i < 0)
        return 1;

    kvs_free(inst->pool, inst->table[i].key);
    kvs_free(inst->pool, inst->table[i].value);
    inst->table[i].key   = NULL;
    inst->table[i].value = NULL;
    inst->count--;

    // drop the empty slots at the end, so scans stop at the last stored key
    while (inst->total > 0 && inst->table[inst->total - 1].key == NULL)
        inst->total--;

    return 0;
}

// return < 0 error, == 0 success, > 0 not exist
int kvs_array_mod(kvs_array_t *inst, char *key, char *value) {
    if (!inst || !inst->table || !key || !value)
        return -1;

    int i = _find(inst, key);
    if (i < 0)
        return 1;

    // allocate the new value first: on failure the old value is still valid
    char *kvalue = _dup_string(inst->pool, value);
    if (kvalue == NULL)
        return -2;

    kvs_free(inst->pool, inst->table[i].value);
    inst->table[i].value = kvalue;

    return 0;
}

// return 0 exist, 1 not exist
int kvs_array_exist(kvs_array_t *inst, char *key) {
    return kvs_array_get(inst, key) != NULL ? 0 : 1;
}

int kvs_array_count(kvs_array_t *inst) { return inst ? inst->count : 0; }

int kvs_array_traversal(kvs_array_t *inst, kvs_traversal_cb cb, void *ctx) {
    if (!inst || !inst->table || !cb)
        return -1;

    for (int i = 0; i < inst->total; i++) {
        if (inst->table[i].key == NULL)
            continue;
        int ret = cb(inst->table[i].key, inst->table[i].value, ctx);
        if (ret != 0)
            return ret;
    }
    return 0;
}
