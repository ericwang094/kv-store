/*
 * Reactor network layer: epoll (level triggered) + non-blocking sockets.
 */
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "net/net.h"
#include "replication/repl.h"

#define MAX_CONN    1024
#define MAX_EVENTS  1024

static msg_handler kvs_handler;
static int         epfd = -1;
static int         repl_any_dirty; // some replica got data in this event batch (see repl_flush_dirty)

// only a connection that sent SYNC (master side) has one; NULL for everything else
struct repl_link {
    struct kvs_buf out;    // FULLSYNC header + snapshot, then the stream of write commands
    int             dirty; // got new data in this event batch, flush it at the end of the batch
};

/*
 * TCP is a byte stream: one recv may hold several commands, or only part of one.
 * in keeps the bytes that have not been handled yet; every recv appends to it, the handler
 * consumes the complete commands, and the rest (an incomplete one) waits for the next recv.
 * in grows as needed (a command with a big value), and is freed again once it is idle.
 *
 * A client connection is either reading or writing: while replies are waiting to
 * be sent it is not read (back-pressure), exactly like the proactor.
 */
struct conn_info {
    int fd;
    int events;           // what epoll is currently watching for this fd (0 = not registered)
    int close_after_send; // close the connection once everything is sent
    int is_master_link;   // replica process: this is the connection to the master (receive side)
                          // not the same as repl: repl != NULL marks, on the master, a connection to a replica (send side)

    struct kvs_buf in;    // received, not handled yet
    struct kvs_buf reply; // replies to send

    struct repl_link *repl; // malloc'ed on SYNC, freed in conn_close
};

static struct conn_info conn_list[MAX_CONN];

// ---- sockets / epoll ----

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return -1;
    }
    return 0;
}

static int r_init_server(const char *host_ip, unsigned short port) {
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        perror("socket");
        return -1;
    }

    // the port is fixed by the config: let a restarted server bind it while connections of the
    // previous run are still in TIME_WAIT (otherwise "Address already in use" for ~60 s)
    int reuse = 1;
    setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in servaddr;
    memset(&servaddr, 0, sizeof(servaddr));
    servaddr.sin_family = AF_INET;
    servaddr.sin_port   = htons(port);
    if (inet_pton(AF_INET, host_ip, &servaddr.sin_addr) != 1) {
        fprintf(stderr, "bad listen address '%s'\n", host_ip);
        close(sockfd);
        return -1;
    }

    if (bind(sockfd, (struct sockaddr *)&servaddr, sizeof(servaddr)) < 0) {
        fprintf(stderr, "bind %s:%d: %s\n", host_ip, port, strerror(errno));
        close(sockfd);
        return -1;
    }

    listen(sockfd, 10);
    set_nonblocking(sockfd);

    return sockfd;
}

// make epoll watch exactly `events` for this connection
static void conn_watch(struct conn_info *conn, int events) {
    if (conn->events == events) {
        return;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events  = events;
    ev.data.fd = conn->fd;

    int op = conn->events == 0 ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
    if (epoll_ctl(epfd, op, conn->fd, &ev) != 0) {
        perror("epoll_ctl");
    }
    conn->events = events;
}

// ---- connections ----

// conn_list is static (zeroed), so freeing the buffers here is always safe
static void conn_reset(struct conn_info *conn, int fd) {
    conn->fd               = fd;
    conn->events           = 0;
    conn->close_after_send = 0;
    conn->is_master_link   = 0;
    kvs_buf_free(&conn->in);
    kvs_buf_free(&conn->reply);
    conn->repl             = NULL;
}

static void conn_close(struct conn_info *conn) {
    if (conn->is_master_link) {
        printf("connection to master lost\n");
    }
    net_repl_detach(conn->fd);
    if (conn->events != 0) {
        epoll_ctl(epfd, EPOLL_CTL_DEL, conn->fd, NULL);
    }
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

/*
 * send as much as the socket takes right now.
 * 1 = everything sent, 0 = the socket is full (wait for EPOLLOUT), -1 = error.
 */
static int conn_flush(struct conn_info *conn) {
    struct kvs_buf *b;
    while ((b = conn_next_send(conn)) != NULL) {
        ssize_t n = send(conn->fd, b->data + b->off, kvs_buf_pending(b), MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            printf("send failed for fd: %d, %s\n", conn->fd, strerror(errno));
            return -1;
        }
        kvs_buf_consume(b, (size_t)n); // all sent: starts over, keeping its capacity
    }
    return 1;
}

/*
 * decide what epoll should watch, after any state change:
 *  - client with output waiting: only EPOLLOUT (don't read more until the replies are out)
 *  - client otherwise:           EPOLLIN
 *  - replica link:               EPOLLIN (to notice a disconnect) + EPOLLOUT while output waits
 *  - master link:                EPOLLIN
 */
static void conn_update_watch(struct conn_info *conn) {
    int has_output = conn_next_send(conn) != NULL;

    if (conn->repl != NULL) {
        conn_watch(conn, EPOLLIN | (has_output ? EPOLLOUT : 0));
    } else if (has_output) {
        conn_watch(conn, EPOLLOUT);
    } else {
        conn_watch(conn, EPOLLIN);
    }
}

// give back the memory of buffers a big value made large, once they are empty
static void conn_shrink(struct conn_info *conn) {
    kvs_buf_shrink(&conn->in, KVS_BUF_IDLE_MAX);
    kvs_buf_shrink(&conn->reply, KVS_BUF_IDLE_MAX);
}

/*
 * run the complete commands in `in` and send the replies.
 * Commands left because enough replies were already waiting run as soon as those have been
 * sent; if the socket fills up we stop and continue on EPOLLOUT.
 * Returns -1 if the connection was closed.
 */
static int process_conn(struct conn_info *conn) {
    while (1) {
        g_cur_fd = conn->fd;

        size_t consumed = 0;
        int    ret      = kvs_handler(kvs_buf_start(&conn->in), kvs_buf_pending(&conn->in),
                                      &conn->reply, &consumed);
        if (ret < 0) {
            conn_close(conn);
            return -1;
        }
        kvs_buf_consume(&conn->in, consumed); // keep the rest (an incomplete command)
        if (ret == 1) {
            conn->close_after_send = 1; // e.g. a protocol error: send the error, then close
        }

        int sent = conn_flush(conn);
        if (sent < 0) {
            conn_close(conn);
            return -1;
        }
        if (sent == 0) {
            break; // socket full: the rest goes out on EPOLLOUT
        }
        if (conn->close_after_send) {
            conn_close(conn);
            return -1;
        }

        if (conn->repl != NULL) {
            // SYNC turned this into a replica link: nothing it sends is a command any more
            kvs_buf_clear(&conn->in);
            break;
        }

        if (consumed == 0) {
            break; // nothing more to run until more bytes arrive
        }
    }

    conn_shrink(conn);
    conn_update_watch(conn);
    return 0;
}

/*
 * replica side: run the write commands the master streams to us.
 * They change the engine and the local AOF like any command, but nobody waits for
 * the replies, so they are dropped. kvs_handler stops early once enough replies have
 * piled up; with nothing to send we just call it again until only an incomplete command is left.
 */
static void run_master_stream(struct conn_info *conn) {
    g_cur_from_master = 1;
    while (1) {
        g_cur_fd = conn->fd;

        size_t consumed = 0;
        int    ret      = kvs_handler(kvs_buf_start(&conn->in), kvs_buf_pending(&conn->in),
                                      &conn->reply, &consumed);
        kvs_buf_clear(&conn->reply); // nobody waits for these replies
        if (ret != 0) {
            printf("bad data from master, closing the connection\n");
            g_cur_from_master = 0;
            conn_close(conn);
            return;
        }
        if (consumed == 0) {
            break; // only an incomplete command is left
        }
        kvs_buf_consume(&conn->in, consumed);
    }
    g_cur_from_master = 0;
    conn_shrink(conn);
}

// end of an event batch: send what the batch's writes queued to each replica
static void repl_flush_dirty(void) {
    if (!repl_any_dirty) {
        return;
    }
    repl_any_dirty = 0;

    for (int i = 0; i < MAX_CONN; i++) {
        struct conn_info *conn = &conn_list[i];
        if (conn->repl == NULL || !conn->repl->dirty) {
            continue;
        }
        conn->repl->dirty = 0;
        if (conn_flush(conn) < 0) {
            conn_close(conn); // only touches conn_list[i]: safe to keep scanning
            continue;
        }
        conn_update_watch(conn); // EPOLLOUT while something is left
    }
}

// ---- event callbacks ----

static void on_accept(int listenfd) {
    while (1) {
        int connfd = accept(listenfd, NULL, NULL);
        if (connfd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                printf("accept failed: %s\n", strerror(errno));
            }
            return;
        }
        if (connfd >= MAX_CONN) { // conn_list has no room
            close(connfd);
            continue;
        }

        set_nonblocking(connfd);
        conn_reset(&conn_list[connfd], connfd); // drop anything left by a previous fd
        conn_watch(&conn_list[connfd], EPOLLIN);
    }
}

static void on_readable(struct conn_info *conn) {
    if (conn->repl != NULL) {
        // a replica only receives from us: read and drop whatever it sends,
        // the point is to notice when it disconnects
        char drop[1024];
        int  n = recv(conn->fd, drop, sizeof(drop), 0);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            conn_close(conn);
        }
        return;
    }

    // room for at least KVS_RBUF_CHUNK more bytes (the buffer grows for a big command)
    char *space = kvs_buf_space(&conn->in, KVS_RBUF_CHUNK);
    if (space == NULL) {
        printf("fd %d: out of memory for its read buffer, closing it\n", conn->fd);
        conn_close(conn);
        return;
    }
    ssize_t n = recv(conn->fd, space, conn->in.cap - conn->in.len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return;
    }
    if (n <= 0) {
        conn_close(conn);
        return;
    }

    kvs_buf_commit(&conn->in, (size_t)n);

    if (conn->is_master_link) {
        // replica run this
        run_master_stream(conn);
        return;
    }

    process_conn(conn);
}

static void on_writable(struct conn_info *conn) {
    int sent = conn_flush(conn);
    if (sent < 0) {
        conn_close(conn);
        return;
    }
    if (sent == 0) {
        return; // still full, wait for the next EPOLLOUT
    }

    if (conn->close_after_send) {
        conn_close(conn);
        return;
    }

    if (conn->repl == NULL) {
        process_conn(conn); // run commands that were waiting for the replies to go out, then watch again
    } else {
        conn_update_watch(conn);
    }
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

// queue bytes to a replica; they go out when the connection is next flushed
int net_repl_append(int fd, const char *data, size_t len) {
    if (fd < 0 || fd >= MAX_CONN || conn_list[fd].repl == NULL || data == NULL) {
        return -1;
    }
    return kvs_buf_append(&conn_list[fd].repl->out, data, len);
}

/*
 * A connection is a replica exactly when repl != NULL, so scan conn_list instead of
 * keeping a separate list (1024 slots, ~1us). conn_close only changes the slot it
 * closes, so closing in the middle of the scan is fine.
 */
int net_repl_broadcast(const char *data, size_t len) {
    int queued = 0;
    for (int i = 0; i < MAX_CONN; i++) {
        struct conn_info *conn = &conn_list[i];
        if (conn->repl == NULL) {
            continue;
        }

        // checked before appending: one write bigger than the limit (a big value) still goes out
        struct kvs_buf *out = &conn->repl->out;
        if (kvs_buf_pending(out) > KVS_REPL_OUTBUF_MAX) {
            printf("replica fd %d is too far behind (%zu bytes unsent), disconnecting it\n",
                   conn->fd, kvs_buf_pending(out));
            conn_close(conn);
            continue;
        }
        if (kvs_buf_append(out, data, len) != 0) {
            printf("replica fd %d: out of memory, disconnecting it\n", conn->fd);
            conn_close(conn);
            continue;
        }
        conn->repl->dirty = 1;
        repl_any_dirty    = 1;
        queued++;
    }
    return queued;
}

// ---- main loop ----

int reactor_start(const char *host_ip, unsigned short port, msg_handler handler, int master_fd) {
    kvs_handler = handler;

    for (int i = 0; i < MAX_CONN; i++) {
        conn_reset(&conn_list[i], -1);
    }

    epfd = epoll_create1(0);
    if (epfd < 0) {
        perror("epoll_create1");
        return -1;
    }

    int listenfd = r_init_server(host_ip, port);
    if (listenfd < 0 || listenfd >= MAX_CONN) {
        return -1;
    }
    conn_list[listenfd].fd = listenfd;
    conn_watch(&conn_list[listenfd], EPOLLIN);

    if (master_fd >= 0 && master_fd < MAX_CONN) {
        // replica: the full sync is done, keep the connection to the master open
        set_nonblocking(master_fd);
        conn_reset(&conn_list[master_fd], master_fd);
        conn_list[master_fd].is_master_link = 1;
        conn_watch(&conn_list[master_fd], EPOLLIN);
    }

    struct epoll_event events[MAX_EVENTS];
    while (1) {
        int nready = epoll_wait(epfd, events, MAX_EVENTS, -1);
        if (nready < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("epoll_wait");
            return -1;
        }

        for (int i = 0; i < nready; i++) {
            int               fd   = events[i].data.fd;
            struct conn_info *conn = &conn_list[fd];

            if (fd == listenfd) {
                on_accept(listenfd);
                continue;
            }

            // a callback may close the connection: check it is still open before the next one
            if (events[i].events & (EPOLLIN | EPOLLERR | EPOLLHUP)) {
                if (conn->fd == fd && (conn->events & EPOLLIN)) {
                    on_readable(conn);
                }
            }
            if (events[i].events & (EPOLLOUT | EPOLLERR | EPOLLHUP)) {
                if (conn->fd == fd && (conn->events & EPOLLOUT)) {
                    on_writable(conn);
                }
            }
        }

        // one send per replica for all the writes of this batch (e.g. a whole pipeline)
        repl_flush_dirty();
    }
}

int net_start(const char *host_ip, unsigned short port, msg_handler handler, int master_fd) {
    return reactor_start(host_ip, port, handler, master_fd);
}
