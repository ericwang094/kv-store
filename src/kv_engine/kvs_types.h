#ifndef __KVS_TYPES_H__
#define __KVS_TYPES_H__

#include <stddef.h>
#include <string.h>

// shared by the data structures (kvs_xxx_traversal) and the engine interface:
// called once per stored key; a non-zero return stops the traversal
typedef int (*kvs_traversal_cb)(const char *key, size_t klen, const char *value, size_t vlen,
                                void *ctx);

// same bytes: same length and memcmp equal (strcmp would stop at the first '\0')
static inline int kvs_key_eq(const char *a, size_t alen, const char *b, size_t blen) {
    return alen == blen && memcmp(a, b, alen) == 0;
}

// order of the sorted engines (rbtree, skiplist): byte by byte, and when one key is the start
// of the other, the shorter one first ("ab" < "ab\0" < "abc"). < 0, 0 or > 0 like strcmp.
static inline int kvs_key_cmp(const char *a, size_t alen, const char *b, size_t blen) {
    int cmp = memcmp(a, b, alen < blen ? alen : blen);
    if (cmp != 0) {
        return cmp;
    }
    return alen < blen ? -1 : (alen > blen ? 1 : 0);
}

#endif
