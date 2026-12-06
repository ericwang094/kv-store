#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "kv_engine/engine.h"
#include "persistence/persist.h"
#include "config/config.h"

/*
 * kvs_malloc / kvs_free live in kvstore.c, which also has main() and needs
 * io_uring, so it can't be linked into a unit test. These copies follow the
 * same logic: use the pool first, fall back to malloc.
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

// a macro (not a variable) so PATH ".tmp" is joined at compile time
#define PATH "out/test_dump.kvs"
#define TMP PATH ".tmp"
#define AOF_PATH "out/test_append.aof"

// the single-engine cases use the hash engine
#define H KVS_ENGINE_HASH

/*
 * Layout of the snapshot holding only name -> eric and age -> 18 (hash engine):
 *   0  magic "KVS1"      4  version      5  count
 *   9  first record: engine(1) klen(4) key vlen(4) value
 *  40  crc                               44 end of file
 * Records come out in bucket order, so a test may only assume that the
 * first record starts at 9 and its key starts at 14.
 */
#define TWO_KEYS_SIZE 44
#define OFF_VERSION 4
#define OFF_COUNT 5
#define OFF_FIRST_ENGINE 9
#define OFF_FIRST_KLEN 10
#define OFF_FIRST_KEY 14

static void setup(void) {
    // every engine gets its own 1 MB pool with 32-byte blocks:
    // strings of 32 bytes or more fall back to malloc
    struct kvs_config cfg;
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        cfg.pool[eng].mempool_size       = 1 << 20;
        cfg.pool[eng].mempool_block_size = 32;
    }
    assert(kvs_engine_init(&cfg) == 0);
}

static void teardown(void) {
    kvs_engine_destroy(); // engines and their pools
}

// throw away everything in memory, as if the server was restarted
static void restart(void) {
    teardown();
    setup();
}

// every test starts with no snapshot file on disk
static void clean_files(void) {
    unlink(PATH);
    unlink(AOF_PATH);
    unlink(TMP);
    rmdir(TMP); // test_save_failure_keeps_old_snapshot may leave a directory
}

static int count_cb(const char *key, const char *value, void *ctx) {
    (void)key;
    (void)value;
    (*(int *)ctx)++;
    return 0;
}

// keys in all engines
static int store_count(void) {
    int n = 0;
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        assert(kvs_engine_traversal(eng, count_cb, &n) == 0);
    }
    return n;
}

static void expect_in(int eng, const char *key, const char *value) {
    char *got = kvs_engine_get(eng, (char *)key);
    assert(got != NULL);
    assert(strcmp(got, value) == 0);
}

static void expect(const char *key, const char *value) {
    expect_in(H, key, value);
}

static long file_size(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return (long)st.st_size;
}

static int file_exists(const char *path) { return access(path, F_OK) == 0; }

// read the whole file into buf, return its size
static long read_file(const char *path, unsigned char *buf, size_t cap) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    long n = (long)fread(buf, 1, cap, fp);
    fclose(fp);
    return n;
}

// overwrite len bytes at offset, keeping the rest of the file
static void patch_file(long offset, const void *data, size_t len) {
    FILE *fp = fopen(PATH, "r+b");
    assert(fp != NULL);
    assert(fseek(fp, offset, SEEK_SET) == 0);
    assert(fwrite(data, 1, len, fp) == len);
    fclose(fp);
}

static void append_file(const void *data, size_t len) {
    FILE *fp = fopen(PATH, "ab");
    assert(fp != NULL);
    assert(fwrite(data, 1, len, fp) == len);
    fclose(fp);
}

// a valid snapshot with name -> eric, age -> 18, and an empty store in memory
static void make_two_key_snapshot(void) {
    clean_files();
    setup();
    assert(kvs_engine_set(H, "name", "eric") == 0);
    assert(kvs_engine_set(H, "age", "18") == 0);
    assert(kvs_snapshot_save(PATH) == 0);
    assert(file_size(PATH) == TWO_KEYS_SIZE);
    restart();
}

/* ---------- save ---------- */

static void test_save_byte_layout(void) {
    // one record, so the order is fixed and the whole file can be compared.
    // The crc is the standard CRC32 (python: zlib.crc32) of bytes 9..20.
    clean_files();
    setup();
    assert(kvs_engine_set(H, "k", "v") == 0);
    assert(kvs_snapshot_save(PATH) == 0);

    const unsigned char expected[] = {
        'K', 'V', 'S', '1',     // magic
        0x02,                   // version
        0x01, 0x00, 0x00, 0x00, // count = 1 (filled in after the traversal)
        0x01,                   // engine = KVS_ENGINE_HASH
        0x01, 0x00, 0x00, 0x00, // klen = 1
        'k',                    //
        0x01, 0x00, 0x00, 0x00, // vlen = 1
        'v',                    //
        0x32, 0x07, 0xfe, 0xa3, // crc32 = 0xa3fe0732, little-endian
    };
    unsigned char got[64];
    assert(read_file(PATH, got, sizeof(got)) == (long)sizeof(expected));
    assert(memcmp(got, expected, sizeof(expected)) == 0);
    teardown();
}

static void test_save_leaves_no_tmp(void) {
    make_two_key_snapshot();
    assert(file_exists(PATH));
    assert(!file_exists(TMP)); // renamed away
    teardown();
}

static void test_save_overwrites_previous(void) {
    make_two_key_snapshot();
    assert(kvs_snapshot_load(PATH) == 0);
    assert(kvs_engine_set(H, "city", "sh") == 0);
    assert(kvs_engine_del(H, "age") == 0);
    assert(kvs_snapshot_save(PATH) == 0); // second save replaces the first
    assert(!file_exists(TMP));

    restart();
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == 2);
    expect("name", "eric");
    expect("city", "sh");
    assert(kvs_engine_get(H, "age") == NULL);
    teardown();
}

static void test_save_failure_keeps_old_snapshot(void) {
    // the atomic-write guarantee: a failed save must not touch the old file
    make_two_key_snapshot();
    unsigned char before[64], after[64];
    long n_before = read_file(PATH, before, sizeof(before));

    // a directory named like the tmp file makes fopen(tmp, "wb") fail
    assert(mkdir(TMP, 0755) == 0);
    assert(kvs_engine_set(H, "new", "data") == 0);
    assert(kvs_snapshot_save(PATH) < 0);
    rmdir(TMP);

    assert(read_file(PATH, after, sizeof(after)) == n_before);
    assert(memcmp(before, after, n_before) == 0);

    restart();
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == 2);
    assert(kvs_engine_get(H, "new") == NULL);
    teardown();
}

/* ---------- save + load round trip ---------- */

static void test_roundtrip_many_keys(void) {
    clean_files();
    setup();
    char key[16], value[16];
    for (int i = 0; i < 200; i++) {
        sprintf(key, "k%d", i);
        sprintf(value, "v%d", i);
        assert(kvs_engine_set(H, key, value) == 0);
    }
    assert(kvs_engine_del(H, "k0") == 0);
    assert(kvs_engine_del(H, "k100") == 0);
    assert(kvs_engine_mod(H, "k7", "changed") == 0);
    assert(kvs_snapshot_save(PATH) == 0);

    restart();
    assert(store_count() == 0); // memory really is empty before load
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == 198);
    for (int i = 0; i < 200; i++) {
        sprintf(key, "k%d", i);
        if (i == 0 || i == 100) {
            assert(kvs_engine_get(H, key) == NULL);
        } else if (i == 7) {
            expect(key, "changed");
        } else {
            sprintf(value, "v%d", i);
            expect(key, value);
        }
    }
    teardown();
}

static void test_roundtrip_empty_store(void) {
    clean_files();
    setup();
    assert(kvs_snapshot_save(PATH) == 0);
    assert(file_size(PATH) == 13); // header 9 + crc 4, no records

    restart();
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == 0);
    teardown();
}

static void test_roundtrip_special_chars(void) {
    // the reason for length prefixes: spaces and newlines inside the data.
    // Set through the engine directly, the text protocol can't send these.
    clean_files();
    setup();
    assert(kvs_engine_set(H, "hello world", "a b\nc\r\nd") == 0);
    assert(kvs_engine_set(H, "老师", "King") == 0);
    assert(kvs_engine_set(H, "k", "") == 0); // empty value: vlen = 0
    assert(kvs_snapshot_save(PATH) == 0);

    restart();
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == 3);
    expect("hello world", "a b\nc\r\nd");
    expect("老师", "King");
    expect("k", "");
    teardown();
}

static void test_roundtrip_long_value(void) {
    // larger than the pool's block size, so the engine stores it with malloc.
    // ASan's leak check covers load + destroy freeing it.
    clean_files();
    setup();
    static char big[5000];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    assert(kvs_engine_set(H, "big", big) == 0);
    assert(kvs_snapshot_save(PATH) == 0);

    restart();
    assert(kvs_snapshot_load(PATH) == 0);
    expect("big", big);
    teardown();
}

/* ---------- load ---------- */

static void test_load_missing_file(void) {
    clean_files();
    setup();
    assert(kvs_snapshot_load(PATH) == 1); // not an error: fresh start
    assert(store_count() == 0);
    teardown();
}

static void test_load_bad_args(void) {
    setup();
    assert(kvs_snapshot_load(NULL) < 0);
    assert(kvs_snapshot_save(NULL) < 0);
    teardown();
}

static void test_load_no_permission(void) {
    // a file that exists but can't be read is an error, not "no snapshot"
    make_two_key_snapshot();
    assert(chmod(PATH, 0) == 0);

    // root, and some mounts (e.g. CIFS/SMB shares), ignore file modes
    FILE *probe = fopen(PATH, "rb");
    if (probe != NULL) {
        fclose(probe);
        printf("  (skipped no-permission test: file modes are not enforced here)\n");
    } else {
        assert(kvs_snapshot_load(PATH) < 0);
    }

    chmod(PATH, 0644);
    teardown();
}

/*
 * Each case takes a valid two-key snapshot, damages it one way, and expects
 * load to refuse it.
 */
static void expect_load_fails(const char *what) {
    printf("  corrupt: %-28s ", what);
    fflush(stdout); // keep our line before load's message on stderr
    assert(kvs_snapshot_load(PATH) < 0);
    teardown();
}

static void test_load_corrupt_files(void) {
    printf("corrupt-file cases (the \"Snapshot load failed\" lines are expected):\n");

    make_two_key_snapshot();
    patch_file(0, "X", 1);
    expect_load_fails("bad magic");

    make_two_key_snapshot();
    patch_file(OFF_VERSION, "\x01", 1); // the old format, without engine bytes
    expect_load_fails("version 1");

    make_two_key_snapshot();
    patch_file(OFF_VERSION, "\x03", 1);
    expect_load_fails("unsupported version");

    make_two_key_snapshot();
    patch_file(OFF_FIRST_ENGINE, "\x09", 1); // no such engine
    expect_load_fails("bad engine byte");

    make_two_key_snapshot();
    patch_file(OFF_FIRST_KEY + 1, "#", 1); // one byte inside a key
    expect_load_fails("flipped data byte (crc)");

    make_two_key_snapshot();
    patch_file(TWO_KEYS_SIZE - 1, "\x00", 1); // last byte of the crc itself
    expect_load_fails("flipped crc byte");

    make_two_key_snapshot();
    patch_file(OFF_COUNT, "\x01", 1); // count 2 -> 1
    expect_load_fails("count too small");

    make_two_key_snapshot();
    patch_file(OFF_COUNT, "\x03", 1); // count 2 -> 3
    expect_load_fails("count too large");

    make_two_key_snapshot();
    patch_file(OFF_FIRST_KLEN, "\xff\xff\xff\x7f", 4); // klen ~ 2GB
    expect_load_fails("klen over max length");

    make_two_key_snapshot();
    assert(truncate(PATH, TWO_KEYS_SIZE - 1) == 0);
    expect_load_fails("truncated crc");

    make_two_key_snapshot();
    assert(truncate(PATH, 20) == 0);
    expect_load_fails("truncated inside a record");

    make_two_key_snapshot();
    assert(truncate(PATH, 7) == 0);
    expect_load_fails("truncated header");

    make_two_key_snapshot();
    assert(truncate(PATH, 0) == 0);
    expect_load_fails("empty file");

    make_two_key_snapshot();
    append_file("x", 1);
    expect_load_fails("trailing byte after crc");
}

/* ---------- several engines ---------- */

static void test_roundtrip_all_engines(void) {
    // the same key in every engine, each with its own value: one file holds them all
    clean_files();
    setup();
    char value[16];
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        sprintf(value, "v%d", eng);
        assert(kvs_engine_set(eng, "k", value) == 0);
    }
    assert(kvs_engine_set(KVS_ENGINE_RBTREE, "only-rb", "x") == 0);
    assert(kvs_snapshot_save(PATH) == 0);

    restart();
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == KVS_ENGINE_END + 1);
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        sprintf(value, "v%d", eng);
        expect_in(eng, "k", value);
    }
    expect_in(KVS_ENGINE_RBTREE, "only-rb", "x");
    assert(kvs_engine_get(KVS_ENGINE_HASH, "only-rb") == NULL); // key spaces are separate
    teardown();
}

/* ---------- aof ---------- */

static void test_aof_replay_all_engines(void) {
    clean_files();
    setup();
    assert(kvs_aof_open(AOF_PATH) == 0);
    assert(kvs_aof_append(KVS_ENGINE_ARRAY, KVS_AOF_OP_SET, "k", "a") == 0);
    assert(kvs_aof_append(KVS_ENGINE_HASH, KVS_AOF_OP_SET, "k", "h") == 0);
    assert(kvs_aof_append(KVS_ENGINE_RBTREE, KVS_AOF_OP_SET, "k", "r") == 0);
    assert(kvs_aof_append(KVS_ENGINE_SKIPLIST, KVS_AOF_OP_SET, "k", "s") == 0);
    assert(kvs_aof_append(KVS_ENGINE_RBTREE, KVS_AOF_OP_MOD, "k", "r2") == 0);
    assert(kvs_aof_append(KVS_ENGINE_SKIPLIST, KVS_AOF_OP_DEL, "k", NULL) == 0);
    kvs_aof_close();

    restart();
    assert(kvs_aof_load(AOF_PATH) == 0);
    assert(store_count() == 3);
    expect_in(KVS_ENGINE_ARRAY, "k", "a");
    expect_in(KVS_ENGINE_HASH, "k", "h");
    expect_in(KVS_ENGINE_RBTREE, "k", "r2");
    assert(kvs_engine_get(KVS_ENGINE_SKIPLIST, "k") == NULL);
    teardown();
}

// write raw bytes as the whole aof file
static void write_aof(const unsigned char *data, size_t len) {
    FILE *fp = fopen(AOF_PATH, "wb");
    assert(fp != NULL);
    assert(fwrite(data, 1, len, fp) == len);
    fclose(fp);
}

static void test_aof_load_refuses_bad_files(void) {
    printf("bad aof cases (the \"aof load failed\" lines are expected):\n");

    // version 1: the old format, without an engine byte
    clean_files();
    setup();
    const unsigned char v1[] = {'K', 'A', 'O', 'F', 0x01};
    write_aof(v1, sizeof(v1));
    printf("  aof: %-31s ", "version 1");
    fflush(stdout);
    assert(kvs_aof_load(AOF_PATH) < 0);
    teardown();

    // a record naming an engine that does not exist
    clean_files();
    setup();
    assert(kvs_aof_open(AOF_PATH) == 0);
    assert(kvs_aof_append(KVS_ENGINE_HASH, KVS_AOF_OP_SET, "k", "v") == 0);
    kvs_aof_close();
    FILE *fp = fopen(AOF_PATH, "r+b");
    assert(fp != NULL);
    assert(fseek(fp, KVS_AOF_HEADER_SIZE + 1, SEEK_SET) == 0); // engine byte, after op
    assert(fputc(0x09, fp) == 0x09);
    fclose(fp);
    printf("  aof: %-31s ", "bad engine byte");
    fflush(stdout);
    assert(kvs_aof_load(AOF_PATH) < 0);
    teardown();
}

int main(void) {
    test_save_byte_layout();
    test_save_leaves_no_tmp();
    test_save_overwrites_previous();
    test_save_failure_keeps_old_snapshot();
    test_roundtrip_many_keys();
    test_roundtrip_empty_store();
    test_roundtrip_special_chars();
    test_roundtrip_long_value();
    test_load_missing_file();
    test_load_bad_args();
    test_load_no_permission();
    test_load_corrupt_files();
    test_roundtrip_all_engines();
    test_aof_replay_all_engines();
    test_aof_load_refuses_bad_files();
    clean_files();
    printf("all persist tests passed\n");
    return 0;
}
