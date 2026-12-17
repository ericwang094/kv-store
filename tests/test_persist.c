#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "kv_engine/engine.h"
#include "persistence/persist.h"
#include "config/config.h"

// most cases use plain C strings: S(x) passes one as (pointer, length) to the binary safe API
#define S(x) (x), strlen(x)

// a macro (not a variable) so PATH ".tmp" is joined at compile time
#define PATH "out/test_dump.kvs"
#define TMP PATH ".tmp"
#define AOF_PATH "out/test_append.aof"

// the single-engine cases use the hash engine
#define H KVS_ENGINE_HASH

/*
 * Layout of the snapshot holding only name -> eric and age -> 18 (hash engine, number 1):
 *   0  magic "KVS1"      4  version
 *   5  array section:    engine 0, section end FFFFFFFF
 *  10  hash section:     engine 1
 *  11    first record:   klen(4) key vlen(4) value, then the second record
 *  40    section end FFFFFFFF
 *  44  rbtree section    49  skiplist section (each: engine byte + section end)
 *  54  EOF 0xFF          55  crc            59 end of file
 * Records come out in bucket order, so a test may only assume that the
 * first record starts at 11 and its key starts at 15.
 */
#define TWO_KEYS_SIZE 59
#define OFF_VERSION 4
#define OFF_ARRAY_SECTION 5
#define OFF_HASH_SECTION 10
#define OFF_FIRST_KLEN 11
#define OFF_FIRST_KEY 15
#define OFF_HASH_END 40
#define OFF_EOF 54
#define EMPTY_SIZE 30 // header 5 + 4 sections x 5 + EOF 1 + crc 4

static void setup(void) {
    // every engine gets its own 1 MB pool with 32-byte blocks:
    // strings of 32 bytes or more fall back to malloc
    struct kvs_config cfg;
    cfg.pool.mempool_size       = 1 << 20;
    cfg.pool.mempool_block_size = 32;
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

static int count_cb(const char *key, size_t klen, const char *value, size_t vlen, void *ctx) {
    (void)key;
    (void)klen;
    (void)value;
    (void)vlen;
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
    const char *got = kvs_engine_get(eng, S(key), NULL);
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
    assert(kvs_engine_set(H, S("name"), S("eric")) == 0);
    assert(kvs_engine_set(H, S("age"), S("18")) == 0);
    assert(kvs_snapshot_save(PATH) == 0);
    assert(file_size(PATH) == TWO_KEYS_SIZE);
    restart();
}

/* ---------- save ---------- */

static void test_save_byte_layout(void) {
    // one record, so the order is fixed and the whole file can be compared.
    // The crc is the standard CRC32 (python: zlib.crc32) of bytes 0..35: magic to EOF.
    clean_files();
    setup();
    assert(kvs_engine_set(H, S("k"), S("v")) == 0);
    assert(kvs_snapshot_save(PATH) == 0);

    const unsigned char expected[] = {
        'K', 'V', 'S', '1',     // magic
        0x03,                   // version
        0x00,                   // array section (KVS_ENGINE_ARRAY) ...
        0xff, 0xff, 0xff, 0xff, // ... empty: its section end right away
        0x01,                   // hash section (KVS_ENGINE_HASH)
        0x01, 0x00, 0x00, 0x00, // klen = 1 (no engine byte in a record)
        'k',                    //
        0x01, 0x00, 0x00, 0x00, // vlen = 1
        'v',                    //
        0xff, 0xff, 0xff, 0xff, // hash section end
        0x02,                   // rbtree section
        0xff, 0xff, 0xff, 0xff, //
        0x03,                   // skiplist section
        0xff, 0xff, 0xff, 0xff, //
        0xff,                   // EOF
        0x49, 0x70, 0xcb, 0x2d, // crc32 = 0x2dcb7049, little-endian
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
    assert(kvs_engine_set(H, S("city"), S("sh")) == 0);
    assert(kvs_engine_del(H, S("age")) == 0);
    assert(kvs_snapshot_save(PATH) == 0); // second save replaces the first
    assert(!file_exists(TMP));

    restart();
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == 2);
    expect("name", "eric");
    expect("city", "sh");
    assert(kvs_engine_get(H, S("age"), NULL) == NULL);
    teardown();
}

static void test_save_failure_keeps_old_snapshot(void) {
    // the atomic-write guarantee: a failed save must not touch the old file
    make_two_key_snapshot();
    unsigned char before[64], after[64];
    long n_before = read_file(PATH, before, sizeof(before));

    // a directory named like the tmp file makes fopen(tmp, "wb") fail
    assert(mkdir(TMP, 0755) == 0);
    assert(kvs_engine_set(H, S("new"), S("data")) == 0);
    assert(kvs_snapshot_save(PATH) < 0);
    rmdir(TMP);

    assert(read_file(PATH, after, sizeof(after)) == n_before);
    assert(memcmp(before, after, n_before) == 0);

    restart();
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == 2);
    assert(kvs_engine_get(H, S("new"), NULL) == NULL);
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
        assert(kvs_engine_set(H, S(key), S(value)) == 0);
    }
    assert(kvs_engine_del(H, S("k0")) == 0);
    assert(kvs_engine_del(H, S("k100")) == 0);
    assert(kvs_engine_mod(H, S("k7"), S("changed")) == 0);
    assert(kvs_snapshot_save(PATH) == 0);

    restart();
    assert(store_count() == 0); // memory really is empty before load
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == 198);
    for (int i = 0; i < 200; i++) {
        sprintf(key, "k%d", i);
        if (i == 0 || i == 100) {
            assert(kvs_engine_get(H, S(key), NULL) == NULL);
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
    assert(file_size(PATH) == EMPTY_SIZE); // four empty sections, EOF and crc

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
    assert(kvs_engine_set(H, S("hello world"), S("a b\nc\r\nd")) == 0);
    assert(kvs_engine_set(H, S("老师"), S("King")) == 0);
    assert(kvs_engine_set(H, S("k"), S("")) == 0); // empty value: vlen = 0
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
    assert(kvs_engine_set(H, S("big"), S(big)) == 0);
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

    // only version 3 is loaded: older formats (1: no engine byte, 2: a count and an engine byte
    // per record) and unknown newer ones are refused
    make_two_key_snapshot();
    patch_file(OFF_VERSION, "\x01", 1);
    expect_load_fails("version 1");

    make_two_key_snapshot();
    patch_file(OFF_VERSION, "\x02", 1);
    expect_load_fails("version 2");

    make_two_key_snapshot();
    patch_file(OFF_VERSION, "\x04", 1);
    expect_load_fails("version 4");

    make_two_key_snapshot();
    patch_file(OFF_HASH_SECTION, "\x09", 1); // no such engine
    expect_load_fails("bad engine byte");

    make_two_key_snapshot();
    patch_file(OFF_EOF, "\x07", 1); // EOF byte replaced by something that is not an engine
    expect_load_fails("bad EOF byte");

    make_two_key_snapshot();
    patch_file(OFF_HASH_END, "\x00", 1); // section end -> a klen: reads on into the next sections
    expect_load_fails("broken section end");

    make_two_key_snapshot();
    patch_file(OFF_FIRST_KEY + 1, "#", 1); // one byte inside a key
    expect_load_fails("flipped data byte (crc)");

    make_two_key_snapshot();
    patch_file(TWO_KEYS_SIZE - 1, "\x00", 1); // last byte of the crc itself
    expect_load_fails("flipped crc byte");

    make_two_key_snapshot();
    patch_file(OFF_ARRAY_SECTION, "\x02", 1); // header bytes are covered by the crc too
    expect_load_fails("section byte changed (crc)");

    make_two_key_snapshot();
    patch_file(OFF_FIRST_KLEN, "\xff\xff\xff\x7f", 4); // klen ~ 2GB
    expect_load_fails("klen past the end of the file"); // no size limit: the read comes up short

    make_two_key_snapshot();
    assert(truncate(PATH, TWO_KEYS_SIZE - 1) == 0);
    expect_load_fails("truncated crc");

    make_two_key_snapshot();
    assert(truncate(PATH, 20) == 0);
    expect_load_fails("truncated inside a record");

    make_two_key_snapshot();
    assert(truncate(PATH, OFF_HASH_END + 2) == 0);
    expect_load_fails("truncated inside a section end");

    make_two_key_snapshot();
    assert(truncate(PATH, OFF_EOF) == 0);
    expect_load_fails("no EOF");

    make_two_key_snapshot();
    assert(truncate(PATH, 3) == 0);
    expect_load_fails("truncated header");

    make_two_key_snapshot();
    assert(truncate(PATH, 0) == 0);
    expect_load_fails("empty file");

    make_two_key_snapshot();
    append_file("x", 1);
    expect_load_fails("trailing byte after crc");
}

/* ---------- snapshot-checksum ---------- */

static uint32_t crc_in_file(void) {
    unsigned char buf[64];
    long          n = read_file(PATH, buf, sizeof(buf));
    uint32_t      crc;
    memcpy(&crc, buf + n - 4, 4);
    return crc;
}

static void test_checksum_setting(void) {
    printf("snapshot-checksum cases:\n");

    // no: the crc is written as 0, and a damaged file still loads (nothing is checked)
    kvs_snapshot_set_checksum(0);
    make_two_key_snapshot();
    assert(crc_in_file() == 0);
    patch_file(OFF_FIRST_KEY + 1, "#", 1);
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == 2);
    teardown();

    // yes, loading a file saved with no (crc 0): loaded with a warning, not checked
    make_two_key_snapshot(); // still saved with no
    kvs_snapshot_set_checksum(1);
    printf("  expected warning: ");
    fflush(stdout);
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == 2);
    teardown();

    // yes: a real crc, and a damaged file fails; the same file loads once checking is off
    make_two_key_snapshot();
    assert(crc_in_file() != 0);
    patch_file(OFF_FIRST_KEY + 1, "#", 1);
    printf("  expected failure: ");
    fflush(stdout);
    assert(kvs_snapshot_load(PATH) < 0);
    restart(); // the failed load already put records in the engines: the crc is checked last
    kvs_snapshot_set_checksum(0);
    assert(kvs_snapshot_load(PATH) == 0);
    kvs_snapshot_set_checksum(1); // the default, for the other tests
    teardown();
}

/* ---------- several engines ---------- */

static void test_roundtrip_all_engines(void) {
    // the same key in every engine, each with its own value: one file holds them all
    clean_files();
    setup();
    char value[16];
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        sprintf(value, "v%d", eng);
        assert(kvs_engine_set(eng, S("k"), S(value)) == 0);
    }
    assert(kvs_engine_set(KVS_ENGINE_RBTREE, S("only-rb"), S("x")) == 0);
    assert(kvs_snapshot_save(PATH) == 0);

    restart();
    assert(kvs_snapshot_load(PATH) == 0);
    assert(store_count() == KVS_ENGINE_END + 1);
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        sprintf(value, "v%d", eng);
        expect_in(eng, "k", value);
    }
    expect_in(KVS_ENGINE_RBTREE, "only-rb", "x");
    assert(kvs_engine_get(KVS_ENGINE_HASH, S("only-rb"), NULL) == NULL); // key spaces are separate
    teardown();
}

/* ---------- binary safe ---------- */

// keys that strcmp / strlen would mix up: '\0' inside, and one key the start of another
static const struct {
    const char *data;
    size_t      len;
} bin_keys[] = {
    {"a", 1}, {"a\0", 2}, {"a\0b", 3}, {"a\0c", 3}, {"\r\n \0", 4}, {"", 0},
};
#define BIN_KEYS ((int)(sizeof(bin_keys) / sizeof(bin_keys[0])))

// value i: its key's bytes, then "\0=\r\n" and i (so every value differs and holds '\0')
static size_t bin_value(int i, char *buf) {
    memcpy(buf, bin_keys[i].data, bin_keys[i].len);
    memcpy(buf + bin_keys[i].len, "\0=\r\n", 4);
    buf[bin_keys[i].len + 4] = (char)('0' + i);
    return bin_keys[i].len + 5;
}

static void fill_binary(int eng) {
    char value[32];
    for (int i = 0; i < BIN_KEYS; i++) {
        size_t vlen = bin_value(i, value);
        assert(kvs_engine_set(eng, bin_keys[i].data, bin_keys[i].len, value, vlen) == 0);
    }
}

static void expect_binary(int eng) {
    char value[32];
    for (int i = 0; i < BIN_KEYS; i++) {
        size_t      want = bin_value(i, value), got_len = 0;
        const char *got  = kvs_engine_get(eng, bin_keys[i].data, bin_keys[i].len, &got_len);
        assert(got != NULL && got_len == want && memcmp(got, value, want) == 0);
    }
    assert(kvs_engine_get(eng, "a\0d", 3, NULL) == NULL);
}

// a 2 MB value of every byte value: bigger than the 1 MB the loaders used to refuse
static char *make_big(size_t len) {
    char *big = malloc(len);
    assert(big != NULL);
    for (size_t i = 0; i < len; i++) {
        big[i] = (char)(i * 7);
    }
    return big;
}
#define BIG_LEN (2u << 20)

static void test_binary_all_engines(void) {
    // every engine keeps "a", "a\0", "a\0b", ... apart, and they survive a snapshot
    clean_files();
    setup();
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        fill_binary(eng);
        assert(kvs_engine_set(eng, "a\0b", 3, "x", 1) == 1); // already exists
        expect_binary(eng);
        assert(kvs_engine_del(eng, "a\0", 2) == 0);       // only that key goes
        assert(kvs_engine_exist(eng, "a\0", 2) == 1);
        assert(kvs_engine_exist(eng, "a\0b", 3) == 0);
        assert(kvs_engine_set(eng, "a\0", 2, "a\0\0=\r\n1", 7) == 0); // back as before
    }
    char *big = make_big(BIG_LEN);
    assert(kvs_engine_set(H, "big\0", 4, big, BIG_LEN) == 0);
    assert(kvs_snapshot_save(PATH) == 0);

    restart();
    assert(kvs_snapshot_load(PATH) == 0);
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        expect_binary(eng);
    }
    size_t      got_len = 0;
    const char *got     = kvs_engine_get(H, "big\0", 4, &got_len);
    assert(got != NULL && got_len == BIG_LEN && memcmp(got, big, BIG_LEN) == 0);
    free(big);
    teardown();
}

// the SET command of each engine (command/command.c)
static const char *set_cmd[KVS_ENGINE_END] = {
    [KVS_ENGINE_ARRAY] = "ASET", [KVS_ENGINE_HASH] = "HSET", [KVS_ENGINE_RBTREE] = "RBSET", [KVS_ENGINE_SKIPLIST] = "SSET",
};

static void test_aof_binary(void) {
    clean_files();
    setup();
    assert(kvs_aof_open(AOF_PATH) == 0);
    char value[32];
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        for (int i = 0; i < BIN_KEYS; i++) {
            size_t vlen = bin_value(i, value);
            assert(kvs_aof_append(set_cmd[eng], bin_keys[i].data, bin_keys[i].len, value, vlen) == 0);
        }
    }
    char *big = make_big(BIG_LEN);
    assert(kvs_aof_append("HSET", "big\0", 4, big, BIG_LEN) == 0);
    assert(kvs_aof_append("HMOD", "a\0b", 3, "a\0b\0=\r\n2", 8) == 0);
    assert(kvs_aof_append("HDEL", "", 0, NULL, 0) == 0); // the empty key
    kvs_aof_close();

    restart();
    assert(kvs_aof_load(AOF_PATH, 1) == 0);
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        if (eng != H) {
            expect_binary(eng);
        }
    }
    size_t      got_len = 0;
    const char *got     = kvs_engine_get(H, "a\0b", 3, &got_len);
    assert(got != NULL && got_len == 8 && memcmp(got, "a\0b\0=\r\n2", 8) == 0);
    assert(kvs_engine_exist(H, "", 0) == 1);
    got = kvs_engine_get(H, "big\0", 4, &got_len);
    assert(got != NULL && got_len == BIG_LEN && memcmp(got, big, BIG_LEN) == 0);
    free(big);
    teardown();
}

/* ---------- aof ---------- */

static void test_aof_replay_all_engines(void) {
    clean_files();
    setup();
    assert(kvs_aof_open(AOF_PATH) == 0);
    assert(kvs_aof_append("ASET", S("k"), S("a")) == 0);
    assert(kvs_aof_append("HSET", S("k"), S("h")) == 0);
    assert(kvs_aof_append("RBSET", S("k"), S("r")) == 0);
    assert(kvs_aof_append("SSET", S("k"), S("s")) == 0);
    assert(kvs_aof_append("RBMOD", S("k"), S("r2")) == 0);
    assert(kvs_aof_append("SDEL", S("k"), NULL, 0) == 0);
    kvs_aof_close();

    restart();
    assert(kvs_aof_load(AOF_PATH, 1) == 0);
    assert(store_count() == 3);
    expect_in(KVS_ENGINE_ARRAY, "k", "a");
    expect_in(KVS_ENGINE_HASH, "k", "h");
    expect_in(KVS_ENGINE_RBTREE, "k", "r2");
    assert(kvs_engine_get(KVS_ENGINE_SKIPLIST, S("k"), NULL) == NULL);
    teardown();
}

// the file is plain RESP: exactly the bytes a replica gets for each write
static void test_aof_file_is_resp(void) {
    clean_files();
    setup();
    assert(kvs_aof_open(AOF_PATH) == 0);
    assert(kvs_aof_append("HSET", S("name"), S("eric")) == 0);
    assert(kvs_aof_append("RBDEL", S("k"), NULL, 0) == 0);
    kvs_aof_close();

    const char expected[] = "*3\r\n$4\r\nHSET\r\n$4\r\nname\r\n$4\r\neric\r\n"
                            "*2\r\n$5\r\nRBDEL\r\n$1\r\nk\r\n";
    unsigned char got[128];
    assert(read_file(AOF_PATH, got, sizeof(got)) == (long)sizeof(expected) - 1);
    assert(memcmp(got, expected, sizeof(expected) - 1) == 0);
    teardown();
}

// a crash while appending leaves the last command cut short. Two commands, the second cut;
// returns where the first one ends
static long make_truncated_aof(void) {
    clean_files();
    setup();
    assert(kvs_aof_open(AOF_PATH) == 0);
    assert(kvs_aof_append("HSET", S("a"), S("1")) == 0);
    long first_end = file_size(AOF_PATH);
    assert(kvs_aof_append("HSET", S("b"), S("2")) == 0);
    kvs_aof_close();
    assert(truncate(AOF_PATH, file_size(AOF_PATH) - 3) == 0); // inside the second command
    restart();
    return first_end;
}

// aof-load-truncated yes: the cut command is dropped, the rest replayed
static void test_aof_truncated_tail_yes(void) {
    long first_end = make_truncated_aof();
    printf("aof truncated tail, yes (the \"dropping\" line is expected):\n  ");
    fflush(stdout);
    assert(kvs_aof_load(AOF_PATH, 1) == 0);
    expect("a", "1");
    assert(kvs_engine_get(H, S("b"), NULL) == NULL);
    assert(file_size(AOF_PATH) == first_end); // new appends start after the last whole command
    teardown();
}

// aof-load-truncated no: the load is refused and the file is not touched
static void test_aof_truncated_tail_no(void) {
    make_truncated_aof();
    unsigned char before[128], after[128];
    long          len = read_file(AOF_PATH, before, sizeof(before));
    assert(len > 0);

    printf("aof truncated tail, no (the \"incomplete command\" line is expected):\n  ");
    fflush(stdout);
    assert(kvs_aof_load(AOF_PATH, 0) < 0);
    assert(read_file(AOF_PATH, after, sizeof(after)) == len);
    assert(memcmp(before, after, (size_t)len) == 0);
    teardown();
}

// write raw bytes as the whole aof file
static void write_aof(const char *data, size_t len) {
    FILE *fp = fopen(AOF_PATH, "wb");
    assert(fp != NULL);
    assert(fwrite(data, 1, len, fp) == len);
    fclose(fp);
}

static void expect_aof_fails(const char *what, const char *data, size_t len) {
    clean_files();
    setup();
    write_aof(data, len);
    printf("  aof: %-31s ", what);
    fflush(stdout);
    assert(kvs_aof_load(AOF_PATH, 1) < 0);
    teardown();
}

#define BAD(what, lit) expect_aof_fails(what, lit, sizeof(lit) - 1)

static void test_aof_load_refuses_bad_files(void) {
    printf("bad aof cases (the \"aof load failed\" lines are expected):\n");
    BAD("old binary format (KAOF)", "KAOF\x02");
    BAD("inline command", "HSET k v\r\n");
    BAD("bad bulk length", "*3\r\n$4\r\nHSET\r\n$x\r\nk\r\n$1\r\nv\r\n");
    BAD("bulk not ended by CRLF", "*3\r\n$4\r\nHSET\r\n$1\r\nkX\r\n$1\r\nv\r\n");
    BAD("unknown command", "*3\r\n$4\r\nNOPE\r\n$1\r\nk\r\n$1\r\nv\r\n");
    BAD("not a write (HGET)", "*2\r\n$4\r\nHGET\r\n$1\r\nk\r\n");
    BAD("wrong argument count", "*2\r\n$4\r\nHSET\r\n$1\r\nk\r\n");
    BAD("damage after a good command", "*3\r\n$4\r\nHSET\r\n$1\r\nk\r\n$1\r\nv\r\n#junk\r\n");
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
    test_checksum_setting();
    test_roundtrip_all_engines();
    test_aof_replay_all_engines();
    test_aof_load_refuses_bad_files();
    test_aof_file_is_resp();
    test_aof_truncated_tail_yes();
    test_aof_truncated_tail_no();
    test_binary_all_engines();
    test_aof_binary();
    clean_files();
    printf("all persist tests passed\n");
    return 0;
}
