/*
 * test_kvstore_read_50k: the read side of test_kvstore_write_50k. GETs the 50,000 pairs that
 * test_kvstore_write_50k <c> wrote and checks every value matches its key.
 *
 *   engine    count    keys (run with <c> = a)        expected values
 *   array     10,000   aarrk_1 .. aarrk_10000         aarrv_1 .. aarrv_10000
 *   hash      20,000   ahk_1   .. ahk_20000           ahv_1   .. ahv_20000
 *   rbtree    10,000   arbk_1  .. arbk_10000          arbv_1  .. arbv_10000
 *   skiplist  10,000   ask_1   .. ask_10000           asv_1   .. asv_10000
 *
 * usage: test_kvstore_read_50k <c>   (<c>: the same character given to test_kvstore_write_50k)
 *   ./out/kvstore --config <a file with "port 9999"> &
 *   ./out/test_kvstore_write_50k a
 *   ./out/test_kvstore_read_50k a     # also after a restart, to check persistence
 * One command at a time: send it, wait for its reply, then send the next.
 *
 * Stops at the first key whose reply is not its value (missing key or wrong value) and says
 * which one. Both tests share the key/value table in kvstore_50k_cases.h.
 */
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "net_util.h"
#include "kvstore_50k_cases.h"

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

// GET entries 1..c->count of one engine and check each value matches its key.
// testcase() exits with a message on the first mismatch.
static void read_entries(int connfd, const struct engine_case *c, char ch) {
    char msg[128], value[64], expect[80], label[64];

    for (int i = 1; i <= c->count; i++) {
        snprintf(msg, sizeof(msg), "%sGET %c%s%d\r\n", c->prefix, ch, c->key_prefix, i);
        // the RESP reply of a GET: $<length>\r\n<value>\r\n
        int vlen = snprintf(value, sizeof(value), "%c%s%d", ch, c->val_prefix, i);
        snprintf(expect, sizeof(expect), "$%d\r\n%s\r\n", vlen, value);
        snprintf(label, sizeof(label), "%s GET %c%s%d", c->name, ch, c->key_prefix, i);
        testcase(connfd, msg, expect, label);
    }
}

void test_kvstore_read_50k(int connfd, char ch) {
    long total = 0;
    for (int e = 0; e < NUM_ENGINES; e++) {
        total += cases[e].count;
    }
    printf("test_kvstore_read_50k: %ld entries, prefix '%c'\n", total, ch);

    double t_begin = now_sec();
    for (int e = 0; e < NUM_ENGINES; e++) {
        printf("start reading %d entries from engine %s\n", cases[e].count, cases[e].name);
        fflush(stdout); // show it now even when stdout is a pipe or file
        double t = now_sec();
        read_entries(connfd, &cases[e], ch);
        printf("  %s: %d GET matched in %.2f s\n", cases[e].name, cases[e].count, now_sec() - t);
    }
    printf("test_kvstore_read_50k -> pass: %ld GET with prefix '%c' matched in %.2f s\n", total,
           ch, now_sec() - t_begin);
}

int main(int argc, char *argv[]) {
    if (argc != 2 || strlen(argv[1]) != 1) {
        fprintf(stderr,
                "usage: %s <c>   (<c>: the one character given to test_kvstore_write_50k)\n",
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

    test_kvstore_read_50k(connfd, ch);

    close(connfd);
    return 0;
}
