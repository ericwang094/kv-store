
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
 * The AOF is plain RESP, like Redis: every write command, one after another, as the same
 * RESP array a replica gets for it. No header, no checksum; `cat` shows it:
 *   *3\r\n$4\r\nHSET\r\n$4\r\nname\r\n$4\r\neric\r\n      HSET name eric
 *   *2\r\n$5\r\nRBDEL\r\n$1\r\nk\r\n                      RBDEL k
 * The command name says the engine and the operation (command/command.h). Files in the old
 * binary format (starting with "KAOF") are refused.
 */

// open for appending, create it if it is missing. 0 ok, < 0 error
int kvs_aof_open(const char *path);

// append one write command (cmd is its name, e.g. "HSET") and fsync.
// no AOF is open. 0 ok, < 0 write fail
int kvs_aof_append(const char *cmd, const char *key, size_t klen, const char *value, size_t vlen);

void kvs_aof_close(void);

// drop every command. 0 ok, < 0 error.
// The server no longer calls it (snapshot and aof are separate modes); kept for tests.
int kvs_aof_reset(void);

// replay the AOF into the engines. load_truncated is config "aof-load-truncated" (as in Redis),
// for a file whose last command is incomplete (a crash while appending it):
//   1: drop that command (truncate the file after the last complete one) and load the rest
//   0: refuse to load, the file is left as it is
// Any other damage is refused either way.
// 0 loaded, 1 file does not exist (fresh start), < 0 corrupt / io err
int kvs_aof_load(const char *path, int load_truncated);

#endif
