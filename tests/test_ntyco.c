/*
 * test_ntyco: many connections at once, and connections that behave badly.
 *
 *   concurrent    100 clients at the same time, each with its own values (up to 900 KB), compared
 *                 byte by byte. NtyCo's coroutines share one stack, so a mistake there would mix
 *                 up or damage the data of different connections
 *   stalled       clients that do not read their replies must not block the others
 *   disconnects   clients that vanish in the middle of a command or of a reply
 *   too many      more connections than the server takes (MAX_CONN, 1024): it must keep working
 *
 * usage: test_ntyco <ip> <port>   (a master; needs max-value-size of at least 1m)
 * It only talks to the server over TCP, so it also runs against out/kvstore built with another network layer.
 * The protocol and replication are tested by test_resp and test_replication.
 */
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "net_util.h"

#define CLIENTS         100
#define GETS            8 // GETs sent in one go: their replies do not fit into the socket buffers
#define STALLED_CLIENTS 20
#define STALLED_CHECKED 2 // this many of them read everything in the end (slow with a small tcp_wmem)
#define RUDE_CLIENTS    50
#define MANY_CONNS      1100
#define WAIT_SEC        60
#define BIG_LEN         900000

static const char  *ip;
static int          port;
static int          tag; // the pid: keys of this run
static const char  *prefixes[] = {"A", "H", "RB", "S"};
static const size_t sizes[]    = {100, 5000, 70000, 300000, BIG_LEN, 0};
#define NUM_SIZES ((int)(sizeof(sizes) / sizeof(sizes[0])))

static void fail(const char *what, int id) {
    printf("==> FAILED -> %s (%d)\n", what, id);
    exit(1);
}

static int connect_server(void) {
    int fd = connect_tcp_server(ip, (unsigned short)port);
    if (fd < 0) {
        fail("connect", 0);
    }
    struct timeval tv = {WAIT_SEC, 0}; // many clients share one server: be patient
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

// bytes that depend on the client, the round and the position (no short period)
static void fill_value(char *buf, size_t len, int client, int round) {
    uint32_t x = 2463534242u ^ ((uint32_t)client * 7919u + (uint32_t)round * 104729u);
    for (size_t i = 0; i < len; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        buf[i] = (char)x;
    }
}

// send "<prefix><op> key [value]" as RESP; value NULL: no value
static void send_cmd(int fd, const char *prefix, const char *op, const char *key, const char *value, size_t vlen) {
    char head[256];
    int  n = snprintf(head, sizeof(head), "*%d\r\n$%zu\r\n%s%s\r\n$%zu\r\n%s\r\n", value != NULL ? 3 : 2,
                      strlen(prefix) + strlen(op), prefix, op, strlen(key), key);
    send_msg(fd, head, n);
    if (value != NULL) {
        n = snprintf(head, sizeof(head), "$%zu\r\n", vlen);
        send_msg(fd, head, n);
        send_msg(fd, value, (int)vlen);
        send_msg(fd, "\r\n", 2);
    }
}

static void expect_ok(int fd, const char *what, int id) {
    char r[8];
    if (recv_msg(fd, r, 5) != 5 || strcmp(r, "+OK\r\n") != 0) {
        fail(what, id);
    }
}

// expect value as a bulk reply; buf has room for it, the RESP framing and a '\0'
static void expect_bulk(int fd, const char *value, size_t vlen, char *buf, const char *what, int id) {
    char head[32];
    int  hlen  = snprintf(head, sizeof(head), "$%zu\r\n", vlen);
    int  total = hlen + (int)vlen + 2;
    if (recv_msg(fd, buf, total) != total || memcmp(buf, head, (size_t)hlen) != 0 ||
        memcmp(buf + hlen, value, vlen) != 0 || memcmp(buf + hlen + vlen, "\r\n", 2) != 0) {
        fail(what, id);
    }
}

// the server still answers a new client
static void expect_alive(const char *after) {
    int fd = connect_server();
    char key[64];
    snprintf(key, sizeof(key), "t%d:alive", tag);
    send_cmd(fd, "H", "SET", key, "1", 1);
    expect_ok(fd, after, 0);
    send_cmd(fd, "H", "DEL", key, NULL, 0);
    expect_ok(fd, after, 0);
    close(fd);
}

// ---- concurrent ----

static void *client_main(void *arg) {
    int   id    = (int)(intptr_t)arg;
    int   fd    = connect_server();
    char *value = malloc(BIG_LEN);
    char *buf   = malloc(BIG_LEN + 64);
    if (value == NULL || buf == NULL) {
        fail("malloc", id);
    }

    for (int round = 0; round < NUM_SIZES; round++) {
        const char *p = prefixes[(id + round) % 4];
        char        key[64];
        snprintf(key, sizeof(key), "t%d:c%d:%d", tag, id, round);

        fill_value(value, sizes[round], id, round);
        send_cmd(fd, p, "SET", key, value, sizes[round]);
        expect_ok(fd, "concurrent SET", id);

        fill_value(value, sizes[round], id, round + NUM_SIZES);
        send_cmd(fd, p, "MOD", key, value, sizes[round]);
        expect_ok(fd, "concurrent MOD", id);

        for (int i = 0; i < GETS; i++) {
            send_cmd(fd, p, "GET", key, NULL, 0);
        }
        usleep(20 * 1000); // let the replies fill the socket, so the server has to wait
        for (int i = 0; i < GETS; i++) {
            expect_bulk(fd, value, sizes[round], buf, "concurrent GET", id);
        }

        send_cmd(fd, p, "DEL", key, NULL, 0);
        expect_ok(fd, "concurrent DEL", id);
    }

    free(value);
    free(buf);
    close(fd);
    return NULL;
}

static void test_concurrent(void) {
    pthread_t threads[CLIENTS];
    for (int i = 0; i < CLIENTS; i++) {
        if (pthread_create(&threads[i], NULL, client_main, (void *)(intptr_t)i) != 0) {
            fail("pthread_create", i);
        }
    }
    for (int i = 0; i < CLIENTS; i++) {
        pthread_join(threads[i], NULL);
    }
    printf("%d clients at once, values up to %d bytes -> pass\n", CLIENTS, BIG_LEN);
}

// ---- badly behaved clients ----

static void test_stalled(const char *key, const char *value) {
    int fds[STALLED_CLIENTS];
    for (int i = 0; i < STALLED_CLIENTS; i++) {
        fds[i] = connect_server();
        for (int k = 0; k < GETS; k++) {
            send_cmd(fds[i], "H", "GET", key, NULL, 0);
        }
    }
    usleep(200 * 1000); // by now the server cannot send any more to them

    expect_alive("server blocked by clients that do not read");

    // once they read, they get everything
    char *buf = malloc(BIG_LEN + 64);
    if (buf == NULL) {
        fail("malloc", 0);
    }
    for (int i = 0; i < STALLED_CLIENTS; i++) {
        for (int k = 0; i < STALLED_CHECKED && k < GETS; k++) {
            expect_bulk(fds[i], value, BIG_LEN, buf, "stalled client's replies", i);
        }
        close(fds[i]);
    }
    free(buf);
    printf("%d clients that do not read -> pass\n", STALLED_CLIENTS);
}

static void test_disconnects(const char *key) {
    for (int i = 0; i < RUDE_CLIENTS; i++) {
        int fd = connect_server();
        if (i % 2 == 0) {
            // half a command
            const char *half = "*3\r\n$4\r\nHSET\r\n$3\r\nabc\r\n$900000\r\nonly a few bytes";
            send_msg(fd, half, (int)strlen(half));
        } else {
            // replies that the server is still sending
            for (int k = 0; k < GETS; k++) {
                send_cmd(fd, "H", "GET", key, NULL, 0);
            }
            usleep(5 * 1000);
        }
        close(fd); // with unread replies this is a reset, not a normal close
    }
    expect_alive("server after abrupt disconnects");
    printf("%d abrupt disconnects -> pass\n", RUDE_CLIENTS);
}

static void test_too_many(void) {
    static int fds[MANY_CONNS];
    for (int i = 0; i < MANY_CONNS; i++) {
        fds[i] = connect_server(); // the kernel accepts; the server closes the ones it has no room for
    }
    for (int i = 0; i < MANY_CONNS; i++) {
        close(fds[i]);
    }
    usleep(500 * 1000); // let it notice
    expect_alive("server after too many connections");
    printf("%d connections -> pass\n", MANY_CONNS);
}

int main(int argc, char *argv[]) {
    if (argc != 3) {
        printf("usage: %s <ip> <port>\n", argv[0]);
        return -1;
    }
    ip   = argv[1];
    port = atoi(argv[2]);
    tag  = (int)getpid();
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);

    test_concurrent();

    // one big value that the other tests read and change
    char key[64];
    snprintf(key, sizeof(key), "t%d:big", tag);
    char *value = malloc(BIG_LEN);
    if (value == NULL) {
        fail("malloc", 0);
    }
    fill_value(value, BIG_LEN, 0, 0);
    int fd = connect_server();
    send_cmd(fd, "H", "SET", key, value, BIG_LEN);
    expect_ok(fd, "SET", 0);

    test_stalled(key, value);
    test_disconnects(key);
    test_too_many();

    // the first connection was open all the time and still works
    send_cmd(fd, "H", "DEL", key, NULL, 0);
    expect_ok(fd, "DEL", 0);
    close(fd);
    free(value);
    printf("test_ntyco -> all pass\n");
    return 0;
}
