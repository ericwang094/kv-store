
#ifndef __PERSIST_H__
#define __PERSIST_H__

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

uint32_t crc32_update(uint32_t crc, const void *data, size_t len);
int fsync_dir(const char *path);
int read_exact(FILE *fp, void *buf, size_t n);

// ------- mmap: load a file -----

// a whole file mapped read-only: its bytes are data[0 .. len)
struct kvs_map {
    const char *data;
    size_t      len;
    size_t      pos; // bytes already taken
};

// 0 ok, 1 file does not exist, -1 error (errno). An empty file is ok: len is 0
int kvs_map_open(const char *path, struct kvs_map *m);

// the next n bytes, NULL if fewer are left (nothing is taken then). Always read through this:
// touching bytes past the end of a mapped file crashes the process.
// The pointer may be unaligned (copy integers out with memcpy) and is valid until kvs_map_close
const void *kvs_map_take(struct kvs_map *m, size_t n);

void kvs_map_close(struct kvs_map *m);

// ------- SNAPSHOT -----

/**
* Format of the snapshot file (version 3)
* [magic "KVS1"][version u8]
* [engine u8]                                     one section per engine, in engine order
*    [klen u32][key bytes][vlen u32][value bytes]  every record of that engine (no engine byte)
*    [0xFFFFFFFF]                                  section end: read where the next klen would be
* ... the other engines' sections
* [0xFF]                                          EOF
* [checksum u32]   crc of every byte from the magic to the EOF byte; 0 = saved without a checksum
*/

// 0 replayed, 1 file does not exist <0 error
int kvs_snapshot_load(const char *path);


#define KVS_SNAPSHOT_MAGIC "KVS1"
#define KVS_SNAPSHOT_VERSION 3
#define KVS_SNAPSHOT_SECTION_END 0xFFFFFFFFu
#define KVS_SNAPSHOT_EOF 0xFF

// 0 success, < 0 error
int kvs_snapshot_save(const char *path);

// config "snapshot-checksum" (Redis: rdbchecksum); call before any save or load, default on.
//   on:  save writes the crc; load checks it, except a crc of 0 (saved with it off: a warning)
//   off: save writes 0 (and skips computing it); load checks nothing
void kvs_snapshot_set_checksum(int on);

// 0 loaded, 1 file does not exist (fresh start), < 0 corrupt / io err

// ------ AOF ------
/**
 * [magic "KAOF" 4B][version u8]
 *   [op u8][engine u8][klen u32][key][vlen u32][value][crc u32]
 * crc covers op .. value of that one record. DEL has vlen = 0.
 * engine is KVS_ENGINE_xxx (kv_engine/engine.h). Version 1 files (no engine byte) are refused.
 */

#define KVS_AOF_MAGIC "KAOF"
#define KVS_AOF_VERSION 2
#define KVS_AOF_HEADER_SIZE 5  // magic(4) + version(1)

// the op byte of an AOF record: these values are stored on disk
enum {
    KVS_AOF_OP_START = 0,

    KVS_AOF_OP_SET = KVS_AOF_OP_START,
    KVS_AOF_OP_MOD,
    KVS_AOF_OP_DEL,

    KVS_AOF_OP_END,
};

// open for appending, create with a header if is missing. 0 ok, < 0 error
int kvs_aof_open(const char *path);

// append one record (op on engine) and fsync. value is NULL (and value_len 0) for DEL.
// key / value are binary safe: key_len / value_len bytes, '\0' included.
// 0 ok, < 0 write fail
int kvs_aof_append(uint8_t engine, uint8_t op, const char *key, size_t key_len, const char *value,
                   size_t value_len);
void kvs_aof_close(void);

// drop all records, keep the header. 0 ok, < 0 error.
// The server no longer calls it (snapshot and aof are separate modes); kept for tests.
int kvs_aof_reset(void);
int kvs_aof_load(const char *path);

#endif
