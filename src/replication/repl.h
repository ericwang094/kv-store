#ifndef __REPL_H__
#define __REPL_H__

#include <stddef.h>

// master side: the snapshot written for a SYNC (kept apart from dbfilename), inside config "dir".
// replica side: where the received snapshot is stored before loading it.
#define KVS_REPL_SNAPSHOT_PATH "repl.kvs"

// master side: a replica with more unsent bytes than this is disconnected
// (it has fallen too far behind; restart it to full sync again)
#define KVS_REPL_OUTBUF_MAX (64 * 1024 * 1024)  // 64MB

/**
 * master side, run for the SYNC command on connection fd:
 * take a snapshot, queue "FULLSYNC <len>\r\n" + snapshot bytes to fd and mark it a replica.
 * Local persistence (dbfilename / appendfilename) is not touched; the snapshot format is only the
 * transfer format here, used in both persistence modes.
 * 0 ok, < 0 error (nothing queued)
 */
int kvs_repl_handle_sync(int fd);

/**
 * master side: send a write that just changed an engine to every replica, as a RESP command
 * (cmd, key[, value]); value NULL for DEL. key / value are binary safe (klen / vlen bytes).
 * cmd is the command that ran, e.g. "HSET" or "RBDEL": its prefix tells the replica the engine.
 */
void kvs_repl_propagate(const char *cmd, const char *key, size_t klen, const char *value, size_t vlen);

/**
 * replica side, blocking, run at startup on empty engines:
 * connect to the master, SYNC, receive the snapshot into repl.kvs and load it.
 * Local persistence (dbfilename / appendfilename) is not touched: the caller decides.
 * Returns the connection to the master (for the network layer), < 0 on error.
 */
int kvs_repl_replicaof(const char *host, int port);

#endif
