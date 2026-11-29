#include "kvstore.h"

static kvs_skiplist_t inst; // static variable, exist when system up, all 0

const char *kvs_engine_name(void) {
    return "skiptable";
}

int kvs_engine_init(mempool_t *m) {
    return kvs_skiplist_create(m, &inst);
}

void kvs_engine_destroy(void) {
    kvs_skiplist_destory(&inst);
}

int kvs_engine_set(char *k, char *v) {
    return kvs_skiplist_set(&inst, k, v);
}

char *kvs_engine_get(char *k) {
    return kvs_skiplist_get(&inst, k);
}

int kvs_engine_del(char *k) {
    return kvs_skiplist_del(&inst, k);
}

int kvs_engine_mod(char *k, char *v) {
    return kvs_skiplist_mod(&inst, k, v);
}

int kvs_engine_exist(char *k) {
    return kvs_skiplist_exist(&inst, k);
}

int kvs_engine_traversal(kvs_traversal_cb cb, void *ctx) {
    return kvs_skiplist_traversal(&inst, cb, ctx);
}
