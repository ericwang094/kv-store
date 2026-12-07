/*
 * test_kvstore_write_50k: write 50,000 new key/value pairs to the server over the network,
 * spread over the four engines. Only writes; nothing is read back.
 *
 *   engine    count    keys (run with <c> = a)        values
 *   array     10,000   aarrk_1 .. aarrk_10000         aarrv_1 .. aarrv_10000
 *   hash      20,000   ahk_1   .. ahk_20000           ahv_1   .. ahv_20000
 *   rbtree    10,000   arbk_1  .. arbk_10000          arbv_1  .. arbv_10000
 *   skiplist  10,000   ask_1   .. ask_10000           asv_1   .. asv_10000
 *
 * usage: test_kvstore_write_50k <c>   (<c>: one character, put in front of every key and value)
 *   ./out/kvstore --config <a file with "port 9999"> &
 *   ./out/test_kvstore_write_50k a
 *   ./out/test_kvstore_write_50k b    # 50,000 more pairs, none of them clash with run "a"
 * One command at a time: send it, wait for its reply, then send the next.
 *
 * Every SET must reply OK. EXIST means a key is already there (this character was used
 * before on this server): the test stops at the first such key and says which one.
 * With "mempool-size 10m" + "mempool-block-size 32" the hash engine fills up first,
 * after about 5 runs with different characters.
 */
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "net_util.h"

#define SERVER_IP   "127.0.0.1"
#define SERVER_PORT 9999

struct engine_case {
    const char *name;
    const char *prefix;     // command prefix
    const char *key_prefix; // key i is <c><key_prefix><i>
    const char *val_prefix; // value i is <c><val_prefix><i>
    int         count;      // pairs written to this engine
};

static const struct engine_case cases[] = {
    {"array",    "A",  "arrk_", "arrv_", 10000},
    {"hash",     "H",  "hk_",   "hv_",   20000},
    {"rbtree",   "RB", "rbk_",  "rbv_",  10000},
    {"skiplist", "S",  "sk_",   "sv_",   10000},
};
#define NUM_ENGINES ((int)(sizeof(cases) / sizeof(cases[0])))

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

// SET entries 1..c->count of one engine, one command per round trip.
// testcase() exits with a message on the first reply that is not OK.
static void write_entries(int connfd, const struct engine_case *c, char ch) {
    char msg[128], label[64];

    for (int i = 1; i <= c->count; i++) {
        snprintf(msg, sizeof(msg), "%sSET %c%s%d %c%s%d\r\n", c->prefix, ch, c->key_prefix, i,
                 ch, c->val_prefix, i);
        snprintf(label, sizeof(label), "%s SET %c%s%d", c->name, ch, c->key_prefix, i);
        testcase(connfd, msg, "OK\r\n", label);
    }
}

void test_kvstore_write_50k(int connfd, char ch) {
    long total = 0;
    for (int e = 0; e < NUM_ENGINES; e++) {
        total += cases[e].count;
    }
    printf("test_kvstore_write_50k: %ld entries, prefix '%c'\n", total, ch);

    double t_begin = now_sec();
    for (int e = 0; e < NUM_ENGINES; e++) {
        printf("start writing %d entries to engine %s\n", cases[e].count, cases[e].name);
        fflush(stdout); // show it now even when stdout is a pipe or file
        double t = now_sec();
        write_entries(connfd, &cases[e], ch);
        printf("  %s: %d SET in %.2f s\n", cases[e].name, cases[e].count, now_sec() - t);
    }
    printf("test_kvstore_write_50k -> pass: %ld SET with prefix '%c' in %.2f s\n", total, ch,
           now_sec() - t_begin);
}

int main(int argc, char *argv[]) {
    if (argc != 2 || strlen(argv[1]) != 1) {
        fprintf(stderr, "usage: %s <c>   (<c>: one character, the prefix of every key and value)\n",
                argv[0]);
        return 1;
    }
    char ch = argv[1][0];

    int connfd = connect_tcp_server(SERVER_IP, SERVER_PORT);
    if (connfd < 0) {
        printf("cannot connect to %s:%d, start a server with \"port %d\" in its config first\n",
               SERVER_IP, SERVER_PORT, SERVER_PORT);
        return -1;
    }

    test_kvstore_write_50k(connfd, ch);

    close(connfd);
    return 0;
}
