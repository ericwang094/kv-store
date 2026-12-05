#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include "time_util.h"
#include "mem_pool/mem_pool.h"


#include "net_util.h"

// the four engines and the command prefix that picks each one
static const char *prefixes[] = {"A", "H", "RB", "S"};
#define NUM_ENGINES ((int)(sizeof(prefixes) / sizeof(prefixes[0])))

// run one command of engine prefix p: cmd is the part after the prefix, e.g. "SET k v\r\n"
static void ptestcase(int connfd, const char *p, const char *cmd, const char *expect, const char *name) {
    char msg[256], label[64];
    snprintf(msg, sizeof(msg), "%s%s", p, cmd);
    snprintf(label, sizeof(label), "%s%s", p, name);
    testcase(connfd, msg, expect, label);
}

// the same set / get / mod / exist / del sequence on every engine
void test_kv_store(int connfd, int num_cases) {

    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);

    for (int e = 0; e < NUM_ENGINES; e++) {
        const char *p = prefixes[e];
        for (int i = 0; i < num_cases; i++) {
            ptestcase(connfd, p, "SET Teacher King\r\n", "OK\r\n", "SET-Teacher");
            ptestcase(connfd, p, "GET Teacher\r\n", "King\r\n", "GET-Teacher");
            ptestcase(connfd, p, "MOD Teacher Darren\r\n", "OK\r\n", "MOD-Teacher");
            ptestcase(connfd, p, "GET Teacher\r\n", "Darren\r\n", "GET-Teacher");
            ptestcase(connfd, p, "EXIST Teacher\r\n", "EXIST\r\n", "EXIST-Teacher");
            ptestcase(connfd, p, "DEL Teacher\r\n", "OK\r\n", "DEL-Teacher");
            ptestcase(connfd, p, "GET Teacher\r\n", "NO EXIST\r\n", "GET-Teacher");
            ptestcase(connfd, p, "MOD Teacher KING\r\n", "NO EXIST\r\n", "MOD-Teacher");
            ptestcase(connfd, p, "DEL Teacher\r\n", "NO EXIST\r\n", "DEL-Teacher");
            ptestcase(connfd, p, "EXIST Teacher\r\n", "NO EXIST\r\n", "EXIST-Teacher");
        }
    }

    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);

    int time_used = time_sub_ms(&tv_end, &tv_begin);
    if (time_used == 0) {
        time_used = 1;
    }

    printf("basic testcase (%d engines) -> time used: %d, qps: %d\n", NUM_ENGINES, time_used,
           10 * num_cases * NUM_ENGINES * 1000 / time_used);
}

// engines are separate key spaces; the old commands without a prefix are gone
void test_engines(int connfd) {
    // DEL on an empty engine is NO EXIST (the array engine used to answer OK)
    for (int e = 0; e < NUM_ENGINES; e++) {
        ptestcase(connfd, prefixes[e], "DEL ek\r\n", "NO EXIST\r\n", "DEL-empty");
    }

    testcase(connfd, "ASET ek a\r\nHSET ek h\r\nRBSET ek rb\r\nSSET ek s\r\n",
             "OK\r\nOK\r\nOK\r\nOK\r\n", "engines-set-same-key");
    testcase(connfd, "AGET ek\r\nHGET ek\r\nRBGET ek\r\nSGET ek\r\n",
             "a\r\nh\r\nrb\r\ns\r\n", "engines-separate-values");

    // a change in one engine leaves the others alone
    testcase(connfd, "HDEL ek\r\nAGET ek\r\nHEXIST ek\r\nRBMOD ek rb2\r\nSGET ek\r\nRBGET ek\r\n",
             "OK\r\na\r\nNO EXIST\r\nOK\r\ns\r\nrb2\r\n", "engines-independent");

    // the commands without a prefix no longer exist
    testcase(connfd, "SET ek 1\r\nGET ek\r\nDEL ek\r\nMOD ek 1\r\nEXIST ek\r\n",
             "ERROR\r\nERROR\r\nERROR\r\nERROR\r\nERROR\r\n", "old-commands-error");

    testcase(connfd, "ADEL ek\r\nRBDEL ek\r\nSDEL ek\r\n", "OK\r\nOK\r\nOK\r\n", "engines-cleanup");

    printf("engines testcase -> pass\n");
}

// keys used here are deleted at the end so the test can run again on the same server
void test_pipeline(int connfd) {

    // several commands in one send, one reply per command, in order
    testcase(connfd, "HSET pa 1\r\nHSET pb 2\r\nHGET pa\r\nHGET pb\r\nHDEL pa\r\n",
             "OK\r\nOK\r\n1\r\n2\r\nOK\r\n", "pipeline-basic");

    // empty lines are skipped; a bare '\n' line ending works too
    testcase(connfd, "\r\n\nHGET pb\n", "2\r\n", "pipeline-empty-line-and-lf");

    // wrong number of arguments / unknown command
    testcase(connfd, "HSET pa\r\n", "ERROR\r\n", "pipeline-set-missing-value");
    testcase(connfd, "HGET\r\n", "ERROR\r\n", "pipeline-get-missing-key");
    testcase(connfd, "HSET pc 1\r\nFOO\r\nHGET pc\r\n", "OK\r\nERROR\r\n1\r\n", "pipeline-mixed");

    // one command split across two sends: must store 123, not 12
    send_msg(connfd, "HSET pk 12", strlen("HSET pk 12"));
    usleep(100 * 1000);
    testcase(connfd, "3\r\n", "OK\r\n", "split-value");
    testcase(connfd, "HGET pk\r\n", "123\r\n", "split-value-get");

    // a batch split in the middle of a line
    send_msg(connfd, "HSET px 1\r\nHSET py", strlen("HSET px 1\r\nHSET py"));
    usleep(100 * 1000);
    testcase(connfd, " 2\r\nHGET py\r\n", "OK\r\nOK\r\n2\r\n", "split-batch");

    // a big batch: far more than the server's 4096-byte read buffer, and with
    // GET replies that don't fit in one response buffer either
    const int n = 1000;
    static char batch[MAX_MSG_LENGTH];
    static char expect[MAX_MSG_LENGTH];
    int blen = 0, elen = 0;
    for (int i = 0; i < n; i++) {
        blen += sprintf(batch + blen, "HSET bk%d value-%d\r\n", i, i);
        elen += sprintf(expect + elen, "OK\r\n");
    }
    testcase(connfd, batch, expect, "big-batch-set");

    blen = elen = 0;
    for (int i = 0; i < n; i++) {
        blen += sprintf(batch + blen, "HGET bk%d\r\n", i);
        elen += sprintf(expect + elen, "value-%d\r\n", i);
    }
    testcase(connfd, batch, expect, "big-batch-get");

    blen = elen = 0;
    for (int i = 0; i < n; i++) {
        blen += sprintf(batch + blen, "HDEL bk%d\r\n", i);
        elen += sprintf(expect + elen, "OK\r\n");
    }
    testcase(connfd, batch, expect, "big-batch-del");

    testcase(connfd, "HDEL pb\r\nHDEL pc\r\nHDEL pk\r\nHDEL px\r\nHDEL py\r\n",
             "OK\r\nOK\r\nOK\r\nOK\r\nOK\r\n", "pipeline-cleanup");

    printf("pipeline testcase -> pass\n");
}

// a line longer than the server's read buffer: ERROR, then the server closes the connection
void test_line_too_long(const char *ip, unsigned short port) {
    int connfd = connect_tcp_server(ip, port);
    if (connfd < 0) {
        exit(1);
    }

    // exactly the server's buffer size (KVS_RBUF_MAX): if the server closed with unread
    // bytes left in the socket, the kernel would send RST and could drop the ERROR reply
    static char longline[4096];
    memset(longline, 'a', sizeof(longline));
    send_msg(connfd, longline, sizeof(longline));

    char result[64];
    recv_msg(connfd, result, strlen("ERROR\r\n"));
    if (strcmp(result, "ERROR\r\n") != 0) {
        printf("==> FAILED -> line-too-long, '%s' != 'ERROR\\r\\n'\n", result);
        exit(1);
    }

    if (recv(connfd, result, sizeof(result), 0) != 0) {
        printf("==> FAILED -> line-too-long, connection not closed\n");
        exit(1);
    }

    close(connfd);
    printf("line-too-long testcase -> pass\n");
}

int main(int argc, char *argv[]) {
    if (argc != 3) {
        printf("arg error\n");
        return -1;
    }

    char *ip = argv[1];
    int port = atoi(argv[2]);
    int connfd = connect_tcp_server(ip, port);
    if (connfd < 0) {
        return -1;
    }

    test_kv_store(connfd, 2500);
    test_engines(connfd);
    test_pipeline(connfd);
    test_line_too_long(ip, port);

    close(connfd);
    return 0;
}
