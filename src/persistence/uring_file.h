#ifndef __URING_FILE_H__
#define __URING_FILE_H__

#include <stddef.h>
#include <sys/types.h>

/*
 * Write files through io_uring. Both functions block until the kernel has finished, so they are
 * used like write / fsync. Not thread safe (one ring for the whole process).
 * Both return 0 on success, -1 on error with errno set.
 */

// write all len bytes at offset; offset -1: at the current position, like write()
// (on a file opened with O_APPEND always at its end)
int kvs_uring_write(int fd, const void *buf, size_t len, off_t offset);

// like fsync(): the file's data is on the disk when it returns
int kvs_uring_fsync(int fd);

#endif
