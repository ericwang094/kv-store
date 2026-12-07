#ifndef __KVS_NET_H__
#define __KVS_NET_H__

/*
 * Network layer: exactly one of net/reactor.c (epoll, the default) / net/proactor.c
 * (io_uring) is linked (NET_SRC in the Makefile). Both provide the functions below.
 */

#define KVS_RBUF_MAX 4096      // per-connection read buffer: the longest single command line
#define KVS_RESPONSE_MAX 16384 // 16K longest response produced by one handler call

// Run every complete ('\n'-terminated) line in msg, write the replies to response
// (at most KVS_RESPONSE_MAX bytes) and return the reply length, < 0 on error.
// *consumed is the number of bytes handled; it always ends right after a '\n'.
// The rest (a partial line, or lines left for lack of response space) stays for the next call.
typedef int (*msg_handler)(char *msg, int length, char *response, int *consumed);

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
int  net_repl_append(int fd, const char *data, int len);
void net_repl_detach(int fd); // undo attach (drops anything queued)
// queue data to every replica connection (sent once the current event batch is done).
// A replica whose unsent output would exceed KVS_REPL_OUTBUF_MAX is disconnected.
// Returns the number of replicas the data was queued to, -1 if not supported.
int  net_repl_broadcast(const char *data, int len);

#endif
