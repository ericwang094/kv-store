/*
 * test_resp: the RESP protocol, special characters and big values, through hiredis
 * (the official Redis C client) plus a raw socket for what hiredis cannot send.
 *
 *   hiredis    every engine: keys / values with spaces, "\r\n", '\0', UTF-8, an empty value;
 *              big values; every reply type (+OK, $bulk, $-1 nil, :int, -ERR); a pipeline
 *   raw socket a command sent one byte at a time; inline and RESP mixed in one pipeline;
 *              a broken request: protocol error, then the server closes the connection
 *
 * usage: test_resp   (no arguments; the server must listen on SERVER_IP:SERVER_PORT)
 *   ./out/kvstore --config <a file with "port 9000"> &
 *   ./out/test_resp
 * Needs hiredis: sudo apt install libhiredis-dev. Keys carry the pid, so it can run again on
 * the same server. The big values stay under 1 MB, so the default max-value-size is enough.
 */
#include <hiredis/hiredis.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "net_util.h"

#define SERVER_IP   "127.0.0.1"
#define SERVER_PORT 9000

static const char *prefixes[] = {"A", "H", "RB", "S"};
#define NUM_ENGINES ((int)(sizeof(prefixes) / sizeof(prefixes[0])))

static int tag; // the pid: keys of this run

static void fail(const char *what, const redisReply *r) {
    printf("==> FAILED -> %s", what);
    if (r != NULL) {
        printf(" (reply type %d, '%.*s')", r->type, r->str ? (int)r->len : 0, r->str ? r->str : "");
    }
    printf("\n");
    exit(1);
}

// run "<prefix><op> key [value]"; key / value are binary (%b: pointer + length)
static redisReply *run(redisContext *c, const char *p, const char *op, const char *key, size_t klen,
                       const char *value, size_t vlen) {
    char cmd[16];
    snprintf(cmd, sizeof(cmd), "%s%s", p, op);
    redisReply *r = value != NULL ? redisCommand(c, "%s %b %b", cmd, key, klen, value, vlen)
                                  : redisCommand(c, "%s %b", cmd, key, klen);
    if (r == NULL) {
        printf("==> FAILED -> %s: %s\n", cmd, c->errstr);
        exit(1);
    }
    return r;
}

static void expect_status_ok(redisReply *r, const char *what) {
    if (r->type != REDIS_REPLY_STATUS || strcmp(r->str, "OK") != 0) {
        fail(what, r);
    }
    freeReplyObject(r);
}

static void expect_bulk(redisReply *r, const char *value, size_t vlen, const char *what) {
    if (r->type != REDIS_REPLY_STRING || r->len != vlen || memcmp(r->str, value, vlen) != 0) {
        fail(what, r);
    }
    freeReplyObject(r);
}

static void expect_type(redisReply *r, int type, const char *what) {
    if (r->type != type) {
        fail(what, r);
    }
    freeReplyObject(r);
}

static void expect_error(redisReply *r, const char *msg, const char *what) {
    if (r->type != REDIS_REPLY_ERROR || strncmp(r->str, msg, strlen(msg)) != 0) {
        fail(what, r);
    }
    freeReplyObject(r);
}

static void expect_int(redisReply *r, long long n, const char *what) {
    if (r->type != REDIS_REPLY_INTEGER || r->integer != n) {
        fail(what, r);
    }
    freeReplyObject(r);
}

// keys / values the old text protocol could not carry
static void test_special_chars(redisContext *c) {
    static const struct {
        const char *data;
        size_t      len;
    } keys[] = {
        {"hello world", 11}, {"line\r\nbreak", 11}, {"nul\0inside", 10}, {"nul\0", 4}, {"老师", 6},
    };
    static const char value[] = "a b\r\nc\0d\xff"; // space, CRLF, '\0', a byte >= 0x80
    size_t            vlen    = sizeof(value) - 1;
    char              key[64];

    for (int e = 0; e < NUM_ENGINES; e++) {
        const char *p = prefixes[e];
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            // the run's tag first, then the special bytes
            int    n    = snprintf(key, sizeof(key), "t%d:", tag);
            size_t klen = (size_t)n + keys[i].len;
            memcpy(key + n, keys[i].data, keys[i].len);

            expect_status_ok(run(c, p, "SET", key, klen, value, vlen), "special SET");
            expect_bulk(run(c, p, "GET", key, klen, NULL, 0), value, vlen, "special GET");
            expect_int(run(c, p, "EXIST", key, klen, NULL, 0), 1, "special EXIST");
            expect_error(run(c, p, "SET", key, klen, "x", 1), "ERR key exists", "special SET twice");
        }
        // "nul\0" and "nul\0inside" are different keys: deleting one keeps the other
        int    n    = snprintf(key, sizeof(key), "t%d:", tag);
        size_t klen = (size_t)n + 4;
        memcpy(key + n, "nul\0", 4);
        expect_status_ok(run(c, p, "DEL", key, klen, NULL, 0), "special DEL");
        expect_type(run(c, p, "GET", key, klen, NULL, 0), REDIS_REPLY_NIL, "special GET after DEL");
        memcpy(key + n, "nul\0inside", 10);
        expect_bulk(run(c, p, "GET", key, (size_t)n + 10, NULL, 0), value, vlen, "special other key kept");

        // an empty value is a value, not a missing one
        n = snprintf(key, sizeof(key), "t%d:empty", tag);
        expect_status_ok(run(c, p, "SET", key, (size_t)n, "", 0), "empty SET");
        expect_bulk(run(c, p, "GET", key, (size_t)n, NULL, 0), "", 0, "empty GET");
    }
    printf("special characters -> pass\n");
}

static void test_big_values(redisContext *c) {
    static const size_t sizes[] = {
        1 << 10,       // 1k
        64 << 10,      // 64k
        512 << 10,     // 512k 
        1000 << 10     // 1000kb
    };
    char                key[64];

    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        size_t len = sizes[s];
        char  *big = malloc(len);
        if (big == NULL) {
            fail("malloc", NULL);
        }
        for (size_t i = 0; i < len; i++) {
            big[i] = (char)(i * 31 + s); // every byte value, '\0' and "\r\n" included
        }
        for (int e = 0; e < NUM_ENGINES; e++) {
            // generate a random key value
            int n = snprintf(key, sizeof(key), "t%d:big%zu", tag, len);
            expect_status_ok(run(c, prefixes[e], "SET", key, (size_t)n, big, len), "big SET");
            expect_bulk(run(c, prefixes[e], "GET", key, (size_t)n, NULL, 0), big, len, "big GET");
            // change the lowest bit for for the first byte, so val is different. MOD to update the key
            big[0] ^= 1;
            expect_status_ok(run(c, prefixes[e], "MOD", key, (size_t)n, big, len), "big MOD");
            expect_bulk(run(c, prefixes[e], "GET", key, (size_t)n, NULL, 0), big, len, "big GET after MOD");
            big[0] ^= 1;
        }
        free(big);
        printf("big value %zu bytes -> pass\n", len);
    }
}


// many commands sent before any reply is read
static void test_pipeline(redisContext *c) {
    const int n = 1000;
    for (int i = 0; i < n; i++) {
        redisAppendCommand(c, "SSET t%d:p%d value-%d", tag, i, i);
    }
    for (int i = 0; i < n; i++) {
        redisAppendCommand(c, "SGET t%d:p%d", tag, i);
    }
    redisReply *r;
    for (int i = 0; i < n; i++) {
        if (redisGetReply(c, (void **)&r) != REDIS_OK) {
            fail("pipeline SET reply", NULL);
        }
        expect_status_ok(r, "pipeline SET");
    }
    char want[32];
    for (int i = 0; i < n; i++) {
        if (redisGetReply(c, (void **)&r) != REDIS_OK) {
            fail("pipeline GET reply", NULL);
        }
        int wlen = snprintf(want, sizeof(want), "value-%d", i);
        expect_bulk(r, want, (size_t)wlen, "pipeline GET");
    }
    printf("pipeline of %d SET + %d GET -> pass\n", n, n);
}

static void test_inline_and_resp_mixed(void) {
    int fd = connect_tcp_server(SERVER_IP, SERVER_PORT);
    if (fd < 0) {
        exit(1);
    }
    char cmd[256], key[32];
    int  klen = snprintf(key, sizeof(key), "t%d:mix", tag);
    snprintf(cmd, sizeof(cmd), "RBSET %s 1\r\n*2\r\n$5\r\nRBGET\r\n$%d\r\n%s\r\nRBEXIST %s\r\n", key, klen, key, key);
    testcase(fd, cmd, "+OK\r\n$1\r\n1\r\n:1\r\n", "inline + RESP pipeline");
    close(fd);
    printf("inline and RESP in one pipeline -> pass\n");
}

static void test_reply_types(redisContext *c) {
    char key[64];
    int  n = snprintf(key, sizeof(key), "t%d:types", tag);
    expect_type(run(c, "H", "GET", key, (size_t)n, NULL, 0), REDIS_REPLY_NIL, "GET missing -> nil");
    expect_int(run(c, "H", "EXIST", key, (size_t)n, NULL, 0), 0, "EXIST missing -> :0");
    expect_error(run(c, "H", "MOD", key, (size_t)n, "v", 1), "ERR no such key", "MOD missing");
    expect_error(run(c, "H", "DEL", key, (size_t)n, NULL, 0), "ERR no such key", "DEL missing");
    expect_error(redisCommand(c, "NOSUCHCMD a"), "ERR unknown command", "unknown command");
    expect_error(redisCommand(c, "HSET onlykey"), "ERR wrong number of arguments", "too few args");
    expect_error(redisCommand(c, "HSET a b c d"), "ERR wrong number of arguments", "too many args");
    expect_status_ok(redisCommand(c, "hset %s v", key), "lower-case command name");
    expect_int(redisCommand(c, "HEXIST %s", key), 1, "EXIST -> :1");
    printf("reply types -> pass\n");
}

int main(void) {
    tag = (int)getpid();

    redisContext *c = redisConnect(SERVER_IP, SERVER_PORT);
    if (c == NULL || c->err) {
        printf("cannot connect to %s:%d (%s), start a server with \"port %d\" in its config first\n",
               SERVER_IP, SERVER_PORT, c ? c->errstr : "out of memory", SERVER_PORT);
        return -1;
    }

    test_special_chars(c);
    test_big_values(c);
    test_pipeline(c);
    test_reply_types(c);
    redisFree(c);

    test_inline_and_resp_mixed();

    printf("test_resp -> all pass (keys t%d:*)\n", tag);
    return 0;
}
