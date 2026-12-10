#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kv_engine/kvs_skiplist.h"

/*
 * Skip list.
 *
 * header is a dummy node with KVS_SKIPLIST_MAX_LEVEL forward pointers.
 * Level 0 is a sorted singly linked list of every node; each higher level
 * holds a random subset (p = 1/2) of the level below and is used to jump
 * ahead. Keys are compared with kvs_key_cmp (bytes, then length), so traversal is in sorted order.
 *
 * A node only allocates forward[] for its own level, so most nodes are small
 * enough to come from the mem pool.
 */

static void _free_node(mempool_t *m, skiplist_node_t *node) {
    kvs_free(m, node->key);
    kvs_free(m, node->value);
    kvs_free(m, node);
}

// 1 with p=1, 2 with p=1/2, 3 with p=1/4 ...
static int _random_level(void) {
    int level = 1;
    while (level < KVS_SKIPLIST_MAX_LEVEL && (rand() & 1))
        level++;
    return level;
}

static skiplist_node_t *_create_node(mempool_t *m, int level, const char *key, size_t klen,
                                     const char *value, size_t vlen) {
    size_t           size = sizeof(skiplist_node_t) + level * sizeof(skiplist_node_t *);
    skiplist_node_t *node = (skiplist_node_t *)kvs_malloc(m, size);
    if (!node)
        return NULL;

    node->key = kvs_memdup(m, key, klen);
    if (node->key == NULL) {
        kvs_free(m, node);
        return NULL;
    }

    node->value = kvs_memdup(m, value, vlen);
    if (node->value == NULL) {
        kvs_free(m, node->key);
        kvs_free(m, node);
        return NULL;
    }

    node->klen = klen;
    node->vlen = vlen;

    node->level = level;
    for (int i = 0; i < level; i++)
        node->forward[i] = NULL;

    return node;
}

/*
 * Walk down from the top level. update[i] ends as the last node on level i
 * whose key is < key, i.e. the node whose forward[i] would point at key.
 * Returns the level-0 successor (the node with key, if it exists).
 */
static skiplist_node_t *_find(kvs_skiplist_t *inst, const char *key, size_t klen,
                              skiplist_node_t **update) {
    skiplist_node_t *x = inst->header;

    for (int i = inst->level - 1; i >= 0; i--) {
        while (x->forward[i] && kvs_key_cmp(x->forward[i]->key, x->forward[i]->klen, key, klen) < 0)
            x = x->forward[i];
        if (update)
            update[i] = x;
    }

    return x->forward[0];
}

// x is key's node: _find stopped at it
static int _is_key(const skiplist_node_t *x, const char *key, size_t klen) {
    return x != NULL && kvs_key_eq(x->key, x->klen, key, klen);
}

static skiplist_node_t *_search(kvs_skiplist_t *inst, const char *key, size_t klen) {
    skiplist_node_t *x = _find(inst, key, klen, NULL);
    if (_is_key(x, key, klen))
        return x;
    return NULL;
}

/* ---------------- public interface ---------------- */

int kvs_skiplist_create(mempool_t *m, kvs_skiplist_t *inst) {
    if (!m || !inst)
        return -1;
    if (inst->header) // already created
        return -1;

    // header is not a key/value node, keep it out of the pool (like hash->nodes)
    inst->header = (skiplist_node_t *)calloc(
        1, sizeof(skiplist_node_t) + KVS_SKIPLIST_MAX_LEVEL * sizeof(skiplist_node_t *));
    if (!inst->header)
        return -1;

    inst->header->level = KVS_SKIPLIST_MAX_LEVEL;

    inst->pool  = m;
    inst->level = 1;
    inst->count = 0;

    return 0;
}

void kvs_skiplist_destory(kvs_skiplist_t *inst) {
    if (!inst || !inst->header)
        return;

    skiplist_node_t *node = inst->header->forward[0];
    while (node != NULL) {
        skiplist_node_t *tmp = node;
        node                 = node->forward[0];
        _free_node(inst->pool, tmp);
    }

    free(inst->header);
    inst->header = NULL;
    inst->pool   = NULL;
    inst->level  = 0;
    inst->count  = 0;
}

// return < 0 error, == 0 success, > 0 already exists
int kvs_skiplist_set(kvs_skiplist_t *inst, const char *key, size_t klen, const char *value, size_t vlen) {
    if (!inst || !inst->header || !key || !value)
        return -1;

    skiplist_node_t *update[KVS_SKIPLIST_MAX_LEVEL];
    skiplist_node_t *x = _find(inst, key, klen, update);
    if (_is_key(x, key, klen))
        return 1; // exist

    int level = _random_level();
    if (level > inst->level) {
        // new levels start right after the header
        for (int i = inst->level; i < level; i++)
            update[i] = inst->header;
        inst->level = level;
    }

    skiplist_node_t *node = _create_node(inst->pool, level, key, klen, value, vlen);
    if (node == NULL)
        return -2; // raising inst->level without a node is harmless

    for (int i = 0; i < level; i++) {
        node->forward[i]      = update[i]->forward[i];
        update[i]->forward[i] = node;
    }

    inst->count++;

    return 0;
}

// the stored value (its length in *vlen, if vlen is not NULL), NULL if not stored
const char *kvs_skiplist_get(kvs_skiplist_t *inst, const char *key, size_t klen, size_t *vlen) {
    if (!inst || !inst->header || !key)
        return NULL;

    skiplist_node_t *node = _search(inst, key, klen);
    if (node == NULL)
        return NULL;
    if (vlen)
        *vlen = node->vlen;
    return node->value;
}

// return < 0 error, == 0 success, > 0 not exist
int kvs_skiplist_del(kvs_skiplist_t *inst, const char *key, size_t klen) {
    if (!inst || !inst->header || !key)
        return -1;

    skiplist_node_t *update[KVS_SKIPLIST_MAX_LEVEL];
    skiplist_node_t *x = _find(inst, key, klen, update);
    if (!_is_key(x, key, klen))
        return 1;

    for (int i = 0; i < x->level; i++)
        update[i]->forward[i] = x->forward[i]; // unlink on every level it's on

    _free_node(inst->pool, x);

    // drop empty top levels
    while (inst->level > 1 && inst->header->forward[inst->level - 1] == NULL)
        inst->level--;

    inst->count--;

    return 0;
}

// return < 0 error, == 0 success, > 0 not exist
int kvs_skiplist_mod(kvs_skiplist_t *inst, const char *key, size_t klen, const char *value, size_t vlen) {
    if (!inst || !inst->header || !key || !value)
        return -1;

    skiplist_node_t *node = _search(inst, key, klen);
    if (node == NULL)
        return 1;

    // allocate the new value first: on failure the old value is still valid
    char *kvalue = kvs_memdup(inst->pool, value, vlen);
    if (kvalue == NULL)
        return -2;

    kvs_free(inst->pool, node->value);
    node->value = kvalue;
    node->vlen  = vlen;

    return 0;
}

// return 0 exist, 1 not exist
int kvs_skiplist_exist(kvs_skiplist_t *inst, const char *key, size_t klen) {
    return kvs_skiplist_get(inst, key, klen, NULL) != NULL ? 0 : 1;
}

int kvs_skiplist_count(kvs_skiplist_t *inst) { return inst ? inst->count : 0; }

int kvs_skiplist_traversal(kvs_skiplist_t *inst, kvs_traversal_cb cb, void *ctx) {
    if (!inst || !inst->header || !cb)
        return -1;

    for (skiplist_node_t *node = inst->header->forward[0]; node != NULL; node = node->forward[0]) {
        int ret = cb(node->key, node->klen, node->value, node->vlen, ctx);
        if (ret != 0)
            return ret;
    }

    return 0;
}
