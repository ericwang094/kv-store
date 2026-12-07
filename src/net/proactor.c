#include <liburing.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "net/net.h"

#define EVENT_ACCEPT 0
#define EVENT_READ 1
#define EVENT_WRITE 2

#define ENTRIES_LENGTH 1024
#define MAX_CONN 1024

static msg_handler kvs_handler;

/*
 * Bytes waiting to be sent, plus how far the sending has got.
 * Plain replies and the replication stream share one send path through this.
 *
 * data points either at a fixed array (cap == 0: never realloc'ed or freed)
 * or at a heap buffer (cap > 0, or data == NULL before the first append).
 */
struct send_buf {
    char *data;
    int   len; // bytes to send in total
    int   off; // bytes already sent
    int   cap; // heap capacity; 0 for a fixed array
};

// only a connection that sent SYNC (master side) has one; NULL for everything else
struct repl_link {
    struct send_buf out; // FULLSYNC header + snapshot; stage 2 appends the write stream
};

/*
 * TCP is a byte stream: one recv may hold several commands, or only part of one.
 * rbuf keeps the bytes that have not been handled yet (rlen of them); every recv
 * appends to it, the handler consumes the complete lines, and the rest (a partial
 * line) is moved to the front to wait for the next recv.
 *
 * Each connection has exactly one recv or send in flight at a time.
 */
struct conn_info {
    int fd;
    int event;
    int close_after_send; // close the connection once everything is sent
    int is_master_link;   // replica process: this is the connection to the master (receive side)
                          // not the same as repl: repl != NULL marks, on the master, a connection to a replica (send side)

    int  rlen;                   // bytes in rbuf not handled yet
    char rbuf[KVS_RBUF_MAX + 1]; // +1 for the '\0' terminator

    struct send_buf  reply;   // reply.data points at wbuffer, cap = 0
    struct send_buf *sending; // the buffer the send in flight belongs to
    char             wbuffer[KVS_RESPONSE_MAX];

    struct repl_link *repl; // malloc'ed on SYNC, freed in conn_close
};

struct conn_info conn_list[MAX_CONN] = {0};

// ---- send_buf ----

static int send_buf_pending(const struct send_buf *b) {
    return b->len - b->off;
}

// append to a heap send_buf, growing it as needed. 0 ok, -1 on error.
// NOTE: realloc may move data, so never append while a send from this buffer is in flight
// (stage 2 must queue writes elsewhere in that case).
static int send_buf_append(struct send_buf *b, const char *data, int len) {
    if (b->data != NULL && b->cap == 0) {
        return -1; // fixed array, cannot grow
    }

    if (b->off == b->len) {
        b->off = b->len = 0; // everything sent: reuse from the start
    }

    if (b->len + len > b->cap) {
        int cap = b->cap > 0 ? b->cap : 4096;
        while (cap < b->len + len) {
            cap *= 2;
        }
        char *p = realloc(b->data, cap);
        if (p == NULL) {
            return -1;
        }
        b->data = p;
        b->cap  = cap;
    }

    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

static void send_buf_free(struct send_buf *b) {
    if (b->cap > 0) {
        free(b->data);
    }
    b->data = NULL;
    b->len = b->off = b->cap = 0;
}

// ---- io_uring requests ----

int p_init_server(const char *host_ip, unsigned short port) {

    int                sockfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in serveraddr;

    // the port is fixed by the config: let a restarted server bind it while connections of the
    // previous run are still in TIME_WAIT (otherwise "Address already in use" for ~60 s)
    int reuse = 1;
    setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    memset(&serveraddr, 0, sizeof(struct sockaddr_in));
    serveraddr.sin_family = AF_INET;
    serveraddr.sin_port   = htons(port);
    if (inet_pton(AF_INET, host_ip, &serveraddr.sin_addr) != 1) {
        fprintf(stderr, "bad listen address '%s'\n", host_ip);
        close(sockfd);
        return -1;
    }

    if (-1 == bind(sockfd, (struct sockaddr *)&serveraddr, sizeof(struct sockaddr))) {
        fprintf(stderr, "bind %s:%d: %s\n", host_ip, port, strerror(errno));
        close(sockfd);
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

// send the part of b that has not been sent yet
static int set_event_send(struct io_uring *ring, struct conn_info *conn, struct send_buf *b) {

    struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
    if (sqe == NULL) {
        return -1;
    }

    conn->event   = EVENT_WRITE;
    conn->sending = b;

    io_uring_prep_send(sqe, conn->fd, b->data + b->off, send_buf_pending(b), MSG_NOSIGNAL);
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

// ---- connections ----

static void conn_reset(struct conn_info *conn, int fd) {
    conn->fd               = fd;
    conn->rlen             = 0;
    conn->close_after_send = 0;
    conn->is_master_link   = 0;
    conn->reply.data       = conn->wbuffer;
    conn->reply.len        = 0;
    conn->reply.off        = 0;
    conn->reply.cap        = 0;
    conn->sending          = NULL;
    conn->repl             = NULL;
}

static void conn_close(struct conn_info *conn) {
    net_repl_detach(conn->fd);
    close(conn->fd);
    conn_reset(conn, -1);
}

// what to send next: replies first, then the replication stream
static struct send_buf *conn_next_send(struct conn_info *conn) {
    if (send_buf_pending(&conn->reply) > 0) {
        return &conn->reply;
    }
    if (conn->repl != NULL && send_buf_pending(&conn->repl->out) > 0) {
        return &conn->repl->out;
    }
    return NULL;
}

// run the complete lines in rbuf, then either send what is pending or wait for more data
static void process_conn(struct io_uring *ring, struct conn_info *conn) {

    if (conn->repl != NULL) {
        // a replica only receives from us: whatever it sends is ignored, the recv
        // is only there to notice when it disconnects
        conn->rlen = 0;
        struct send_buf *b = conn_next_send(conn);
        if (b != NULL) {
            set_event_send(ring, conn, b);
        } else {
            set_event_recv(ring, conn);
        }
        return;
    }

    conn->rbuf[conn->rlen] = '\0';

    g_cur_fd = conn->fd;

    int consumed = 0;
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
        conn->reply.len = n;
        conn->reply.off = 0;
    }

    // after this send completes, process_conn runs again for any lines left in rbuf
    struct send_buf *b = conn_next_send(conn);
    if (b != NULL) {
        set_event_send(ring, conn, b);
        return;
    }

    if (conn->rlen == KVS_RBUF_MAX) {
        // buffer full and still no '\n': the line is too long to ever run
        conn->reply.len        = snprintf(conn->wbuffer, KVS_RESPONSE_MAX, "ERROR\r\n");
        conn->reply.off        = 0;
        conn->close_after_send = 1;
        set_event_send(ring, conn, &conn->reply);
        return;
    }

    set_event_recv(ring, conn);
}

// ---- used by the replication module ----

int net_repl_attach(int fd) {
    if (fd < 0 || fd >= MAX_CONN || conn_list[fd].fd != fd || conn_list[fd].repl != NULL) {
        return -1;
    }

    struct repl_link *repl = calloc(1, sizeof(*repl));
    if (repl == NULL) {
        return -1;
    }
    conn_list[fd].repl = repl;
    return 0;
}

void net_repl_detach(int fd) {
    if (fd < 0 || fd >= MAX_CONN || conn_list[fd].repl == NULL) {
        return;
    }
    send_buf_free(&conn_list[fd].repl->out);
    free(conn_list[fd].repl);
    conn_list[fd].repl = NULL;
}

int net_repl_append(int fd, const char *data, int len) {
    if (fd < 0 || fd >= MAX_CONN || conn_list[fd].repl == NULL || data == NULL || len < 0) {
        return -1;
    }
    return send_buf_append(&conn_list[fd].repl->out, data, len);
}

// incremental replication is reactor only: appending here while a send of out is in
// flight would realloc the buffer under io_uring. Full sync still works.
int net_repl_broadcast(const char *data, int len) {
    (void)data;
    (void)len;

    static int warned = 0;
    for (int i = 0; i < MAX_CONN; i++) {
        if (conn_list[i].repl != NULL) {
            if (!warned) {
                printf("proactor: incremental replication is not supported, use NET_SRC=src/net/reactor.c\n");
                warned = 1;
            }
            return -1;
        }
    }
    return 0; // no replicas: nothing to do
}

int proactor_start(const char *host_ip, unsigned short port, msg_handler handler, int master_fd) {

    int sockfd  = p_init_server(host_ip, port);
    if (sockfd < 0) {
        return -1;
    }
    kvs_handler = handler;

    struct io_uring_params params;
    memset(&params, 0, sizeof(params));

    struct io_uring ring;
    io_uring_queue_init_params(ENTRIES_LENGTH, &ring, &params);

    struct sockaddr_in clientaddr;
    socklen_t          len = sizeof(clientaddr);
    set_event_accept(&ring, sockfd, (struct sockaddr *)&clientaddr, &len, 0);

    if (master_fd >= 0 && master_fd < MAX_CONN) {
        // replica: the full sync is done, keep the connection to the master open
        conn_reset(&conn_list[master_fd], master_fd);
        conn_list[master_fd].is_master_link = 1;
        set_event_recv(&ring, &conn_list[master_fd]);
    }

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
                    if (info->is_master_link) {
                        printf("connection to master lost\n");
                    }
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

                struct send_buf *b = info->sending;
                b->off += ret;
                if (send_buf_pending(b) > 0) {
                    set_event_send(&ring, info, b); // partial send: send the rest
                    continue;
                }
                b->len = b->off = 0; // all sent; a heap buffer keeps its capacity for reuse

                struct send_buf *next = conn_next_send(info);
                if (next != NULL) {
                    set_event_send(&ring, info, next);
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

int net_start(const char *host_ip, unsigned short port, msg_handler handler, int master_fd) {
    return proactor_start(host_ip, port, handler, master_fd);
}
