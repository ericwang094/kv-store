#ifndef __REPL_H__
#define __REPL_H__

// master side: the snapshot written for a SYNC (kept apart from dump.kvs).
// replica side: where the received snapshot is stored before loading it.
#define KVS_REPL_SNAPSHOT_PATH "repl.kvs"

/**
 * master side, run for the SYNC command on connection fd:
 * take a snapshot, queue "FULLSYNC <len>\r\n" + snapshot bytes to fd and mark it a replica.
 * Local persistence (dump.kvs / append.aof) is not touched.
 * 0 ok, < 0 error (nothing queued)
 */
int kvs_repl_handle_sync(int fd);

/**
 * replica side, blocking, run at startup on an empty engine with the AOF already open:
 * connect to the master, SYNC, receive the snapshot into repl.kvs, load it,
 * then save dump.kvs and reset the AOF so local persistence matches the master.
 * Returns the connection to the master (for the network layer), < 0 on error.
 */
int kvs_repl_replicaof(const char *host, int port);

#endif
