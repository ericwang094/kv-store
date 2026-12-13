#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common/kvs_buf.h"
#include "net/net.h"
#include "persistence/persist.h"
#include "persistence/uring_file.h"
#include "protocol/resp.h"
#include "replication/repl.h"

#define REPL_IO_CHUNK (64 * 1024)

// ---------------- master side ----------------

int kvs_repl_handle_sync(int fd) {
    // single threaded: no write can run between the snapshot and this return,
    // so the snapshot is an exact point in time
    if (kvs_snapshot_save(KVS_REPL_SNAPSHOT_PATH) != 0) {
        return -1;
    }

    FILE *fp = fopen(KVS_REPL_SNAPSHOT_PATH, "rb");
    if (fp == NULL) {
        perror("repl snapshot open");
        return -1;
    }

    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || st.st_size > INT_MAX - 64) {
        fclose(fp);
        return -1;
    }
    long size = (long)st.st_size;

    if (net_repl_attach(fd) != 0) {
        fclose(fp);
        return -1;
    }

    char hdr[64];
    int  hlen = snprintf(hdr, sizeof(hdr), "FULLSYNC %ld\r\n", size);
    int  ret  = net_repl_append(fd, hdr, hlen);

    // copy the file in chunks straight into the connection's output buffer
    static char chunk[REPL_IO_CHUNK];
    long        left = size;
    while (ret == 0 && left > 0) {
        size_t n = left < REPL_IO_CHUNK ? (size_t)left : REPL_IO_CHUNK;
        if (read_exact(fp, chunk, n) != 0) {
            ret = -1;
            break;
        }
        ret = net_repl_append(fd, chunk, (int)n);
        left -= (long)n;
    }
    fclose(fp);

    if (ret != 0) {
        net_repl_detach(fd);
        return -1;
    }
    return 0;
}

void kvs_repl_propagate(const char *cmd, const char *key, size_t klen, const char *value, size_t vlen) {
    // a RESP array, so any key / value bytes reach the replica unchanged; the replica runs it
    // through the same protocol code as a client's command. One buffer reused for every write.
    static struct kvs_buf out;

    const char *argv[3]     = {cmd, key, value};
    size_t      argv_len[3] = {strlen(cmd), klen, vlen};
    int         argc        = value != NULL ? 3 : 2;

    kvs_buf_clear(&out);
    if (resp_add_command(&out, argc, argv, argv_len) != 0) {
        fprintf(stderr, "repl: out of memory, replicas may diverge\n");
        return;
    }
    net_repl_broadcast(out.data, out.len);
    kvs_buf_shrink(&out, 64 * 1024); // do not keep a big value's buffer around
}

// ---------------- replica side ----------------

static int send_all(int fd, const char *buf, int len) {
    int sent = 0;
    while (sent < len) {
        int n = send(fd, buf + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        sent += n;
    }
    return 0;
}

// read one line (up to '\n') one byte at a time, so nothing after the '\n'
// (the snapshot bytes) is taken out of the socket. Strips "\r\n".
// Returns the line length, -1 on error, disconnect, or a line longer than cap - 1.
static int read_line(int fd, char *line, int cap) {
    int i = 0;
    while (i < cap - 1) {
        char c;
        int  n = recv(fd, &c, 1, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        if (c == '\n') {
            if (i > 0 && line[i - 1] == '\r') {
                i--;
            }
            line[i] = '\0';
            return i;
        }
        line[i++] = c;
    }
    return -1;
}

static int connect_master(const char *host, int port) {
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int err = getaddrinfo(host, portstr, &hints, &res);
    if (err != 0) {
        fprintf(stderr, "replicaof: cannot resolve %s: %s\n", host, gai_strerror(err));
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        fprintf(stderr, "replicaof: cannot connect to %s:%d: %s\n", host, port, strerror(errno));
    }
    return fd;
}

// receive exactly len bytes into path and fsync it. 0 ok, -1 on error
static int recv_snapshot(int fd, const char *path, long len) {
    int file = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file < 0) {
        perror("replicaof: open snapshot file");
        return -1;
    }

    static char buf[REPL_IO_CHUNK];
    while (len > 0) {
        // MSG_WAITALL: wait until buf is full (or len bytes are there), so the writes are big
        size_t want = len < REPL_IO_CHUNK ? (size_t)len : REPL_IO_CHUNK;
        int    n    = recv(fd, buf, want, MSG_WAITALL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            fprintf(stderr, "replicaof: master closed during full sync (%ld bytes missing)\n", len);
            close(file);
            return -1;
        }
        if (kvs_uring_write(file, buf, (size_t)n, -1) != 0) {
            perror("replicaof: write snapshot file");
            close(file);
            return -1;
        }
        len -= n;
    }

    if (kvs_uring_fsync(file) != 0) {
        perror("replicaof: sync snapshot file");
        close(file);
        return -1;
    }
    close(file);
    return 0;
}

int kvs_repl_replicaof(const char *host, int port) {
    int fd = connect_master(host, port);
    if (fd < 0) {
        return -1;
    }

    if (send_all(fd, "SYNC\r\n", 6) != 0) {
        perror("replicaof: send SYNC");
        goto fail;
    }

    // "FULLSYNC <len>"
    char line[64];
    if (read_line(fd, line, sizeof(line)) < 0) {
        fprintf(stderr, "replicaof: no FULLSYNC header from master\n");
        goto fail;
    }

    char *end = NULL;
    long  len = -1;
    if (strncmp(line, "FULLSYNC ", 9) == 0) {
        errno = 0;
        len   = strtol(line + 9, &end, 10);
    }
    if (len < 0 || end == NULL || *end != '\0' || errno != 0) {
        fprintf(stderr, "replicaof: unexpected reply from master: '%s'\n", line);
        goto fail;
    }

    if (recv_snapshot(fd, KVS_REPL_SNAPSHOT_PATH, len) != 0) {
        goto fail;
    }

    // the engine is empty (the replica does not load its local files), so no clear is needed.
    // saving it locally is up to the caller (it depends on the persistence mode)
    if (kvs_snapshot_load(KVS_REPL_SNAPSHOT_PATH) != 0) {
        fprintf(stderr, "replicaof: snapshot from master is corrupt\n");
        goto fail;
    }

    printf("full sync from %s:%d done (%ld bytes)\n", host, port, len);
    return fd;

fail:
    close(fd);
    return -1;
}
