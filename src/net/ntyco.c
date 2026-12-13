/*
 * NtyCo network layer: one coroutine per connection, all in one thread.
 *
 * Every coroutine runs on the same stack: when it gives way, NtyCo copies its part of the stack
 * to the heap and copies it back later. So, in this file:
 *   - memory that anyone else uses while a coroutine waits must be on the heap or static, never a
 *     local variable
 *   - only one coroutine may wait on an fd (NtyCo asserts it); a second one needs a dup()
 *   - only its own coroutine closes a connection; others shutdown() it, which wakes the owner
 *   - never read() / write() a regular file in a coroutine: NtyCo replaces these functions and
 *     waits with epoll, which does not support regular files (fopen / fread are fine)
 * NtyCo also replaces recv / send / accept: in a coroutine they let the others run while they
 * wait. They are called directly below, because nty_recv / nty_accept would wait twice.
 * The msg_handler never waits, so commands of different connections never interleave.
 */
#include <nty_coroutine.h> // first: it defines _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "net/net.h"
#include "replication/repl.h"

#define MAX_CONN   1024
#define SEND_CHUNK (256 * 1024) // at most this much per send, so the unsent bytes are up to date

// master side: the stream to one replica. The connection's own coroutine keeps reading (to notice
// when the replica disconnects), a second one, repl_sender, sends.
struct repl_link {
    struct kvs_buf out;     // FULLSYNC header + snapshot, then write commands: appended here
    struct kvs_buf sending; // what repl_sender is sending. Swapped with out, so appending (which
                            // may realloc) never touches the bytes a send is using
    int send_fd;            // dup of the connection's fd, for repl_sender
    int closing;            // the connection is going away: queue nothing more, repl_sender ends
    int sender_running;

    nty_coroutine *sender_parked; // repl_sender, while it waits for data in out
    nty_coroutine *reader_parked; // the connection's coroutine, while it waits for repl_sender to end
};

struct conn {
    int fd;
    int is_master_link; // replica process: this is the connection to the master

    struct kvs_buf in;    // received, not handled yet
    struct kvs_buf reply; // replies to send

    struct repl_link *repl; // set on SYNC; NULL for everything else
};

static msg_handler  kvs_handler;
static struct conn *conn_list[MAX_CONN]; // by fd

// ---- coroutine helpers ----

// give way until somebody calls co_unpark on the same slot
static void co_park(nty_coroutine **slot) {
    nty_coroutine *self = nty_coroutine_get_sched()->curr_thread;
    *slot               = self;
    nty_coroutine_yield(self);
}

// let the coroutine parked in *slot run again; does nothing if there is none. Clearing the slot
// makes sure it is queued only once (twice would corrupt NtyCo's ready queue)
static void co_unpark(nty_coroutine **slot) {
    nty_coroutine *co = *slot;
    if (co != NULL) {
        *slot = NULL;
        TAILQ_INSERT_TAIL(&co->sched->ready, co, ready_next);
    }
}

static int co_start(proc_coroutine func, void *arg) {
    nty_coroutine *co = NULL;
    return nty_coroutine_create(&co, func, arg) == 0 ? 0 : -1;
}

// ---- send / receive ----

static int try_again(void) {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

// wait for bytes and append them to in. > 0: how many, 0: disconnected or an error
static ssize_t conn_recv(struct conn *conn) {
    // room for at least KVS_RBUF_CHUNK more bytes (the buffer grows for a big command)
    char *space = kvs_buf_space(&conn->in, KVS_RBUF_CHUNK);
    if (space == NULL) {
        printf("fd %d: out of memory for its read buffer, closing it\n", conn->fd);
        return 0;
    }

    ssize_t n;
    do {
        n = recv(conn->fd, space, conn->in.cap - conn->in.len, 0);
    } while (n < 0 && try_again());
    if (n <= 0) {
        return 0;
    }
    kvs_buf_commit(&conn->in, (size_t)n);
    return n;
}

// send everything in b, waiting while the socket is full. 0 ok, -1 error
static int send_all(int fd, struct kvs_buf *b) {
    while (kvs_buf_pending(b) > 0) {
        size_t  len = kvs_buf_pending(b) < SEND_CHUNK ? kvs_buf_pending(b) : SEND_CHUNK;
        ssize_t n   = send(fd, kvs_buf_start(b), len, MSG_NOSIGNAL);
        if (n < 0 && try_again()) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        kvs_buf_consume(b, (size_t)n);
    }
    return 0;
}

// ---- replication stream, master side ----

static void repl_sender(void *arg) {
    struct repl_link *link = arg;

    while (!link->closing) {
        if (kvs_buf_pending(&link->out) == 0) {
            co_park(&link->sender_parked);
            continue;
        }
        struct kvs_buf empty = link->sending; // everything in it was sent; its memory is reused
        link->sending        = link->out;
        link->out            = empty;
        if (send_all(link->send_fd, &link->sending) != 0) {
            link->closing = 1;
            shutdown(link->send_fd, SHUT_RDWR); // wakes the connection's coroutine, which cleans up
            break;
        }
        kvs_buf_shrink(&link->sending, KVS_BUF_IDLE_MAX);
    }

    link->sender_running = 0;
    co_unpark(&link->reader_parked); // it frees link when it runs: link is not used after this
}

static int repl_start(struct repl_link *link, int fd) {
    link->send_fd = dup(fd);
    if (link->send_fd < 0) {
        perror("replica link dup");
        return -1;
    }
    if (co_start(repl_sender, link) != 0) {
        return -1;
    }
    link->sender_running = 1;
    return 0;
}

static void repl_free(struct repl_link *link) {
    if (link->send_fd >= 0) {
        close(link->send_fd);
    }
    kvs_buf_free(&link->out);
    kvs_buf_free(&link->sending);
    free(link);
}

// run by the connection's coroutine: wait for repl_sender to end, then free the link
static void repl_stop(struct conn *conn) {
    struct repl_link *link = conn->repl;
    link->closing          = 1;
    shutdown(conn->fd, SHUT_RDWR); // repl_sender may be waiting in a send
    co_unpark(&link->sender_parked);
    while (link->sender_running) {
        co_park(&link->reader_parked);
    }
    conn->repl = NULL;
    repl_free(link);
}

// ---- used by the replication module ----

static struct conn *conn_find(int fd) {
    return fd >= 0 && fd < MAX_CONN ? conn_list[fd] : NULL;
}

int net_repl_attach(int fd) {
    struct conn *conn = conn_find(fd);
    if (conn == NULL || conn->repl != NULL) {
        return -1;
    }
    struct repl_link *link = calloc(1, sizeof(*link));
    if (link == NULL) {
        return -1;
    }
    link->send_fd = -1;
    conn->repl    = link;
    return 0; // repl_sender starts once the handler has returned (see run_commands)
}

void net_repl_detach(int fd) {
    struct conn *conn = conn_find(fd);
    if (conn != NULL && conn->repl != NULL && !conn->repl->sender_running) {
        repl_free(conn->repl);
        conn->repl = NULL;
    }
}

int net_repl_append(int fd, const char *data, size_t len) {
    struct conn *conn = conn_find(fd);
    if (conn == NULL || conn->repl == NULL || data == NULL) {
        return -1;
    }
    return kvs_buf_append(&conn->repl->out, data, len);
}

int net_repl_broadcast(const char *data, size_t len) {
    int queued = 0;
    for (int fd = 0; fd < MAX_CONN; fd++) {
        struct repl_link *link = conn_list[fd] != NULL ? conn_list[fd]->repl : NULL;
        if (link == NULL || link->closing) {
            continue;
        }

        // checked before appending: one write bigger than the limit (a big value) still goes out
        size_t unsent = kvs_buf_pending(&link->out) + kvs_buf_pending(&link->sending);
        if (unsent > KVS_REPL_OUTBUF_MAX) {
            printf("replica fd %d is too far behind (%zu bytes unsent), disconnecting it\n", fd, unsent);
        } else if (kvs_buf_append(&link->out, data, len) != 0) {
            printf("replica fd %d: out of memory, disconnecting it\n", fd);
        } else {
            co_unpark(&link->sender_parked);
            queued++;
            continue;
        }
        link->closing = 1;
        shutdown(fd, SHUT_RDWR); // wakes its own coroutine, which closes it
    }
    return queued;
}

// ---- connections ----

/*
 * run the complete commands in `in` and send the replies. Reading goes on only after they are
 * sent, so a client that does not read its replies is not read either (back-pressure).
 * 0: wait for more bytes, -1: close the connection
 */
static int run_commands(struct conn *conn) {
    while (1) {
        // set before every call: other connections ran while this one was sending
        g_cur_fd          = conn->fd;
        g_cur_from_master = conn->is_master_link;

        size_t consumed = 0;
        int    ret      = kvs_handler(kvs_buf_start(&conn->in), kvs_buf_pending(&conn->in),
                                      &conn->reply, &consumed);
        g_cur_from_master = 0;

        if (conn->is_master_link) {
            kvs_buf_clear(&conn->reply); // the master does not wait for replies
            if (ret != 0) {
                printf("bad data from master, closing the connection\n");
                return -1;
            }
        }
        if (ret < 0) {
            return -1;
        }
        kvs_buf_consume(&conn->in, consumed); // keep the rest (an incomplete command)

        if (send_all(conn->fd, &conn->reply) != 0) {
            return -1;
        }
        if (ret == 1) {
            return -1; // e.g. a protocol error: the error has been sent, now close
        }
        if (conn->repl != NULL) {
            // SYNC turned this into a replica link: nothing it sends is a command any more
            return repl_start(conn->repl, conn->fd);
        }
        if (consumed == 0) {
            return 0; // nothing more to run until more bytes arrive
        }
    }
}

// the coroutine of one connection: a client, a replica, or (on a replica) the master
static void conn_main(void *arg) {
    struct conn *conn = arg;

    while (conn_recv(conn) > 0) {
        if (conn->repl != NULL) {
            kvs_buf_clear(&conn->in); // a replica only receives from us: ignore what it sends
            continue;
        }
        if (run_commands(conn) != 0) {
            break;
        }
        // give back the memory of buffers a big value made large, once they are empty
        kvs_buf_shrink(&conn->in, KVS_BUF_IDLE_MAX);
        kvs_buf_shrink(&conn->reply, KVS_BUF_IDLE_MAX);
    }

    if (conn->is_master_link) {
        printf("connection to master lost\n");
    }
    if (conn->repl != NULL) {
        repl_stop(conn);
    }
    conn_list[conn->fd] = NULL; // before close: the fd number may be reused at once
    close(conn->fd);
    kvs_buf_free(&conn->in);
    kvs_buf_free(&conn->reply);
    free(conn);
}

// start a coroutine for fd (non-blocking) and leave fd to it. 0 ok, -1 error (fd is closed)
static int conn_open(int fd, int is_master_link) {
    struct conn *conn = fd < MAX_CONN ? calloc(1, sizeof(*conn)) : NULL;
    if (conn == NULL) {
        close(fd);
        return -1;
    }
    conn->fd             = fd;
    conn->is_master_link = is_master_link;
    if (co_start(conn_main, conn) != 0) {
        free(conn);
        close(fd);
        return -1;
    }
    conn_list[fd] = conn;
    return 0;
}

static void accept_main(void *arg) {
    int listenfd = (int)(intptr_t)arg;
    while (1) {
        int fd = accept(listenfd, NULL, NULL); // NtyCo makes it non-blocking, and prints errors
        if (fd >= 0) {
            conn_open(fd, 0);
        }
    }
}

// ---- start ----

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ? -1 : 0;
}

static int init_server(const char *host_ip, unsigned short port) {
    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        perror("socket");
        return -1;
    }

    // let a restarted server bind the port while connections of the previous run are in TIME_WAIT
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

    if (bind(sockfd, (struct sockaddr *)&servaddr, sizeof(servaddr)) < 0 ||
        listen(sockfd, SOMAXCONN) < 0 || set_nonblocking(sockfd) != 0) {
        fprintf(stderr, "listen on %s:%d: %s\n", host_ip, port, strerror(errno));
        close(sockfd);
        return -1;
    }
    return sockfd;
}

int net_start(const char *host_ip, unsigned short port, msg_handler handler, int master_fd) {
    kvs_handler = handler;

    int listenfd = init_server(host_ip, port);
    if (listenfd < 0) {
        return -1;
    }
    if (co_start(accept_main, (void *)(intptr_t)listenfd) != 0) {
        close(listenfd);
        return -1;
    }
    // replica: the full sync is done, keep the connection to the master open
    if (master_fd >= 0 && (set_nonblocking(master_fd) != 0 || conn_open(master_fd, 1) != 0)) {
        return -1;
    }

    nty_schedule_run(); // returns only when no coroutine is left, and accept_main never ends
    return -1;
}
