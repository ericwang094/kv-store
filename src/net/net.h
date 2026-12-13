#ifndef __KVS_NET_H__
#define __KVS_NET_H__

/*
 * Network layer: exactly one of net/reactor.c (epoll, the default) / net/proactor.c
 * (io_uring) is linked (NET_SRC in the Makefile). Both provide the functions below.
 *
 * It knows nothing about the protocol: it receives bytes into a per-connection read buffer
 * that grows as needed, hands them to the msg_handler, and sends what the handler appended.
 * How big a request may get is the handler's call (it refuses one that is too large).
 */
#include <stddef.h>

#include "common/kvs_buf.h"

#define KVS_RBUF_CHUNK   (16 * 1024) // free room made in the read buffer before every recv
#define KVS_BUF_IDLE_MAX (64 * 1024) // an idle connection keeps buffers up to this size, frees bigger ones

/*
 * Run the complete commands in msg[0..length) and append their replies to out.
 * *consumed is the number of bytes handled; the rest (an incomplete command, or commands left
 * because out already holds enough replies) stays for the next call. msg may be NULL when
 * length is 0.
 * Returns 0 ok, 1 close the connection once out has been sent (e.g. a protocol error),
 * -1 error (close it now).
 */
typedef int (*msg_handler)(const char *msg, size_t length, struct kvs_buf *out, size_t *consumed);

// host_ip: IPv4 address to listen on ("0.0.0.0" = every interface).
// master_fd: on a replica, the connection to the master after the full sync; -1 otherwise.
// Only returns on error.
int reactor_start(const char *host_ip, unsigned short port, msg_handler handler, int master_fd);
int proactor_start(const char *host_ip, unsigned short port, msg_handler handler, int master_fd);
// whichever network layer is linked
int net_start(const char *host_ip, unsigned short port, msg_handler handler, int master_fd);

// fd of the connection whose lines the handler is running; set by the network layer
extern int g_cur_fd;
// 1 while the handler runs lines from the master (replica side); set by the network layer
extern int g_cur_from_master;

// replication output: mark fd as a replica connection, then queue bytes to it.
// 0 ok, -1 on error
int  net_repl_attach(int fd);
int  net_repl_append(int fd, const char *data, size_t len);
void net_repl_detach(int fd); // undo attach (drops anything queued)
// queue data to every replica connection (sent once the current event batch is done).
// A replica with more than KVS_REPL_OUTBUF_MAX unsent bytes is disconnected.
// Returns the number of replicas the data was queued to, -1 if not supported.
int  net_repl_broadcast(const char *data, size_t len);

#endif
