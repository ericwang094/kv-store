#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "kvstore.h"

/*
 * kvs_malloc / kvs_free live in kvstore.c, which also has main() and needs
 * the network layer, so it can't be linked into a unit test. These copies follow
 * the same logic: use the pool first, fall back to malloc.
 */
void *kvs_malloc(mempool_t *m, size_t size) {
    void *ptr = memp_alloc(m, size);
    return ptr ? ptr : malloc(size);
}

void kvs_free(mempool_t *m, void *ptr) {
    if (memp_free(m, ptr) == -2) { // not from the pool
        free(ptr);
    }
}

#define CAP 8

static mempool_t   pool;
static kvs_array_t a;

static void setup(void) {
    // block size 32: strings of 32 bytes or more fall back to malloc
    assert(memp_create(&pool, 64 * 1024, 32) == 0);
    memset(&a, 0, sizeof(a));
    assert(kvs_array_create(&pool, &a, CAP) == 0);
}

static void teardown(void) {
    kvs_array_destory(&a);
    memp_destroy(&pool);
}

static void test_set_get(void) {
    setup();
    assert(kvs_array_set(&a, "name", "eric") == 0);
    assert(kvs_array_set(&a, "name", "other") == 1); // exists
    assert(strcmp(kvs_array_get(&a, "name"), "eric") == 0);
    assert(kvs_array_get(&a, "missing") == NULL);
    assert(kvs_array_exist(&a, "name") == 0);
    assert(kvs_array_exist(&a, "missing") == 1);
    assert(kvs_array_count(&a) == 1);
    teardown();
    printf("  set / get / exist\n");
}

// bug: on an empty table del returned 0 (success) and mod returned the table size
static void test_missing_key_on_empty_and_full(void) {
    setup();
    assert(kvs_array_del(&a, "x") == 1);
    assert(kvs_array_mod(&a, "x", "v") == 1);

    assert(kvs_array_set(&a, "k", "v") == 0);
    assert(kvs_array_del(&a, "x") == 1);
    assert(kvs_array_mod(&a, "x", "v") == 1);
    teardown();
    printf("  del / mod of a missing key return 1, also on an empty table\n");
}

static void test_mod(void) {
    setup();
    assert(kvs_array_set(&a, "k", "v1") == 0);
    assert(kvs_array_mod(&a, "k", "v2") == 0);
    assert(strcmp(kvs_array_get(&a, "k"), "v2") == 0);
    teardown();
    printf("  mod replaces the value\n");
}

// bug: total grew on every set, so after enough set/del the table reported full
static void test_set_del_cycles_never_fill(void) {
    setup();
    char key[32];
    for (int i = 0; i < 1000; i++) {
        snprintf(key, sizeof(key), "k%d", i);
        assert(kvs_array_set(&a, key, "v") == 0);
        assert(kvs_array_del(&a, key) == 0);
    }
    assert(kvs_array_count(&a) == 0);
    assert(a.total == 0);

    // with a key that stays, deletes leave holes in the middle
    assert(kvs_array_set(&a, "stay", "v") == 0);
    for (int i = 0; i < 1000; i++) {
        snprintf(key, sizeof(key), "k%d", i);
        assert(kvs_array_set(&a, key, "v") == 0);
        assert(kvs_array_del(&a, key) == 0);
    }
    assert(kvs_array_count(&a) == 1);
    assert(a.total == 1);
    teardown();
    printf("  1000 set/del cycles on a table of %d never fill it\n", CAP);
}

static void test_full_and_hole_reuse(void) {
    setup();
    char key[32];
    for (int i = 0; i < CAP; i++) {
        snprintf(key, sizeof(key), "k%d", i);
        assert(kvs_array_set(&a, key, "v") == 0);
    }
    assert(kvs_array_set(&a, "extra", "v") == -1); // full
    assert(kvs_array_count(&a) == CAP);

    assert(kvs_array_del(&a, "k3") == 0); // hole in the middle
    assert(a.total == CAP);
    assert(kvs_array_set(&a, "extra", "v") == 0); // goes into the hole
    assert(a.table[3].key != NULL && strcmp(a.table[3].key, "extra") == 0);
    assert(a.total == CAP);
    assert(kvs_array_count(&a) == CAP);
    teardown();
    printf("  full table refuses set; a hole is reused\n");
}

static void test_total_shrinks(void) {
    setup();
    assert(kvs_array_set(&a, "a", "1") == 0);
    assert(kvs_array_set(&a, "b", "2") == 0);
    assert(kvs_array_set(&a, "c", "3") == 0);
    assert(kvs_array_set(&a, "d", "4") == 0);
    assert(a.total == 4);

    assert(kvs_array_del(&a, "c") == 0); // hole, total stays
    assert(a.total == 4);
    assert(kvs_array_del(&a, "d") == 0); // last one: total drops over the hole too
    assert(a.total == 2);
    assert(kvs_array_count(&a) == 2);
    teardown();
    printf("  total shrinks past empty slots at the end\n");
}

static int visits;

static int count_cb(const char *key, const char *value, void *ctx) {
    (void)key;
    (void)value;
    assert(ctx == NULL);
    visits++;
    return 0;
}

static int collect_cb(const char *key, const char *value, void *ctx) {
    (void)value;
    char *out = ctx;
    strcat(out, key);
    strcat(out, ",");
    return 0;
}

static void test_traversal(void) {
    setup();
    assert(kvs_array_set(&a, "a", "1") == 0);
    assert(kvs_array_set(&a, "b", "2") == 0);
    assert(kvs_array_set(&a, "c", "3") == 0);
    assert(kvs_array_del(&a, "b") == 0);

    visits = 0;
    assert(kvs_array_traversal(&a, count_cb, NULL) == 0); // NULL ctx is allowed
    assert(visits == 2);

    char seen[64] = "";
    assert(kvs_array_traversal(&a, collect_cb, seen) == 0);
    assert(strcmp(seen, "a,c,") == 0); // holes skipped
    teardown();
    printf("  traversal skips holes and accepts a NULL ctx\n");
}

// bug: destroy did not reset table, so create failed afterwards; strings leaked
static void test_destroy_then_create(void) {
    setup();
    char big[100];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    assert(kvs_array_set(&a, "big", big) == 0); // 100 bytes > block size: malloc
    assert(kvs_array_set(&a, "small", "v") == 0);
    kvs_array_destory(&a);
    assert(a.table == NULL && a.total == 0 && a.count == 0);

    assert(kvs_array_create(&pool, &a, CAP) == 0);
    assert(kvs_array_get(&a, "big") == NULL);
    teardown(); // ASan reports a leak if destroy missed the malloc'ed value
    printf("  destroy frees every string and allows create again\n");
}

int main(void) {
    printf("test_array\n");
    test_set_get();
    test_missing_key_on_empty_and_full();
    test_mod();
    test_set_del_cycles_never_fill();
    test_full_and_hole_reuse();
    test_total_shrinks();
    test_traversal();
    test_destroy_then_create();
    printf("all array tests passed\n");
    return 0;
}
