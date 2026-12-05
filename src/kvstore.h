#ifndef __KV_STORE_H__
#define __KV_STORE_H__

#include "mem_pool/mem_pool.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KVS_MAX_TOKENS 128

#define KVS_RBUF_MAX 4096       // per-connection read buffer: the longest single command line
#define KVS_RESPONSE_MAX 16384  // 16K longest response produced by one handler call
// NOTE: batch command requires batch response, so we need 64 bytes for the response. every response is one line. 
// Only get will response with value length
#define KVS_RESP_RESERVE 64     // response space that must be left before running another command

// network
// Run every complete ('\n'-terminated) line in msg, write the replies to response
// (at most KVS_RESPONSE_MAX bytes) and return the reply length, < 0 on error.
// *consumed is the number of bytes handled; it always ends right after a '\n'.
// The rest (a partial line, or lines left for lack of response space) stays for the next call.
typedef int (*msg_handler)(char *msg, int length, char *response, int *consumed);

// Network layer: exactly one of reactor.c (epoll, the default) / proactor.c (io_uring) is
// linked (NET_SRC in the Makefile). Both provide the same functions below.
// master_fd: on a replica, the connection to the master after the full sync; -1 otherwise.
// Only returns on error.
extern int reactor_start(unsigned short port, msg_handler handler, int master_fd);
extern int proactor_start(unsigned short port, msg_handler handler, int master_fd);
extern int ntyco_start(unsigned short port, msg_handler handler);
// whichever network layer is linked
int net_start(unsigned short port, msg_handler handler, int master_fd);

// fd of the connection whose lines the handler is running; set by the network layer
extern int g_cur_fd;
// 1 while the handler runs lines from the master (replica side); set by the network layer
extern int g_cur_from_master;
// 1 when this process runs as a replica (--replicaof)
extern int g_is_replica;

// replication output (network layer): mark fd as a replica connection, then queue bytes to it.
// 0 ok, -1 on error
int  net_repl_attach(int fd);
int  net_repl_append(int fd, const char *data, int len);
void net_repl_detach(int fd); // undo attach (drops anything queued)
// queue data to every replica connection (sent once the current event batch is done).
// A replica whose unsent output would exceed KVS_REPL_OUTBUF_MAX is disconnected.
// Returns the number of replicas the data was queued to, -1 if not supported.
int  net_repl_broadcast(const char *data, int len);

typedef int (*kvs_traversal_cb)(const char *key, const char *value, void *ctx);

// kvs_array

typedef struct kvs_array_item_s {
    char *key;
    char *value;
} kvs_array_item_t;

typedef struct kvs_array_s {
    kvs_array_item_t *table;
    int               kvs_array_size; // number of slots
    mempool_t        *pool;           // pool for key/value strings
    int               total;          // high-water mark: every slot at or after it is empty
    int               count;          // number of keys stored
} kvs_array_t;

/**
 * mempool_t *m mempool
 * kvs_array_t kvs_array_t *inst kvs array instance
 * int kvs_array_size total number of elements
 */
int  kvs_array_create(mempool_t *m, kvs_array_t *inst, int kvs_array_size);
void kvs_array_destory(kvs_array_t *inst);

int   kvs_array_set(kvs_array_t *inst, char *key, char *value);
char *kvs_array_get(kvs_array_t *inst, char *key);
int   kvs_array_del(kvs_array_t *inst, char *key);
int   kvs_array_mod(kvs_array_t *inst, char *key, char *value);
int   kvs_array_exist(kvs_array_t *inst, char *key);
int   kvs_array_count(kvs_array_t *inst);
int   kvs_array_traversal(kvs_array_t *inst, kvs_traversal_cb cb, void *ctx);

// rbtree

#define RED 1
#define BLACK 2

#define ENABLE_KEY_CHAR 1

#if ENABLE_KEY_CHAR
typedef char *KEY_TYPE;
#else
typedef int KEY_TYPE; // key
#endif

typedef struct _rbtree_node {
    unsigned char        color;
    struct _rbtree_node *right;
    struct _rbtree_node *left;
    struct _rbtree_node *parent;
    KEY_TYPE             key;
    char                *value;
} rbtree_node;

typedef struct _rbtree {
    rbtree_node *root;
    rbtree_node *nil;   // sentinel: every leaf and root->parent point here
    mempool_t   *pool;  // pool for nodes and key/value strings
    int          count; // number of keys stored
} rbtree;

typedef struct _rbtree kvs_rbtree_t;

/**
 * mempool_t *m        pool used for every node and key/value string of this tree
 * kvs_rbtree_t *inst  rbtree instance
 */
int   kvs_rbtree_create(mempool_t *m, kvs_rbtree_t *inst);
void  kvs_rbtree_destory(kvs_rbtree_t *inst);
int   kvs_rbtree_set(kvs_rbtree_t *inst, char *key, char *value);
char *kvs_rbtree_get(kvs_rbtree_t *inst, char *key);
int   kvs_rbtree_del(kvs_rbtree_t *inst, char *key);
int   kvs_rbtree_mod(kvs_rbtree_t *inst, char *key, char *value);
int   kvs_rbtree_exist(kvs_rbtree_t *inst, char *key);
int   kvs_rbtree_count(kvs_rbtree_t *inst);
int   kvs_rbtree_traversal(kvs_rbtree_t *inst, kvs_traversal_cb cb, void *ctx);

// skiplist

#define KVS_SKIPLIST_MAX_LEVEL 16

typedef struct skiplist_node_s {
    char                   *key;
    char                   *value;
    int                     level;     // number of forward pointers
    struct skiplist_node_s *forward[]; // forward[i]: next node on level i
} skiplist_node_t;

typedef struct kvs_skiplist_s {
    skiplist_node_t *header; // dummy head with KVS_SKIPLIST_MAX_LEVEL levels
    mempool_t       *pool;   // pool for nodes and key/value strings
    int              level;  // current highest level in use (>= 1)
    int              count;  // number of keys stored
} kvs_skiplist_t;

/**
 * mempool_t *m          pool used for every node and key/value string of this list
 * kvs_skiplist_t *inst  skiplist instance
 */
int   kvs_skiplist_create(mempool_t *m, kvs_skiplist_t *inst);
void  kvs_skiplist_destory(kvs_skiplist_t *inst);
int   kvs_skiplist_set(kvs_skiplist_t *inst, char *key, char *value);
char *kvs_skiplist_get(kvs_skiplist_t *inst, char *key);
int   kvs_skiplist_del(kvs_skiplist_t *inst, char *key);
int   kvs_skiplist_mod(kvs_skiplist_t *inst, char *key, char *value);
int   kvs_skiplist_exist(kvs_skiplist_t *inst, char *key);
int   kvs_skiplist_count(kvs_skiplist_t *inst);
int   kvs_skiplist_traversal(kvs_skiplist_t *inst, kvs_traversal_cb cb, void *ctx);

// hash
typedef struct hashnode_s {
    char              *key;
    char              *value;
    struct hashnode_s *next;

} hashnode_t;

typedef struct hashtable_s {

    hashnode_t **nodes;
    mempool_t   *pool;      // pool for nodes and key/value strings

    int max_slots;          // number of buckets (length of the nodes array)
    int count;              // number of keys stored

} kvs_hash_t;

/**
 * mempool_t *m     pool used for every node and key/value string of this table
 * kvs_hash_t *hash hash table instance
 * int max_slots    number of buckets
 */
int   kvs_hash_create(mempool_t *m, kvs_hash_t *hash, int max_slots);
void  kvs_hash_destory(kvs_hash_t *hash);
int   kvs_hash_set(kvs_hash_t *hash, char *key, char *value);
char *kvs_hash_get(kvs_hash_t *hash, char *key);
int   kvs_hash_mod(kvs_hash_t *hash, char *key, char *value);
int   kvs_hash_del(kvs_hash_t *hash, char *key);
int   kvs_hash_exist(kvs_hash_t *hash, char *key);
int   kvs_hash_count(kvs_hash_t *hash);
int   kvs_hash_traversal(kvs_hash_t *hash, kvs_traversal_cb cb, void *ctx);

// engine interface (kv_engine/engine.c): all four engines live in one process, each with
// its own key space. eng picks one; clients pick it with the command prefix (A / H / RB / S).
enum {
    KVS_ENGINE_START = 0,

    KVS_ENGINE_ARRAY = KVS_ENGINE_START,
    KVS_ENGINE_HASH,
    KVS_ENGINE_RBTREE,
    KVS_ENGINE_SKIPLIST,

    KVS_ENGINE_END,
};

struct kvs_config; // config/config.h

// create all four engines, each with its own memory pool sized by cfg->pool[eng].
// 0 ok, -1 on error (nothing left created)
int   kvs_engine_init(const struct kvs_config *cfg);
void  kvs_engine_destroy(void); // every engine, then its pool
// same return values as the engines: < 0 error (also for a bad eng), 0 ok,
// > 0 already exists (set) / not exist (del, mod, exist)
int   kvs_engine_set(int eng, char *key, char *value);
char *kvs_engine_get(int eng, char *key); // NULL if not stored or bad eng
int   kvs_engine_del(int eng, char *key);
int   kvs_engine_mod(int eng, char *key, char *value);
int   kvs_engine_exist(int eng, char *key);
int   kvs_engine_traversal(int eng, kvs_traversal_cb cb, void *ctx);
const char *kvs_engine_name(int eng); // "array" / "hash" / "rbtree" / "skiplist", NULL if bad eng


// general

void *kvs_malloc(mempool_t *m, size_t size);
void  kvs_free(mempool_t *m, void *ptr);

#endif
