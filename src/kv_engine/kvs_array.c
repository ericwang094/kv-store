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

// index of key, -1 if not stored
static int _find(kvs_array_t *inst, const char *key, size_t klen) {
    for (int i = 0; i < inst->total; i++) {
        kvs_array_item_t *item = &inst->table[i];
        if (item->key != NULL && kvs_key_eq(item->key, item->klen, key, klen)) {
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
int kvs_array_set(kvs_array_t *inst, const char *key, size_t klen, const char *value, size_t vlen) {
    if (!inst || !inst->table || !key || !value)
        return -1;

    if (_find(inst, key, klen) >= 0)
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

    char *kcopy = kvs_memdup(inst->pool, key, klen);
    if (kcopy == NULL)
        return -2;

    char *kvalue = kvs_memdup(inst->pool, value, vlen);
    if (kvalue == NULL) {
        kvs_free(inst->pool, kcopy);
        return -2;
    }

    inst->table[slot].key   = kcopy;
    inst->table[slot].klen  = klen;
    inst->table[slot].value = kvalue;
    inst->table[slot].vlen  = vlen;
    if (slot == inst->total)
        inst->total++;
    inst->count++;

    return 0;
}

// the stored value (its length in *vlen, if vlen is not NULL), NULL if not stored
const char *kvs_array_get(kvs_array_t *inst, const char *key, size_t klen, size_t *vlen) {
    if (!inst || !inst->table || !key)
        return NULL;

    int i = _find(inst, key, klen);
    if (i < 0)
        return NULL;
    if (vlen)
        *vlen = inst->table[i].vlen;
    return inst->table[i].value;
}

// return < 0 error, == 0 success, > 0 not exist
int kvs_array_del(kvs_array_t *inst, const char *key, size_t klen) {
    if (!inst || !inst->table || !key)
        return -1;

    int i = _find(inst, key, klen);
    if (i < 0)
        return 1;

    kvs_free(inst->pool, inst->table[i].key);
    kvs_free(inst->pool, inst->table[i].value);
    inst->table[i].key   = NULL;
    inst->table[i].klen  = 0;
    inst->table[i].value = NULL;
    inst->table[i].vlen  = 0;
    inst->count--;

    // drop the empty slots at the end, so scans stop at the last stored key
    while (inst->total > 0 && inst->table[inst->total - 1].key == NULL)
        inst->total--;

    return 0;
}

// return < 0 error, == 0 success, > 0 not exist
int kvs_array_mod(kvs_array_t *inst, const char *key, size_t klen, const char *value, size_t vlen) {
    if (!inst || !inst->table || !key || !value)
        return -1;

    int i = _find(inst, key, klen);
    if (i < 0)
        return 1;

    // allocate the new value first: on failure the old value is still valid
    char *kvalue = kvs_memdup(inst->pool, value, vlen);
    if (kvalue == NULL)
        return -2;

    kvs_free(inst->pool, inst->table[i].value);
    inst->table[i].value = kvalue;
    inst->table[i].vlen  = vlen;

    return 0;
}

// return 0 exist, 1 not exist
int kvs_array_exist(kvs_array_t *inst, const char *key, size_t klen) {
    return kvs_array_get(inst, key, klen, NULL) != NULL ? 0 : 1;
}

int kvs_array_count(kvs_array_t *inst) { return inst ? inst->count : 0; }

int kvs_array_traversal(kvs_array_t *inst, kvs_traversal_cb cb, void *ctx) {
    if (!inst || !inst->table || !cb)
        return -1;

    for (int i = 0; i < inst->total; i++) {
        if (inst->table[i].key == NULL)
            continue;
        kvs_array_item_t *item = &inst->table[i];
        int ret = cb(item->key, item->klen, item->value, item->vlen, ctx);
        if (ret != 0)
            return ret;
    }
    return 0;
}
