#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/time.h>
#include "time_util.h"
#include "mem_pool/mem_pool.h"


#define MAX_MSG_LENGTH      (64 * 1024)
#define RECV_TIMEOUT_SEC    2

int send_msg(int connfd, const char *msg, int length) {
    int sent = 0;
    while (sent < length) {
        int res = send(connfd, msg + sent, length - sent, 0);
        if (res < 0) {
            perror("send");
            exit(1);
        }
        sent += res;
    }

    return sent;
}

/*
 * The reply may also arrive in pieces (TCP is a byte stream), so keep reading
 * until `expect` bytes have arrived, the peer closes, or the timeout hits.
 * Returns the number of bytes read.
 */
int recv_msg(int connfd, char *msg, int expect) {
    int got = 0;
    while (got < expect) {
        int res = recv(connfd, msg + got, expect - got, 0);
        if (res < 0) {
            perror("recv");
            break;
        }
        if (res == 0) {
            break; // peer closed
        }
        got += res;
    }
    msg[got] = '\0';

    return got;
}

void testcase(int connfd, const char *msg, const char *pattern, const char *casename) {
    if (!msg || !pattern || !casename) {
        printf("missing param\n");
        return;
    }

    send_msg(connfd, msg, strlen(msg));

    static char result[MAX_MSG_LENGTH + 1];
    recv_msg(connfd, result, strlen(pattern));

    if (strcmp(result, pattern) != 0) {
        printf("==> FAILED -> %s, '%s' != '%s' \n", casename, result, pattern);
        exit(1);
    }
}

int connect_tcp_server(const char *ip, unsigned short port) {
    int connfd = socket(AF_INET, SOCK_STREAM, 0);

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(struct sockaddr_in));

    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = inet_addr(ip);
    server_addr.sin_port = htons(port);

    if (0 != connect(connfd, (struct sockaddr*)&server_addr, sizeof(struct sockaddr_in))) {
        perror("Connect Error\n");
        return -1;
    }

    // a missing reply fails the test instead of hanging forever
    struct timeval tv = {RECV_TIMEOUT_SEC, 0};
    setsockopt(connfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    return connfd;
}


void test_kv_store(int connfd, int num_cases) {

    int i = 0;

    struct timeval tv_begin;
    gettimeofday(&tv_begin, NULL);

    for (i = 0; i < num_cases; i++) {
        testcase(connfd, "SET Teacher King\r\n", "OK\r\n", "SET-Teacher");
        testcase(connfd, "GET Teacher\r\n", "King\r\n", "GET-Teacher");
        testcase(connfd, "MOD Teacher Darren\r\n", "OK\r\n", "MOD-Teacher");
        testcase(connfd, "GET Teacher\r\n", "Darren\r\n", "GET-Teacher");
        testcase(connfd, "EXIST Teacher\r\n", "EXIST\r\n", "GET-Teacher");
        testcase(connfd, "DEL Teacher\r\n", "OK\r\n", "DEL-Teacher");
        testcase(connfd, "GET Teacher\r\n", "NO EXIST\r\n", "GET-Teacher");
        testcase(connfd, "MOD Teacher KING\r\n", "NO EXIST\r\n", "MOD-Teacher");
        testcase(connfd, "EXIST Teacher\r\n", "NO EXIST\r\n", "GET-Teacher");
    }

    struct timeval tv_end;
    gettimeofday(&tv_end, NULL);

    int time_used = time_sub_ms(&tv_end, &tv_begin);
    if (time_used == 0) {
        time_used = 1;
    }

    printf("basic testcase -> time used: %d, qps: %d\n", time_used, 9 * num_cases * 1000 / time_used);

}

// keys used here are deleted at the end so the test can run again on the same server
void test_pipeline(int connfd) {

    // several commands in one send, one reply per command, in order
    testcase(connfd, "SET pa 1\r\nSET pb 2\r\nGET pa\r\nGET pb\r\nDEL pa\r\n",
             "OK\r\nOK\r\n1\r\n2\r\nOK\r\n", "pipeline-basic");

    // empty lines are skipped; a bare '\n' line ending works too
    testcase(connfd, "\r\n\nGET pb\n", "2\r\n", "pipeline-empty-line-and-lf");

    // wrong number of arguments / unknown command
    testcase(connfd, "SET pa\r\n", "ERROR\r\n", "pipeline-set-missing-value");
    testcase(connfd, "GET\r\n", "ERROR\r\n", "pipeline-get-missing-key");
    testcase(connfd, "SET pc 1\r\nFOO\r\nGET pc\r\n", "OK\r\nERROR\r\n1\r\n", "pipeline-mixed");

    // one command split across two sends: must store 123, not 12
    send_msg(connfd, "SET pk 12", strlen("SET pk 12"));
    usleep(100 * 1000);
    testcase(connfd, "3\r\n", "OK\r\n", "split-value");
    testcase(connfd, "GET pk\r\n", "123\r\n", "split-value-get");

    // a batch split in the middle of a line
    send_msg(connfd, "SET px 1\r\nSET py", strlen("SET px 1\r\nSET py"));
    usleep(100 * 1000);
    testcase(connfd, " 2\r\nGET py\r\n", "OK\r\nOK\r\n2\r\n", "split-batch");

    // a big batch: far more than the server's 4096-byte read buffer, and with
    // GET replies that don't fit in one response buffer either
    const int n = 1000;
    static char batch[MAX_MSG_LENGTH];
    static char expect[MAX_MSG_LENGTH];
    int blen = 0, elen = 0;
    for (int i = 0; i < n; i++) {
        blen += sprintf(batch + blen, "SET bk%d value-%d\r\n", i, i);
        elen += sprintf(expect + elen, "OK\r\n");
    }
    testcase(connfd, batch, expect, "big-batch-set");

    blen = elen = 0;
    for (int i = 0; i < n; i++) {
        blen += sprintf(batch + blen, "GET bk%d\r\n", i);
        elen += sprintf(expect + elen, "value-%d\r\n", i);
    }
    testcase(connfd, batch, expect, "big-batch-get");

    blen = elen = 0;
    for (int i = 0; i < n; i++) {
        blen += sprintf(batch + blen, "DEL bk%d\r\n", i);
        elen += sprintf(expect + elen, "OK\r\n");
    }
    testcase(connfd, batch, expect, "big-batch-del");

    testcase(connfd, "DEL pb\r\nDEL pc\r\nDEL pk\r\nDEL px\r\nDEL py\r\n",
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

    test_kv_store(connfd, 10000);
    test_pipeline(connfd);
    test_line_too_long(ip, port);

    close(connfd);
    return 0;
}
