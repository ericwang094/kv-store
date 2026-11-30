#include <liburing.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "kvstore.h"

#define EVENT_ACCEPT 0
#define EVENT_READ 1
#define EVENT_WRITE 2

#define ENTRIES_LENGTH 1024
#define MAX_CONN 1024

static msg_handler kvs_handler;

/*
 * TCP is a byte stream: one recv may hold several commands, or only part of one.
 * rbuf keeps the bytes that have not been handled yet (rlen of them); every recv
 * appends to it, the handler consumes the complete lines, and the rest (a partial
 * line) is moved to the front to wait for the next recv.
 *
 * Each connection has exactly one recv or send in flight at a time.
 */
struct conn_info {
    int  fd;
    int  event;
    int  rlen;                 // bytes in rbuf not handled yet
    int  wlen;                 // bytes of the current response
    int  woff;                 // bytes of the current response already sent
    int  close_after_send;     // close the connection once the response is sent
    char rbuf[KVS_RBUF_MAX + 1]; // +1 for the '\0' terminator
    char wbuffer[KVS_RESPONSE_MAX];
};

struct conn_info conn_list[MAX_CONN] = {0};

int p_init_server(unsigned short port) {

    int                sockfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in serveraddr;
    memset(&serveraddr, 0, sizeof(struct sockaddr_in));
    serveraddr.sin_family      = AF_INET;
    serveraddr.sin_addr.s_addr = htonl(INADDR_ANY);
    serveraddr.sin_port        = htons(port);

    if (-1 == bind(sockfd, (struct sockaddr *)&serveraddr, sizeof(struct sockaddr))) {
        perror("bind");
        return -1;
    }

    listen(sockfd, 10);

    return sockfd;
}

// receive into the free space after the bytes already kept in rbuf
static int set_event_recv(struct io_uring *ring, struct conn_info *conn) {

    struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
    if (sqe == NULL) {
        return -1; // queue is full
    }

    conn->event = EVENT_READ;

    io_uring_prep_recv(sqe, conn->fd, conn->rbuf + conn->rlen, KVS_RBUF_MAX - conn->rlen, 0);
    io_uring_sqe_set_data(sqe, conn);

    return 0;
}

// send the part of the response that has not been sent yet
static int set_event_send(struct io_uring *ring, struct conn_info *conn) {

    struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
    if (sqe == NULL) {
        return -1;
    }

    conn->event = EVENT_WRITE;

    io_uring_prep_send(sqe, conn->fd, conn->wbuffer + conn->woff, conn->wlen - conn->woff, 0);
    io_uring_sqe_set_data(sqe, conn);

    return 0;
}

int set_event_accept(struct io_uring *ring, int sockfd, struct sockaddr *addr, socklen_t *addrlen,
                     int flags) {

    struct io_uring_sqe *sqe = io_uring_get_sqe(ring);

    if (sqe == NULL) {
        return -1;
    }

    struct conn_info *conn = &conn_list[sockfd];
    conn->fd = sockfd;
    conn->event = EVENT_ACCEPT;

    io_uring_prep_accept(sqe, sockfd, addr, addrlen, flags);
    io_uring_sqe_set_data(sqe, conn);

    return 0;
}

static void conn_reset(struct conn_info *conn, int fd) {
    conn->fd               = fd;
    conn->rlen             = 0;
    conn->wlen             = 0;
    conn->woff             = 0;
    conn->close_after_send = 0;
}

static void conn_close(struct conn_info *conn) {
    close(conn->fd);
    conn_reset(conn, -1);
}

// run the complete lines in rbuf, then either send the replies or wait for more data
static void process_conn(struct io_uring *ring, struct conn_info *conn) {

    conn->rbuf[conn->rlen] = '\0';

    int consumed = 0;
    // n is total number of char that is written
    int n        = kvs_handler(conn->rbuf, conn->rlen, conn->wbuffer, &consumed);
    if (n < 0) {
        conn_close(conn);
        return;
    }

    // keep the unhandled bytes (a partial line, or lines waiting for response space)
    if (consumed > 0) {
        memmove(conn->rbuf, conn->rbuf + consumed, conn->rlen - consumed);
        conn->rlen -= consumed;
    }

    if (n > 0) {
        // after this send completes, process_conn runs again for any lines left in rbuf
        conn->wlen = n;
        conn->woff = 0;
        set_event_send(ring, conn);
        return;
    }

    if (conn->rlen == KVS_RBUF_MAX) {
        // buffer full and still no '\n': the line is too long to ever run
        conn->wlen             = snprintf(conn->wbuffer, KVS_RESPONSE_MAX, "ERROR\r\n");
        conn->woff             = 0;
        conn->close_after_send = 1;
        set_event_send(ring, conn);
        return;
    }

    set_event_recv(ring, conn);
}

int proactor_start(unsigned short port, msg_handler handler) {

    int sockfd  = p_init_server(port);
    kvs_handler = handler;

    struct io_uring_params params;
    memset(&params, 0, sizeof(params));

    struct io_uring ring;
    io_uring_queue_init_params(ENTRIES_LENGTH, &ring, &params);

    struct sockaddr_in clientaddr;
    socklen_t          len = sizeof(clientaddr);
    set_event_accept(&ring, sockfd, (struct sockaddr *)&clientaddr, &len, 0);

    while (1) {

        io_uring_submit(&ring);

        struct io_uring_cqe *cqe;
        io_uring_wait_cqe(&ring, &cqe);

        struct io_uring_cqe *cqes[128];
        int                  nready = io_uring_peek_batch_cqe(&ring, cqes, 128); // epoll_wait

        int i = 0;
        for (i = 0; i < nready; i++) {

            struct io_uring_cqe *entries = cqes[i];
            struct conn_info     *info = io_uring_cqe_get_data(entries);
            int ret = entries->res;

            if (info->event == EVENT_ACCEPT) {

                len = sizeof(clientaddr);
                set_event_accept(&ring, sockfd, (struct sockaddr *)&clientaddr, &len, 0);

                int connfd = ret;
                if (connfd < 0) {
                    printf("accept failed: %s\n", strerror(-connfd));
                    continue;
                }
                if (connfd >= MAX_CONN) { // conn_list 放不下
                    close(connfd);
                    continue;
                }

                conn_reset(&conn_list[connfd], connfd); // drop anything left by a previous fd
                set_event_recv(&ring, &conn_list[connfd]);

            } else if (info->event == EVENT_READ) {

                if (ret <= 0) {
                    conn_close(info);
                    continue;
                }

                info->rlen += ret;
                process_conn(&ring, info);

            } else if (info->event == EVENT_WRITE) {

                if (ret <= 0) {
                    printf("write failed for fd: %d, %s\n", info->fd, strerror(-ret));
                    conn_close(info);
                    continue;
                }

                info->woff += ret;
                if (info->woff < info->wlen) {
                    set_event_send(&ring, info); // partial send: send the rest
                } else if (info->close_after_send) {
                    conn_close(info);
                } else {
                    process_conn(&ring, info); // run lines that were waiting, or recv
                }
            }
        }

        io_uring_cq_advance(&ring, nready);
    }
}
