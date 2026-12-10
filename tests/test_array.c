#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "kv_engine/kvs_array.h"

// most cases use plain C strings: S(x) passes one as (pointer, length) to the binary safe API
#define S(x) (x), strlen(x)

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
    assert(kvs_array_set(&a, S("name"), S("eric")) == 0);
    assert(kvs_array_set(&a, S("name"), S("other")) == 1); // exists
    assert(strcmp(kvs_array_get(&a, S("name"), NULL), "eric") == 0);
    assert(kvs_array_get(&a, S("missing"), NULL) == NULL);
    assert(kvs_array_exist(&a, S("name")) == 0);
    assert(kvs_array_exist(&a, S("missing")) == 1);
    assert(kvs_array_count(&a) == 1);
    teardown();
    printf("  set / get / exist\n");
}

// bug: on an empty table del returned 0 (success) and mod returned the table size
static void test_missing_key_on_empty_and_full(void) {
    setup();
    assert(kvs_array_del(&a, S("x")) == 1);
    assert(kvs_array_mod(&a, S("x"), S("v")) == 1);

    assert(kvs_array_set(&a, S("k"), S("v")) == 0);
    assert(kvs_array_del(&a, S("x")) == 1);
    assert(kvs_array_mod(&a, S("x"), S("v")) == 1);
    teardown();
    printf("  del / mod of a missing key return 1, also on an empty table\n");
}

static void test_mod(void) {
    setup();
    assert(kvs_array_set(&a, S("k"), S("v1")) == 0);
    assert(kvs_array_mod(&a, S("k"), S("v2")) == 0);
    assert(strcmp(kvs_array_get(&a, S("k"), NULL), "v2") == 0);
    teardown();
    printf("  mod replaces the value\n");
}

// bug: total grew on every set, so after enough set/del the table reported full
static void test_set_del_cycles_never_fill(void) {
    setup();
    char key[32];
    for (int i = 0; i < 1000; i++) {
        snprintf(key, sizeof(key), "k%d", i);
        assert(kvs_array_set(&a, S(key), S("v")) == 0);
        assert(kvs_array_del(&a, S(key)) == 0);
    }
    assert(kvs_array_count(&a) == 0);
    assert(a.total == 0);

    // with a key that stays, deletes leave holes in the middle
    assert(kvs_array_set(&a, S("stay"), S("v")) == 0);
    for (int i = 0; i < 1000; i++) {
        snprintf(key, sizeof(key), "k%d", i);
        assert(kvs_array_set(&a, S(key), S("v")) == 0);
        assert(kvs_array_del(&a, S(key)) == 0);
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
        assert(kvs_array_set(&a, S(key), S("v")) == 0);
    }
    assert(kvs_array_set(&a, S("extra"), S("v")) == -1); // full
    assert(kvs_array_count(&a) == CAP);

    assert(kvs_array_del(&a, S("k3")) == 0); // hole in the middle
    assert(a.total == CAP);
    assert(kvs_array_set(&a, S("extra"), S("v")) == 0); // goes into the hole
    assert(a.table[3].key != NULL && strcmp(a.table[3].key, "extra") == 0);
    assert(a.total == CAP);
    assert(kvs_array_count(&a) == CAP);
    teardown();
    printf("  full table refuses set; a hole is reused\n");
}

static void test_total_shrinks(void) {
    setup();
    assert(kvs_array_set(&a, S("a"), S("1")) == 0);
    assert(kvs_array_set(&a, S("b"), S("2")) == 0);
    assert(kvs_array_set(&a, S("c"), S("3")) == 0);
    assert(kvs_array_set(&a, S("d"), S("4")) == 0);
    assert(a.total == 4);

    assert(kvs_array_del(&a, S("c")) == 0); // hole, total stays
    assert(a.total == 4);
    assert(kvs_array_del(&a, S("d")) == 0); // last one: total drops over the hole too
    assert(a.total == 2);
    assert(kvs_array_count(&a) == 2);
    teardown();
    printf("  total shrinks past empty slots at the end\n");
}

static int visits;

static int count_cb(const char *key, size_t klen, const char *value, size_t vlen, void *ctx) {
    assert(klen == strlen(key) && vlen == strlen(value)); // plain strings in these tests
    (void)key;
    (void)value;
    assert(ctx == NULL);
    visits++;
    return 0;
}

static int collect_cb(const char *key, size_t klen, const char *value, size_t vlen, void *ctx) {
    assert(klen == strlen(key) && vlen == strlen(value)); // plain strings in these tests
    (void)value;
    char *out = ctx;
    strcat(out, key);
    strcat(out, ",");
    return 0;
}

static void test_traversal(void) {
    setup();
    assert(kvs_array_set(&a, S("a"), S("1")) == 0);
    assert(kvs_array_set(&a, S("b"), S("2")) == 0);
    assert(kvs_array_set(&a, S("c"), S("3")) == 0);
    assert(kvs_array_del(&a, S("b")) == 0);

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
    assert(kvs_array_set(&a, S("big"), S(big)) == 0); // 100 bytes > block size: malloc
    assert(kvs_array_set(&a, S("small"), S("v")) == 0);
    kvs_array_destory(&a);
    assert(a.table == NULL && a.total == 0 && a.count == 0);

    assert(kvs_array_create(&pool, &a, CAP) == 0);
    assert(kvs_array_get(&a, S("big"), NULL) == NULL);
    teardown(); // ASan reports a leak if destroy missed the malloc'ed value
    printf("  destroy frees every string and allows create again\n");
}

// keys are bytes, not C strings: '\0' inside, and one key the start of another, are all different
static void test_binary_keys(void) {
    setup();
    assert(kvs_array_set(&a, "a", 1, "1", 1) == 0);
    assert(kvs_array_set(&a, "a\0", 2, "2\0x", 3) == 0);
    assert(kvs_array_set(&a, "a\0b", 3, "3", 1) == 0);
    assert(kvs_array_set(&a, "a\0c", 3, "", 0) == 0);   // empty value
    assert(kvs_array_set(&a, "", 0, "e", 1) == 0);       // empty key
    assert(kvs_array_set(&a, "a\0b", 3, "x", 1) == 1);  // already exists

    size_t      vlen = 99;
    const char *v    = kvs_array_get(&a, "a\0", 2, &vlen);
    assert(v != NULL && vlen == 3 && memcmp(v, "2\0x", 3) == 0);
    v = kvs_array_get(&a, "a\0c", 3, &vlen);
    assert(v != NULL && vlen == 0);
    assert(kvs_array_get(&a, "a\0d", 3, NULL) == NULL);

    assert(kvs_array_mod(&a, "a\0b", 3, "y\0y", 3) == 0);
    v = kvs_array_get(&a, "a\0b", 3, &vlen);
    assert(v != NULL && vlen == 3 && memcmp(v, "y\0y", 3) == 0);

    assert(kvs_array_del(&a, "a\0", 2) == 0);           // only that key goes
    assert(kvs_array_exist(&a, "a\0", 2) == 1);
    assert(kvs_array_exist(&a, "a", 1) == 0);
    assert(kvs_array_exist(&a, "a\0b", 3) == 0);
    assert(kvs_array_exist(&a, "", 0) == 0);
    teardown();
}

int main(void) {
    test_binary_keys();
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
