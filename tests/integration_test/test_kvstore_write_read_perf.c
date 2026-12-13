/*
 * test_kvstore_write_read: store 50,000 key/value pairs in each of the four engines over
 * the network (200,000 in total), read every one back, check it matches, and report QPS.
 *
 *   engine    command   keys                    values
 *   array     ASET/AGET arrk_1 .. arrk_50000   arrv_1 .. arrv_50000
 *   hash      HSET/HGET hk_1   .. hk_50000     hv_1   .. hv_50000
 *   rbtree    RBSET/... rbk_1  .. rbk_50000    rbv_1  .. rbv_50000
 *   skiplist  SSET/SGET sk_1   .. sk_50000     sv_1   .. sv_50000
 *
 * usage: test_kvstore_write_read  (no arguments; the server must listen on SERVER_IP:SERVER_PORT)
 *   ./out/kvstore --config <a file with "port 9999"> &
 *   ./out/test_kvstore_write_read
 * One command at a time: send it, wait for its reply, then send the next.
 *
 * Needs a server with none of these keys (a fresh one): a SET of an existing key replies
 * "-ERR key exists".
 * The array engine holds at most block_count / 2 keys of its pool, so it needs at least
 * 100,000 pool blocks: "mempool-size 10m" + "mempool-block-size 32" (327,680 blocks) works,
 * the old 10m + 128 (81,920 blocks) does not.
 */
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "net_util.h"

#define SERVER_IP          "127.0.0.1"
#define SERVER_PORT        9000
#define ENTRIES_PER_ENGINE 20000

struct engine_case {
    const char *name;
    const char *prefix;     // command prefix
    const char *key_prefix; // key i is <key_prefix><i>
    const char *val_prefix;
};

static const struct engine_case cases[] = {
    {"array",    "A",  "arrk_", "arrv_"},
    {"hash",     "H",  "hk_",   "hv_"},
    {"rbtree",   "RB", "rbk_",  "rbv_"},
    {"skiplist", "S",  "sk_",   "sv_"},
};
#define NUM_ENGINES ((int)(sizeof(cases) / sizeof(cases[0])))

struct engine_result {
    double write_sec;
    double read_sec;
};

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

static double qps(long ops, double sec) {
    return sec > 0 ? ops / sec : 0;
}

// SET entries 1..ENTRIES_PER_ENGINE of one engine, one command per round trip.
// testcase() exits with a message on the first reply that is not OK.
static void write_entries(int connfd, const struct engine_case *c) {
    char msg[128], label[64];

    for (int i = 1; i <= ENTRIES_PER_ENGINE; i++) {
        snprintf(msg, sizeof(msg), "%sSET %s%d %s%d\r\n", c->prefix, c->key_prefix, i,
                 c->val_prefix, i);
        snprintf(label, sizeof(label), "%s SET %s%d", c->name, c->key_prefix, i);
        testcase(connfd, msg, "+OK\r\n", label);
    }
}

// GET entries 1..ENTRIES_PER_ENGINE of one engine and check each value matches its key.
// testcase() exits with a message on the first mismatch.
static void read_entries(int connfd, const struct engine_case *c) {
    char msg[128], value[64], expect[80], label[64];

    for (int i = 1; i <= ENTRIES_PER_ENGINE; i++) {
        snprintf(msg, sizeof(msg), "%sGET %s%d\r\n", c->prefix, c->key_prefix, i);
        // the RESP reply of a GET: $<length>\r\n<value>\r\n
        int vlen = snprintf(value, sizeof(value), "%s%d", c->val_prefix, i);
        snprintf(expect, sizeof(expect), "$%d\r\n%s\r\n", vlen, value);
        snprintf(label, sizeof(label), "%s GET %s%d", c->name, c->key_prefix, i);
        testcase(connfd, msg, expect, label);
    }
}

void test_kvstore_write_read(int connfd) {
    struct engine_result res[NUM_ENGINES];

    printf("test_kvstore_write_read: %d entries x %d engines\n", ENTRIES_PER_ENGINE, NUM_ENGINES);

    // all writes first, then all reads: every key is read back only after all four engines
    // hold their data, so one engine overwriting another's keys would show up
    double t_begin = now_sec();
    for (int e = 0; e < NUM_ENGINES; e++) {
        printf("start writing %d entries to engine %s\n", ENTRIES_PER_ENGINE, cases[e].name);
        fflush(stdout); // show it now even when stdout is a pipe or file
        double t = now_sec();
        write_entries(connfd, &cases[e]);
        res[e].write_sec = now_sec() - t;
    }
    for (int e = 0; e < NUM_ENGINES; e++) {
        printf("start reading %d entries from engine %s\n", ENTRIES_PER_ENGINE, cases[e].name);
        fflush(stdout);
        double t = now_sec();
        read_entries(connfd, &cases[e]);
        res[e].read_sec = now_sec() - t;
    }
    double total_sec = now_sec() - t_begin;

    long   n = ENTRIES_PER_ENGINE;
    double w_sum = 0, r_sum = 0;
    printf("%-9s %12s %12s %12s\n", "engine", "SET qps", "GET qps", "total qps");
    for (int e = 0; e < NUM_ENGINES; e++) {
        printf("%-9s %12.0f %12.0f %12.0f\n", cases[e].name, qps(n, res[e].write_sec),
               qps(n, res[e].read_sec), qps(2 * n, res[e].write_sec + res[e].read_sec));
        w_sum += res[e].write_sec;
        r_sum += res[e].read_sec;
    }
    long all = n * NUM_ENGINES;
    printf("%-9s %12.0f %12.0f %12.0f\n", "kvstore", qps(all, w_sum), qps(all, r_sum),
           qps(2 * all, total_sec));
    printf("test_kvstore_write_read -> pass: %ld SET + %ld GET matched in %.2f s\n", all, all,
           total_sec);
}

int main(void) {
    int connfd = connect_tcp_server(SERVER_IP, SERVER_PORT);
    if (connfd < 0) {
        printf("cannot connect to %s:%d, start a server with \"port %d\" in its config first\n",
               SERVER_IP, SERVER_PORT, SERVER_PORT);
        return -1;
    }

    test_kvstore_write_read(connfd);

    close(connfd);
    return 0;
}
