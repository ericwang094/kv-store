#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>

#include "net_util.h"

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
