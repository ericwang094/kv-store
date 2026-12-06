#ifndef __KVS_TYPES_H__
#define __KVS_TYPES_H__

// shared by the data structures (kvs_xxx_traversal) and the engine interface:
// called once per stored key; a non-zero return stops the traversal
typedef int (*kvs_traversal_cb)(const char *key, const char *value, void *ctx);

#endif
