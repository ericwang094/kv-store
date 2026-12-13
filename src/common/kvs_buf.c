#include <stdlib.h>
#include <string.h>

#include "common/kvs_buf.h"

#define KVS_BUF_MIN_CAP 4096

// move the pending bytes to the front, so the consumed ones at the start can be reused
static void compact(struct kvs_buf *b) {
    if (b->off == 0) {
        return;
    }
    memmove(b->data, b->data + b->off, b->len - b->off);
    b->len -= b->off;
    b->off  = 0;
}

// make cap >= need. 0 ok, -1 out of memory
static int grow(struct kvs_buf *b, size_t need) {
    if (need <= b->cap) {
        return 0;
    }
    size_t cap = b->cap > 0 ? b->cap : KVS_BUF_MIN_CAP;
    while (cap < need) {
        cap *= 2;
    }
    char *p = realloc(b->data, cap);
    if (p == NULL) {
        return -1;
    }
    b->data = p;
    b->cap  = cap;
    return 0;
}

int kvs_buf_append(struct kvs_buf *b, const void *data, size_t len) {
    if (len == 0) {
        return 0;
    }
    // more than half already consumed: reuse that space instead of growing. Without this a
    // buffer that keeps getting data (a replica's stream) never empties, and the consumed
    // bytes at the front are never reused.
    if (b->off > 0 && b->off >= b->cap / 2) {
        compact(b);
    }
    if (grow(b, b->len + len) != 0) {
        return -1;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

char *kvs_buf_space(struct kvs_buf *b, size_t min) {
    compact(b);
    if (grow(b, b->len + min) != 0) {
        return NULL;
    }
    return b->data + b->len;
}

void kvs_buf_commit(struct kvs_buf *b, size_t n) {
    b->len += n;
}

void kvs_buf_consume(struct kvs_buf *b, size_t n) {
    b->off += n;
    if (b->off >= b->len) {
        b->off = b->len = 0;
    }
}

void kvs_buf_clear(struct kvs_buf *b) {
    b->off = b->len = 0;
}

void kvs_buf_shrink(struct kvs_buf *b, size_t keep) {
    if (kvs_buf_pending(b) == 0 && b->cap > keep) {
        kvs_buf_free(b);
    }
}

void kvs_buf_free(struct kvs_buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->off = b->cap = 0;
}
