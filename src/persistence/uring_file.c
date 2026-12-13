#include <errno.h>
#include <liburing.h>

#include "persistence/uring_file.h"

#define RING_ENTRIES  4                    // only one request at a time is ever in the ring
#define MAX_WRITE_LEN (1024 * 1024 * 1024) // one request's length is 32 bits: write in parts of 1 GB

static struct io_uring ring;
static int             ring_ready = 0; // the ring is created by the first request

static struct io_uring_sqe *new_request(void) {
    if (!ring_ready) {
        int ret = io_uring_queue_init(RING_ENTRIES, &ring, 0);
        if (ret < 0) {
            errno = -ret;
            return NULL;
        }
        ring_ready = 1;
    }
    return io_uring_get_sqe(&ring); // never NULL: the request before this one is finished
}

// submit the request and wait for it. >= 0: its result, -1: error (errno)
static int submit_and_wait(void) {
    struct io_uring_cqe *cqe;

    int ret = io_uring_submit(&ring);
    if (ret >= 0) {
        ret = io_uring_wait_cqe(&ring, &cqe);
    }
    if (ret < 0) {
        // the request may still be running: drop the ring, so that the next request
        // does not take this one's result for its own
        io_uring_queue_exit(&ring);
        ring_ready = 0;
        errno      = -ret;
        return -1;
    }

    int res = cqe->res;
    io_uring_cqe_seen(&ring, cqe);
    if (res < 0) {
        errno = -res;
        return -1;
    }
    return res;
}

int kvs_uring_write(int fd, const void *buf, size_t len, off_t offset) {
    const char *p = buf;
    while (len > 0) {
        struct io_uring_sqe *sqe = new_request();
        if (sqe == NULL) {
            return -1;
        }
        io_uring_prep_write(sqe, fd, p, len < MAX_WRITE_LEN ? len : MAX_WRITE_LEN, offset);

        int n = submit_and_wait();
        if (n < 0) {
            return -1;
        }
        if (n == 0) { // no progress: do not try forever
            errno = EIO;
            return -1;
        }

        // it may have written only a part: go on with the rest
        p += n;
        len -= (size_t)n;
        if (offset >= 0) {
            offset += n;
        }
    }
    return 0;
}

int kvs_uring_fsync(int fd) {
    struct io_uring_sqe *sqe = new_request();
    if (sqe == NULL) {
        return -1;
    }
    io_uring_prep_fsync(sqe, fd, 0);
    return submit_and_wait() < 0 ? -1 : 0;
}
