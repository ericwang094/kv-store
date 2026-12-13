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

#define KVS_SNAPSHOT_COUNT_OFFSET 5 // magic(4) + version(1)
#define KVS_SNAPSHOT_BUF_SIZE (64 * 1024)

// Small pieces are collected here and written together. It is the only memory a save needs,
// however much data there is. Only one save runs at a time, so one buffer is enough
static char g_save_buf[KVS_SNAPSHOT_BUF_SIZE];

typedef struct snapshot_ctx_s {
    int fd;
    size_t used;      // bytes waiting in g_save_buf
    uint32_t crc;
    uint32_t count;   // records written so far, all engines
    uint8_t engine;   // engine being traversed: written in front of each record
} snapshot_ctx_t;

// write what is waiting in g_save_buf to the file
static int flush_buf(snapshot_ctx_t *ctx) {
    if (kvs_uring_write(ctx->fd, g_save_buf, ctx->used, -1) != 0) {
        return -1;
    }
    ctx->used = 0;
    return 0;
}

static int put_bytes(snapshot_ctx_t *ctx, const void *data, size_t len) {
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

// put_bytes for the records, which the crc covers
static int write_bytes(snapshot_ctx_t *ctx, const void *data, size_t len) {
    if (put_bytes(ctx, data, len) != 0) {
        return -1;
    }

    ctx->crc = crc32_update(ctx->crc, data, len);
    return 0;
}

// key / value are binary safe: their lengths come from the engine, never from strlen
static int snapshot_write_cb(const char *key, size_t klen, const char *value, size_t vlen, void *ctx) {
    snapshot_ctx_t *ss_ctx = ctx;
    uint32_t k_len = (uint32_t)klen;
    uint32_t v_len = (uint32_t)vlen;

    if (write_bytes(ss_ctx, &ss_ctx->engine, sizeof(ss_ctx->engine)) < 0 ||
        write_bytes(ss_ctx, &k_len, sizeof(k_len)) < 0 ||
        write_bytes(ss_ctx, key, k_len) < 0 ||
        write_bytes(ss_ctx, &v_len, sizeof(v_len)) < 0 ||
        write_bytes(ss_ctx, value, v_len) < 0) {

        return -1;
    }

    ss_ctx->count++;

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
static const char *take_string(struct kvs_map *m, uint32_t *len_out, uint32_t *crc) {
    uint32_t len;
    if (take_u32(m, &len) < 0) {
        return NULL;
    }

    const char *s = kvs_map_take(m, len);
    if (s == NULL) {
        return NULL;
    }

    *crc = crc32_update(*crc, &len, sizeof(len));
    *crc = crc32_update(*crc, s, len);
    *len_out = len;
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
        .count = 0,
        .engine = 0,
    };

    // magic + version + count placeholder
    uint8_t version = KVS_SNAPSHOT_VERSION;
    if (put_bytes(&ctx, KVS_SNAPSHOT_MAGIC, 4) != 0 ||
        put_bytes(&ctx, &version, sizeof(version)) != 0 ||
        put_bytes(&ctx, &ctx.count, sizeof(ctx.count)) != 0) {
        return snapshot_save_fail(fd, tmp);
    }

    // every engine goes into the same file, so one rename makes all of them visible at once
    for (int eng = KVS_ENGINE_START; eng < KVS_ENGINE_END; eng++) {
        ctx.engine = (uint8_t)eng;
        if (kvs_engine_traversal(eng, snapshot_write_cb, &ctx) != 0) {
            return snapshot_save_fail(fd, tmp);
        }
    }

    if (put_bytes(&ctx, &ctx.crc, sizeof(ctx.crc)) != 0 || flush_buf(&ctx) != 0) {
        return snapshot_save_fail(fd, tmp);
    }

    // go back to position 5 to fill in the real count, then flush everything to the disk
    if (kvs_uring_write(fd, &ctx.count, sizeof(ctx.count), KVS_SNAPSHOT_COUNT_OFFSET) != 0 ||
        kvs_uring_fsync(fd) != 0) {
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

    // read header
    const char *magic = kvs_map_take(&m, 4);
    const uint8_t *version = kvs_map_take(&m, 1);
    uint32_t count;
    if (magic == NULL || version == NULL || take_u32(&m, &count) < 0) {
        return snapshot_load_fail(&m, "truncated header");
    }

    if (memcmp(magic, KVS_SNAPSHOT_MAGIC, 4) != 0) {
        return snapshot_load_fail(&m, "bad magic, not a snapshot file");
    }

    if (*version != KVS_SNAPSHOT_VERSION) {
        return snapshot_load_fail(&m, "Unsupported version");
    }

    // read data entry by entry and put it into kvs engine
    uint32_t crc = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *engine = kvs_map_take(&m, 1);
        if (engine == NULL) {
            return snapshot_load_fail(&m, "truncated record");
        }
        if (*engine >= KVS_ENGINE_END) {
            return snapshot_load_fail(&m, "bad engine");
        }
        crc = crc32_update(crc, engine, 1);

        uint32_t klen, vlen;
        const char *key = take_string(&m, &klen, &crc);
        if (key == NULL) {
            return snapshot_load_fail(&m, "bad key");
        }

        const char *value = take_string(&m, &vlen, &crc);
        if (value == NULL) {
            return snapshot_load_fail(&m, "bad value");
        }

        // the engine copies key and value, so they do not depend on the mapping
        if (kvs_engine_set(*engine, key, klen, value, vlen) != 0) {
            return snapshot_load_fail(&m, "kvs engine set failed");
        }
    }

    // read checksum and validation
    uint32_t crc_in_file;
    if (take_u32(&m, &crc_in_file) < 0) {
        return snapshot_load_fail(&m, "missing crc");
    }

    if (crc != crc_in_file) {
        return snapshot_load_fail(&m, "crc mismatch, file is corrupt");
    }

    if (m.pos != m.len) {
        return snapshot_load_fail(&m, "trailing bytes after crc");
    }

    kvs_map_close(&m);
    printf("snapshot loaded: %u keys from %s\n", count, path);
    return 0;

}
