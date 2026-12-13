#include <errno.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <libgen.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "persistence/persist.h"
#include "persistence/uring_file.h"


uint32_t crc32_update(uint32_t crc, const void *data, size_t len) {
    const unsigned char *p = data;
    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1));
        }
    }

    return ~crc;
}

int fsync_dir(const char *path) {

    char buf[PATH_MAX];

    int ret;

    ret = snprintf(buf, sizeof(buf), "%s", path);

    // duplicate path to memory buffer.
    // if < 0, means writing failed
    // if >= (int)sizeof(buf), means the path lenth exceeds PATH_MAX,
    if (ret < 0 || ret >= (int)sizeof(buf)) {
        return -1;
    }

    const char *dir = dirname(buf);

    int dfd = open(dir, O_RDONLY);
    if (dfd < 0) {
        return -1;
    }

    ret = kvs_uring_fsync(dfd);
    close(dfd);

    return ret;
}

// 0 if exactly n bytes were read, -1 otherwise (check feof / ferror to tell why)
int read_exact(FILE *fp, void *buf, size_t n) {
    return fread(buf, 1, n, fp) == n ? 0 : -1;
}

int kvs_map_open(const char *path, struct kvs_map *m) {
    m->data = "";
    m->len  = 0;
    m->pos  = 0;

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return errno == ENOENT ? 1 : -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return -1;
    }
    if (st.st_size == 0) { // mmap refuses a length of 0
        close(fd);
        return 0;
    }

    void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd); // the mapping stays valid without it
    if (p == MAP_FAILED) {
        return -1;
    }
    madvise(p, (size_t)st.st_size, MADV_SEQUENTIAL); // only a hint: read ahead

    m->data = p;
    m->len  = (size_t)st.st_size;
    return 0;
}

const void *kvs_map_take(struct kvs_map *m, size_t n) {
    if (n > m->len - m->pos) {
        return NULL;
    }
    const char *p = m->data + m->pos;
    m->pos += n;
    return p;
}

void kvs_map_close(struct kvs_map *m) {
    if (m->len > 0) {
        munmap((void *)m->data, m->len);
    }
    m->data = "";
    m->len  = 0;
    m->pos  = 0;
}
