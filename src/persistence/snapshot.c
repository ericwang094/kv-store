#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "snapshot format assumes a little-endian host"
#endif

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>

#include "persistence/persist.h"
#include "persistence/uring_file.h"
#include "kv_engine/engine.h"

#define KVS_SNAPSHOT_BUF_SIZE (64 * 1024)

// Small pieces are collected here and written together. It is the only memory a save needs,
// however much data there is. Only one save runs at a time, so one buffer is enough
static char g_save_buf[KVS_SNAPSHOT_BUF_SIZE];

// config "snapshot-checksum": 1 = write the crc and check it on load; 0 = write 0, check nothing
static int g_checksum = 1;

void kvs_snapshot_set_checksum(int on) {
    g_checksum = on;
}

typedef struct snapshot_ctx_s {
    int fd;
    size_t used;      // bytes waiting in g_save_buf
    uint32_t crc;
} snapshot_ctx_t;

// write what is waiting in g_save_buf to the file
static int flush_buf(snapshot_ctx_t *ctx) {
    if (kvs_uring_write(ctx->fd, g_save_buf, ctx->used, -1) != 0) {
        return -1;
    }
    ctx->used = 0;
    return 0;
}

// write len bytes to the file (through g_save_buf) and add them to the crc (only if it is written)
static int write_bytes(snapshot_ctx_t *ctx, const void *data, size_t len) {
    if (g_checksum) {
        ctx->crc = crc32_update(ctx->crc, data, len);
    }

    if (len > sizeof(g_save_buf) - ctx->used && flush_buf(ctx) != 0) {
        return -1;
    }
    if (len > sizeof(g_save_buf)) {
        return kvs_uring_write(ctx->fd, data, len, -1); // a big value: straight from the engine's memory
    }
    memcpy(g_save_buf + ctx->used, data, len);
    ctx->used += len;
    return 0;
}

// one record of the engine section being written: [klen u32][key][vlen u32][value].
// key / value are binary safe: their lengths come from the engine, never from strlen
static int snapshot_write_cb(const char *key, size_t klen, const char *value, size_t vlen, void *ctx) {
    snapshot_ctx_t *ss_ctx = ctx;

    // a length must fit in u32, and klen must not look like the section end marker
    if (klen >= KVS_SNAPSHOT_SECTION_END || vlen > UINT32_MAX) {
        fprintf(stderr, "snapshot save: key or value too long for the file format\n");
        return -1;
    }
    uint32_t k_len = (uint32_t)klen;
    uint32_t v_len = (uint32_t)vlen;

    if (write_bytes(ss_ctx, &k_len, sizeof(k_len)) < 0 ||
        write_bytes(ss_ctx, key, k_len) < 0 ||
        write_bytes(ss_ctx, &v_len, sizeof(v_len)) < 0 ||
        write_bytes(ss_ctx, value, v_len) < 0) {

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

// take one [len u32][bytes] field; its length goes to *len_out. Returns the bytes inside the mapped
// file (no '\0' after them, nothing to free), NULL if the file ends before the field does
static const char *take_string(struct kvs_map *m, uint32_t *len_out) {
    uint32_t len;
    if (take_u32(m, &len) < 0) {
        return NULL;
    }
    const char *s = kvs_map_take(m, len);
    if (s != NULL) {
        *len_out = len;
    }
    return s;
}

// fd -1: already closed
static int snapshot_save_fail(int fd, const char *tmp) {
    perror("snapshot save error");
    if (fd >= 0) {
        close(fd);
    }
    unlink(tmp);
    return -1;
}

static int snapshot_load_fail(struct kvs_map *m, const char *reason) {
    fprintf(stderr, "Snapshot load failed: %s\n", reason);
    kvs_map_close(m);
    return -1;
}



int kvs_snapshot_save(const char *path) {
     if (path == NULL) {
        return -1;
    }

    char tmp[PATH_MAX];
    int ret;

    // prepare a tmp file path
    ret = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    //failed or given path length too long
    if (ret < 0 || ret >= (int)sizeof(tmp)) {
        return -1;
    }

    // open tmp file, O_TRUNC to clean the old tmp
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        perror("snapshot open");
        return -1;
    }

    snapshot_ctx_t ctx = {
        .fd = fd,
        .used = 0,
        .crc = 0,
    };

    // header: magic + version
    uint8_t version = KVS_SNAPSHOT_VERSION;
    if (write_bytes(&ctx, KVS_SNAPSHOT_MAGIC, 4) != 0 || write_bytes(&ctx, &version, sizeof(version)) != 0) {
        return snapshot_save_fail(fd, tmp);
    }

    // one section per engine: [engine u8], its records, [section end u32]. Every engine goes
    // into the same file, so one rename makes all of them visible at once
    uint32_t section_end = KVS_SNAPSHOT_SECTION_END;
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        uint8_t engine = (uint8_t)eng;
        if (write_bytes(&ctx, &engine, sizeof(engine)) != 0 ||
            kvs_engine_traversal(eng, snapshot_write_cb, &ctx) != 0 ||
            write_bytes(&ctx, &section_end, sizeof(section_end)) != 0) {
            return snapshot_save_fail(fd, tmp);
        }
    }

    // EOF
    uint8_t eof = KVS_SNAPSHOT_EOF;
    if (write_bytes(&ctx, &eof, sizeof(eof)) != 0) {
        return snapshot_save_fail(fd, tmp);
    }

    // checksum
    uint32_t crc = ctx.crc;
    if (write_bytes(&ctx, &crc, sizeof(crc)) != 0 || flush_buf(&ctx) != 0 || kvs_uring_fsync(fd) != 0) {
        return snapshot_save_fail(fd, tmp);
    }

    if (close(fd) != 0) {
        return snapshot_save_fail(-1, tmp);
    }

    if (rename(tmp, path) != 0) {
        return snapshot_save_fail(-1, tmp);
    }

    if (fsync_dir(path) != 0) {
        perror("snapshot fsync dir");
        return -1;
    }

    return 0;
}

int kvs_snapshot_load(const char *path) {
    if (path == NULL) {
        return -1;
    }

    struct kvs_map m;
    int ret = kvs_map_open(path, &m);
    if (ret == 1) {
        return 1; // no such file
    }
    if (ret < 0) {
        perror("snapshot load open");
        return -1;
    }

    // header: magic + version
    const char *magic = kvs_map_take(&m, 4);
    const uint8_t *version = kvs_map_take(&m, 1);
    if (magic == NULL || version == NULL) {
        return snapshot_load_fail(&m, "truncated header");
    }
    if (memcmp(magic, KVS_SNAPSHOT_MAGIC, 4) != 0) {
        return snapshot_load_fail(&m, "bad magic, not a snapshot file");
    }
    if (*version != KVS_SNAPSHOT_VERSION) {
        return snapshot_load_fail(&m, "Version number incorrect.");
    }

    // sections until EOF: [engine u8] then records until the section end marker
    uint32_t count = 0;
    for (;;) {
        const uint8_t *op = kvs_map_take(&m, 1);
        if (op == NULL) {
            return snapshot_load_fail(&m, "truncated, no EOF");
        }
        if (*op == KVS_SNAPSHOT_EOF) {
            break;
        }
        if (*op >= KVS_ENGINE_END) {
            return snapshot_load_fail(&m, "bad engine");
        }
        int engine = *op;

        for (;;) {
            // the next u32 is the section end marker or the klen of a record
            uint32_t klen;
            if (take_u32(&m, &klen) < 0) {
                return snapshot_load_fail(&m, "truncated section");
            }
            if (klen == KVS_SNAPSHOT_SECTION_END) {
                break;
            }
            const char *key = kvs_map_take(&m, klen);
            if (key == NULL) {
                return snapshot_load_fail(&m, "bad key");
            }
            uint32_t vlen;
            const char *value = take_string(&m, &vlen);
            if (value == NULL) {
                return snapshot_load_fail(&m, "bad value");
            }

            // the engine copies key and value, so they do not depend on the mapping
            if (kvs_engine_set(engine, key, klen, value, vlen) != 0) {
                return snapshot_load_fail(&m, "kvs engine set failed");
            }
            count++;
        }
    }

    // crc of every byte from the magic to the EOF byte. Like Redis: not checked with
    // snapshot-checksum no, nor when the file holds 0 (it was saved with snapshot-checksum no)
    size_t crc_offset = m.pos;
    uint32_t crc_in_file;
    if (take_u32(&m, &crc_in_file) < 0) {
        return snapshot_load_fail(&m, "missing crc");
    }
    if (g_checksum) {
        if (crc_in_file == 0) {
            fprintf(stderr, "snapshot: %s was saved with snapshot-checksum no, crc not checked\n", path);
        } else if (crc32_update(0, m.data, crc_offset) != crc_in_file) {
            return snapshot_load_fail(&m, "crc mismatch, file is corrupt");
        }
    }
    if (m.pos != m.len) {
        return snapshot_load_fail(&m, "trailing bytes after crc");
    }

    kvs_map_close(&m);
    printf("snapshot loaded: %u keys from %s\n", count, path);
    return 0;

}
