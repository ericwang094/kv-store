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

// only a connection that sent SYNC (master side) has one; NULL for everything else
struct repl_link {
    struct kvs_buf out; // FULLSYNC header + snapshot
};

struct conn_info {
    int fd;
    int event;
    int close_after_send; // close the connection once everything is sent
    int is_master_link;   // replica process: this is the connection to the master (receive side)
                          // not the same as repl: repl != NULL marks, on the master, a connection to a replica (send side)

    struct kvs_buf  in;      // received, not handled yet
    struct kvs_buf  reply;   // replies to send
    struct kvs_buf *sending; // the buffer the send in flight belongs to

    struct repl_link *repl; // malloc'ed on SYNC, freed in conn_close
};

struct conn_info conn_list[MAX_CONN] = {0};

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

// receive into the free space after the bytes already kept in `in` (at least KVS_RBUF_CHUNK)
static int set_event_recv(struct io_uring *ring, struct conn_info *conn) {

    char *space = kvs_buf_space(&conn->in, KVS_RBUF_CHUNK);
    if (space == NULL) {
        return -1; // out of memory
    }

    struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
    if (sqe == NULL) {
        return -1; // queue is full
    }

    conn->event = EVENT_READ;

    io_uring_prep_recv(sqe, conn->fd, space, conn->in.cap - conn->in.len, 0);
    io_uring_sqe_set_data(sqe, conn);

    return 0;
}

// send the part of b that has not been sent yet
static int set_event_send(struct io_uring *ring, struct conn_info *conn, struct kvs_buf *b) {

    struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
    if (sqe == NULL) {
        return -1;
    }

    conn->event   = EVENT_WRITE;
    conn->sending = b;

    io_uring_prep_send(sqe, conn->fd, b->data + b->off, kvs_buf_pending(b), MSG_NOSIGNAL);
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

// conn_list is static (zeroed), so freeing the buffers here is always safe
static void conn_reset(struct conn_info *conn, int fd) {
    conn->fd               = fd;
    conn->close_after_send = 0;
    conn->is_master_link   = 0;
    kvs_buf_free(&conn->in);
    kvs_buf_free(&conn->reply);
    conn->sending          = NULL;
    conn->repl             = NULL;
}

static void conn_close(struct conn_info *conn) {
    net_repl_detach(conn->fd);
    close(conn->fd);
    conn_reset(conn, -1);
}

// what to send next: replies first, then the replication stream
static struct kvs_buf *conn_next_send(struct conn_info *conn) {
    if (kvs_buf_pending(&conn->reply) > 0) {
        return &conn->reply;
    }
    if (conn->repl != NULL && kvs_buf_pending(&conn->repl->out) > 0) {
        return &conn->repl->out;
    }
    return NULL;
}

// wait for more bytes; closes the connection if the recv cannot be queued
static void conn_recv(struct io_uring *ring, struct conn_info *conn) {
    // give back the memory of buffers a big value made large, once they are empty
    kvs_buf_shrink(&conn->in, KVS_BUF_IDLE_MAX);
    kvs_buf_shrink(&conn->reply, KVS_BUF_IDLE_MAX);
    if (set_event_recv(ring, conn) != 0) {
        printf("fd %d: cannot queue a recv, closing it\n", conn->fd);
        conn_close(conn);
    }
}

// run the complete commands in `in`, then either send what is pending or wait for more data
static void process_conn(struct io_uring *ring, struct conn_info *conn) {

    if (conn->repl != NULL) {
        // a replica only receives from us: whatever it sends is ignored, the recv
        // is only there to notice when it disconnects
        kvs_buf_clear(&conn->in);
        struct kvs_buf *b = conn_next_send(conn);
        if (b != NULL) {
            set_event_send(ring, conn, b);
        } else {
            conn_recv(ring, conn);
        }
        return;
    }

    g_cur_fd          = conn->fd;
    g_cur_from_master = conn->is_master_link;

    size_t consumed = 0;
    int    ret      = kvs_handler(kvs_buf_start(&conn->in), kvs_buf_pending(&conn->in), &conn->reply,
                                  &consumed);
    g_cur_from_master = 0;
    if (ret < 0) {
        conn_close(conn);
        return;
    }
    kvs_buf_consume(&conn->in, consumed); // keep the rest (an incomplete command)
    if (ret == 1) {
        conn->close_after_send = 1; // e.g. a protocol error: send the error, then close
    }
    if (conn->is_master_link) {
        kvs_buf_clear(&conn->reply); // the master does not wait for replies
    }

    // after this send completes, process_conn runs again for any commands left in `in`
    struct kvs_buf *b = conn_next_send(conn);
    if (b != NULL) {
        set_event_send(ring, conn, b);
        return;
    }
    if (conn->close_after_send) {
        conn_close(conn);
        return;
    }
    if (consumed > 0 && kvs_buf_pending(&conn->in) > 0) {
        process_conn(ring, conn); // more complete commands may be waiting (master link: no replies)
        return;
    }

    conn_recv(ring, conn);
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
    kvs_buf_free(&conn_list[fd].repl->out);
    free(conn_list[fd].repl);
    conn_list[fd].repl = NULL;
}

int net_repl_append(int fd, const char *data, size_t len) {
    if (fd < 0 || fd >= MAX_CONN || conn_list[fd].repl == NULL || data == NULL) {
        return -1;
    }
    return kvs_buf_append(&conn_list[fd].repl->out, data, len);
}

// incremental replication is reactor only: appending here while a send of out is in
// flight would realloc the buffer under io_uring. Full sync still works.
int net_repl_broadcast(const char *data, size_t len) {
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
        conn_recv(&ring, &conn_list[master_fd]);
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
                conn_recv(&ring, &conn_list[connfd]);

            } else if (info->event == EVENT_READ) {

                if (ret <= 0) {
                    if (info->is_master_link) {
                        printf("connection to master lost\n");
                    }
                    conn_close(info);
                    continue;
                }

                kvs_buf_commit(&info->in, (size_t)ret);
                process_conn(&ring, info);

            } else if (info->event == EVENT_WRITE) {

                if (ret <= 0) {
                    printf("write failed for fd: %d, %s\n", info->fd, strerror(-ret));
                    conn_close(info);
                    continue;
                }

                struct kvs_buf *b = info->sending;
                kvs_buf_consume(b, (size_t)ret); // all sent: starts over, keeping its capacity
                if (kvs_buf_pending(b) > 0) {
                    set_event_send(&ring, info, b); // partial send: send the rest
                    continue;
                }

                struct kvs_buf *next = conn_next_send(info);
                if (next != NULL) {
                    set_event_send(&ring, info, next);
                } else if (info->close_after_send) {
                    conn_close(info);
                } else {
                    process_conn(&ring, info); // run commands that were waiting, or recv
                }
            }
        }

        io_uring_cq_advance(&ring, nready);
    }
}

int net_start(const char *host_ip, unsigned short port, msg_handler handler, int master_fd) {
    return proactor_start(host_ip, port, handler, master_fd);
}
