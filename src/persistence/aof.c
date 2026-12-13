#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "AOF format assumes a little-endian host"
#endif

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "kv_engine/engine.h"
#include "persistence/persist.h"
#include "persistence/uring_file.h"


typedef enum {
    AOF_READ_START = 0,

    AOF_READ_OK = AOF_READ_START, // read an entry
    AOF_READ_EOF,      // clean and end of file
    AOF_READ_TORN,     // file ends in the middle of a record
    AOF_READ_CORRUPT,  // complete but invalid record

    AOF_READ_END,      // end marker, not a status
} aof_read_status_t;

// key / value point into the mapped file: no '\0' after them, nothing to free
typedef struct {
    uint8_t     op;
    uint8_t     engine;
    const char *key;
    uint32_t    klen;
    const char *value;
    uint32_t    vlen;
} aof_record_t;

static int g_aof_fd = -1;  // -1 means no AOF file, append nothing

int kvs_aof_open(const char *path) {
    if (path == NULL) {
        return -1;
    }

    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd < 0) {
        perror("aof open");
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        perror("aof fstat");
        close(fd);
        return -1;
    }

    if (st.st_size == 0) {
        unsigned char header[KVS_AOF_HEADER_SIZE];
        memcpy(header, KVS_AOF_MAGIC, 4);
        header[4] = KVS_AOF_VERSION;
        if (kvs_uring_write(fd, header, sizeof(header), -1) < 0 || kvs_uring_fsync(fd) != 0 || fsync_dir(path) != 0) {
            perror("aof write header");
            close(fd);
            return -1;
        }
    }

    g_aof_fd = fd;
    return 0;
}

int kvs_aof_append(uint8_t engine, uint8_t op, const char *key, size_t key_len, const char *value,
                   size_t value_len) {
    if (g_aof_fd < 0) {
        return 0;
    }

    if (key == NULL) {
        return -1;
    }

    if (value == NULL) {
        value     = "";  // DEL vlen=0
        value_len = 0;
    }

    // binary safe: the lengths come from the caller, never from strlen
    uint32_t klen = (uint32_t)key_len;
    uint32_t vlen = (uint32_t)value_len;
    size_t need = 1 + 1 + 4 + (size_t)klen + 4 + (size_t)vlen + 4;

    unsigned char stack_buf[512];
    unsigned char *buf = need <= sizeof(stack_buf) ? stack_buf : malloc(need);  // only malloc if the buffer size is greater than needed size
    if (buf == NULL) {
        return -1;
    }

    unsigned char *p = buf;

    // op byte 
    *p++ = op;

    // engine byte
    *p++ = engine;

    // klen byte
    memcpy(p, &klen, 4);
    p += 4;

    // key byte
    memcpy(p, key, klen);
    p += klen;

    // vlen byte
    memcpy(p, &vlen, 4);
    p += 4;

    // value byte
    memcpy(p, value, vlen);
    p += vlen;

    // crc
    uint32_t crc = crc32_update(0, buf, (size_t)(p - buf));
    memcpy(p, &crc, 4);
    p += 4;

    int ret = 0;
    if (kvs_uring_write(g_aof_fd, buf, need, -1) < 0 || kvs_uring_fsync(g_aof_fd) != 0) {
        perror("aof append");
        ret = -1;
    }


    if (buf != stack_buf) {
        free(buf);
    }

    return ret;
}

void kvs_aof_close(void) {
    if (g_aof_fd < 0) {
        return;
    }

    kvs_uring_fsync(g_aof_fd);
    close(g_aof_fd);
    g_aof_fd = -1;
}

int kvs_aof_reset(void) {
    if (g_aof_fd < 0) {
        return 0;
    }

    // keep only the header. fd is O_APPEND, so the next write goes to the
    // new end of file automatically, no lseek needed
    if (ftruncate(g_aof_fd, KVS_AOF_HEADER_SIZE) != 0 || kvs_uring_fsync(g_aof_fd) != 0) {
        perror("aof reset");
        return -1;
    }
    return 0;
}

// take a u32 (it may be unaligned in the file). 0 ok, -1 the file ends before it
static int take_u32(struct kvs_map *m, uint32_t *out) {
    const void *p = kvs_map_take(m, sizeof(*out));
    if (p == NULL) {
        return -1;
    }
    memcpy(out, p, sizeof(*out));
    return 0;
}

// take one [len u32][bytes] field: where its bytes are into *out, its length into *len_out.
// 0 ok, -1 the file ends before the field does
static int take_field(struct kvs_map *m, const char **out, uint32_t *len_out, uint32_t *crc) {
    if (take_u32(m, len_out) < 0) {
        return -1;
    }
    *out = kvs_map_take(m, *len_out);
    if (*out == NULL) {
        return -1;
    }
    *crc = crc32_update(*crc, len_out, sizeof(*len_out));
    *crc = crc32_update(*crc, *out, *len_out);
    return 0;
}

static aof_read_status_t aof_read_record(struct kvs_map *m, aof_record_t *rec) {
    if (m->pos == m->len) {
        return AOF_READ_EOF;
    }

    const uint8_t *op = kvs_map_take(m, 1);
    if (*op >= KVS_AOF_OP_END) { // op is unsigned: never below KVS_AOF_OP_START (0)
        return AOF_READ_CORRUPT;
    }
    rec->op = *op;

    const uint8_t *engine = kvs_map_take(m, 1);
    if (engine == NULL) {
        return AOF_READ_TORN;
    }
    if (*engine >= KVS_ENGINE_END) {
        return AOF_READ_CORRUPT;
    }
    rec->engine = *engine;

    // crc must be accumulated in the same order kvs_aof_append writes: op, engine, klen, key, vlen, value
    uint32_t crc = crc32_update(0, op, 1);
    crc = crc32_update(crc, engine, 1);

    uint32_t crc_in_file;
    if (take_field(m, &rec->key, &rec->klen, &crc) < 0 ||
        take_field(m, &rec->value, &rec->vlen, &crc) < 0 ||
        take_u32(m, &crc_in_file) < 0) {
        return AOF_READ_TORN;
    }

    return crc == crc_in_file ? AOF_READ_OK : AOF_READ_CORRUPT;
}

static int aof_apply(const aof_record_t *rec) {
    switch(rec->op) {
        case KVS_AOF_OP_SET:
            return kvs_engine_set(rec->engine, rec->key, rec->klen, rec->value, rec->vlen);
        case KVS_AOF_OP_MOD:
            return kvs_engine_mod(rec->engine, rec->key, rec->klen, rec->value, rec->vlen);
        case KVS_AOF_OP_DEL:
            return kvs_engine_del(rec->engine, rec->key, rec->klen);
    }
    return -1;
}

// truncate the file to len bytes and make sure it reaches the disk
static int aof_truncate(const char *path, off_t len) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        perror("aof truncate open");
        return -1;
    }

    int ret = (ftruncate(fd, len) == 0 && kvs_uring_fsync(fd) == 0) ? 0 : -1;
    if (ret != 0) {
        perror("aof truncate");
    }
    close(fd);
    return ret;
}

static int aof_load_fail(struct kvs_map *m, const char *reason, size_t offset) {
    fprintf(stderr, "aof load failed at offset %zu: %s\n", offset, reason);
    kvs_map_close(m);
    return -1;
}

int kvs_aof_load(const char *path) {
    if (path == NULL) {
        return -1;
    }

    struct kvs_map m;
    int ret = kvs_map_open(path, &m);
    if (ret == 1) {
        return 1; // no such file
    }
    if (ret < 0) {
        perror("aof load open");
        return -1;
    }

    // 1. header
    const unsigned char *header = kvs_map_take(&m, KVS_AOF_HEADER_SIZE);
    if (header == NULL) {
        // crashed while kvs_aof_open was writing the header: no records yet.
        // truncate to 0, kvs_aof_open will write a fresh header
        fprintf(stderr, "aof: incomplete header (%zu bytes), resetting %s\n", m.len, path);
        kvs_map_close(&m);
        return aof_truncate(path, 0) == 0 ? 0 : -1;
    }
    if (memcmp(header, KVS_AOF_MAGIC, 4) != 0) {
        return aof_load_fail(&m, "bad magic, not an aof file", 0);
    }
    if (header[4] != KVS_AOF_VERSION) {
        return aof_load_fail(&m, "unsupported version", 4);
    }

    // 2. replay records one by one
    size_t good_end = m.pos;  // end of the last complete record
    uint32_t applied = 0, skipped = 0;

    for (;;) {
        aof_record_t rec;
        aof_read_status_t st = aof_read_record(&m, &rec);

        if (st == AOF_READ_EOF || st == AOF_READ_TORN) {
            break;
        }
        if (st == AOF_READ_CORRUPT) {
            return aof_load_fail(&m, "corrupt record", good_end);
        }

        // the engine copies key and value, so they do not depend on the mapping
        ret = aof_apply(&rec);
        if (ret < 0) {
            return aof_load_fail(&m, "engine rejected record", good_end);
        }
        // > 0: SET on an existing key, MOD/DEL on a missing key.
        // normal when the snapshot already contains this operation
        if (ret == 0) {
            applied++;
        } else {
            skipped++;
        }

        good_end = m.pos;
    }

    size_t file_end = m.len;
    kvs_map_close(&m); // before truncating: a mapping must not reach past the end of its file

    // 3. drop the half-written last record, so new appends start on a record boundary
    if (good_end < file_end) {
        fprintf(stderr, "aof: torn last record, dropping %zu bytes at offset %zu\n",
                file_end - good_end, good_end);
        if (aof_truncate(path, (off_t)good_end) != 0) {
            return -1;
        }
    }

    printf("aof replayed: %u applied, %u skipped from %s\n", applied, skipped, path);
    return 0;
}
