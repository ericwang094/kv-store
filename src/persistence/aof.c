#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "command/command.h"
#include "common/kvs_buf.h"
#include "persistence/persist.h"
#include "persistence/uring_file.h"
#include "protocol/resp.h"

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

    // a new (empty) file: make its directory entry durable. There is no header to write
    if (st.st_size == 0 && fsync_dir(path) != 0) {
        perror("aof fsync dir");
        close(fd);
        return -1;
    }

    g_aof_fd = fd;
    return 0;
}

int kvs_aof_append(const char *cmd, const char *key, size_t klen, const char *value, size_t vlen) {
    if (g_aof_fd < 0) {
        return 0;
    }
    if (cmd == NULL || key == NULL) {
        return -1;
    }

    // the same RESP array a replica gets for this write (kvs_repl_propagate).
    // One buffer reused for every write
    static struct kvs_buf out;

    const char *argv[3]     = {cmd, key, value};
    size_t      argv_len[3] = {strlen(cmd), klen, vlen};
    int         argc        = value != NULL ? 3 : 2; // DEL has no value

    kvs_buf_clear(&out);
    if (resp_add_command(&out, argc, argv, argv_len) != 0) {
        fprintf(stderr, "aof append: out of memory\n");
        return -1;
    }

    int ret = 0;
    if (kvs_uring_write(g_aof_fd, out.data, out.len, -1) < 0 || kvs_uring_fsync(g_aof_fd) != 0) {
        perror("aof append");
        ret = -1;
    }
    kvs_buf_shrink(&out, 64 * 1024); // do not keep a big value's buffer around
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

    // drop every command. fd is O_APPEND, so the next write goes to the
    // new end of file automatically, no lseek needed
    if (ftruncate(g_aof_fd, 0) != 0 || kvs_uring_fsync(g_aof_fd) != 0) {
        perror("aof reset");
        return -1;
    }
    return 0;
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

int kvs_aof_load(const char *path, int load_truncated) {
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

    size_t   pos = 0; // end of the last complete command
    uint32_t applied = 0, skipped = 0;

    while (pos < m.len) {
        // only RESP arrays are written; an inline command here means the file is damaged
        if (m.data[pos] != '*') {
            return aof_load_fail(&m, "expected '*' (a RESP array)", pos);
        }

        struct resp_cmd cmd;
        const char     *err = NULL;
        ssize_t         n   = resp_parse(m.data + pos, m.len - pos, NULL, &cmd, &err);
        if (n == 0) {
            break; // the file ends inside this command: the tail was cut, handled below
        }
        if (n < 0) {
            return aof_load_fail(&m, err, pos);
        }

        // a write command of the command table, with its argument count
        const struct kvs_command *c = kvs_find_command(cmd.argv[0], cmd.argv_len[0]);
        if (c == NULL) {
            return aof_load_fail(&m, "unknown command", pos);
        }
        if (!kvs_is_write(c->op)) {
            return aof_load_fail(&m, "not a write command", pos);
        }
        if (cmd.argc != c->argc) {
            return aof_load_fail(&m, "wrong number of arguments", pos);
        }

        // the engine copies key and value, so they do not depend on the mapping
        const char *value = cmd.argc > 2 ? cmd.argv[2] : NULL;
        size_t      vlen  = cmd.argc > 2 ? cmd.argv_len[2] : 0;
        ret = kvs_command_exec_write(c, cmd.argv[1], cmd.argv_len[1], value, vlen);
        if (ret < 0) {
            return aof_load_fail(&m, "engine rejected command", pos);
        }
        // > 0: SET on an existing key, MOD/DEL on a missing key
        if (ret == 0) {
            applied++;
        } else {
            skipped++;
        }

        pos += (size_t)n;
    }

    size_t file_end = m.len;
    kvs_map_close(&m); // before truncating: a mapping must not reach past the end of its file

    // the last command is incomplete (a crash while appending it)
    if (pos < file_end) {
        // no: refuse, the file stays as it is
        if (!load_truncated) {
            fprintf(stderr,
                    "aof ends with an incomplete command at offset %zu (%zu bytes): fix the file, or set "
                    "aof-load-truncated yes\n",
                    pos, file_end - pos);
            return -1;
        }
        // yes: drop it, so new appends start right after the last complete command
        fprintf(stderr, "aof: last command is incomplete, dropping %zu bytes at offset %zu\n",
                file_end - pos, pos);
        if (aof_truncate(path, (off_t)pos) != 0) {
            return -1;
        }
    }

    printf("aof replayed: %u applied, %u skipped from %s\n", applied, skipped, path);
    return 0;
}
