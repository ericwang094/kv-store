#ifndef __KVS_BUF_H__
#define __KVS_BUF_H__

#include <stddef.h>

/*
 * A growable byte buffer on the heap, used for both directions of a connection:
 *   - read side:  recv appends at data + len, the protocol consumes from data + off
 *   - write side: replies / the replication stream are appended, send consumes from data + off
 * Bytes in [off, len) are pending (not consumed yet). Any bytes may be stored ('\0' too).
 * A zeroed struct is an empty buffer: data is allocated on the first append.
 */
struct kvs_buf {
    char  *data;
    size_t len; // bytes stored
    size_t off; // bytes already consumed (sent / handled)
    size_t cap; // allocated bytes
};

static inline size_t kvs_buf_pending(const struct kvs_buf *b) {
    return b->len - b->off;
}

// first pending byte; NULL for a buffer that was never allocated (pending is 0 then)
static inline char *kvs_buf_start(const struct kvs_buf *b) {
    return b->data != NULL ? b->data + b->off : NULL;
}

// append len bytes. 0 ok, -1 out of memory (b unchanged).
// Never call it while a pointer into data is in use elsewhere (e.g. an io_uring send): it may realloc.
int kvs_buf_append(struct kvs_buf *b, const void *data, size_t len);

// make room for at least min bytes after len and return where they start (write there, then
// kvs_buf_commit). Moves the pending bytes to the front first. NULL if out of memory.
char *kvs_buf_space(struct kvs_buf *b, size_t min);
// n bytes were written at the pointer kvs_buf_space returned
void kvs_buf_commit(struct kvs_buf *b, size_t n);

// n pending bytes are consumed; once everything is, the buffer starts over from data[0]
void kvs_buf_consume(struct kvs_buf *b, size_t n);

// drop everything (keeps the memory)
void kvs_buf_clear(struct kvs_buf *b);

// nothing pending and more than keep bytes allocated: give the memory back, so a connection
// that once handled a big value does not hold on to it while idle
void kvs_buf_shrink(struct kvs_buf *b, size_t keep);

void kvs_buf_free(struct kvs_buf *b);

#endif
