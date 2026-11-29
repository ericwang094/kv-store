#include "kvstore.h"

static kvs_rbtree_t inst; // static variable, exist when system up, all 0

const char *kvs_engine_name(void) {
    return "rbtree";
}

int kvs_engine_init(mempool_t *m) {
    return kvs_rbtree_create(m, &inst);
}

void kvs_engine_destroy(void) {
    kvs_rbtree_destory(&inst);
}

int kvs_engine_set(char *k, char *v) {
    return kvs_rbtree_set(&inst, k, v);
}

char *kvs_engine_get(char *k) {
    return kvs_rbtree_get(&inst, k);
}

int kvs_engine_del(char *k) {
    return kvs_rbtree_del(&inst, k);
}

int kvs_engine_mod(char *k, char *v) {
    return kvs_rbtree_mod(&inst, k, v);
}

int kvs_engine_exist(char *k) {
    return kvs_rbtree_exist(&inst, k);
}

int kvs_engine_traversal(kvs_traversal_cb cb, void *ctx) {
    return kvs_rbtree_traversal(&inst, cb, ctx);
}
