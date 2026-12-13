#ifndef __KVS_RESP_H__
#define __KVS_RESP_H__

#include <stddef.h>
#include <sys/types.h> // ssize_t

#include "common/kvs_buf.h"

/*
 * RESP (REdis Serialization Protocol), the protocol redis-cli / hiredis / redis-benchmark speak.
 *
 * Requests come in two forms; the first byte of each command decides:
 *   '*'   RESP: an array of bulk strings, every argument sent with its length, so it may hold
 *         any bytes (spaces, "\r\n", '\0'):  *3\r\n$4\r\nHSET\r\n$4\r\nname\r\n$5\r\nhello\r\n
 *   else  inline: one line of words separated by spaces, ending with '\n' (e.g. typed in nc):
 *         HSET name hello\r\n
 * Replies are always RESP:
 *   +OK\r\n           status          -ERR ...\r\n   error
 *   :1\r\n            integer         $5\r\nhello\r\n  bulk string     $-1\r\n  nil (no value)
 */

// the most arguments any command has, command name included: "HSET key value" (see commands[]
// in kvstore.c). Only the size of resp_cmd.argv: a command with more arguments is still parsed
// to its end, argc counts them all, and the command layer replies "wrong number of arguments".
#define KVS_MAX_ARGS 3

// longest inline line, and longest "*<n>" / "$<n>" line, before the request counts as broken
#define RESP_INLINE_MAX (64 * 1024)

// one parsed command. argv[i] points into the parsed buffer (nothing is copied, nothing in
// the buffer is changed) and is NOT '\0' terminated: always use argv_len[i]
struct resp_cmd {
    int         argc; // arguments in the request (may be > KVS_MAX_ARGS; 0: empty line / *0)
    const char *argv[KVS_MAX_ARGS];
    size_t      argv_len[KVS_MAX_ARGS];
};

struct resp_limits {
    size_t max_bulk;    // longest single argument ($<n>)
    size_t max_request; // a command still incomplete after this many bytes is refused
};

/**
 * Parse the command at the start of buf[0..len).
 * Returns > 0: a complete command, that many bytes long, is in *cmd
 *           0: incomplete, wait for more bytes (nothing in *cmd)
 *          -1: protocol error, *err says why. The stream cannot be trusted any more: reply
 *              the error and close the connection (what Redis does)
 */
ssize_t resp_parse(const char *buf, size_t len, const struct resp_limits *lim, struct resp_cmd *cmd,
                   const char **err);

// argument i is s (ASCII, case-insensitive, like Redis command names)
int resp_arg_is(const struct resp_cmd *cmd, int i, const char *s);

// append one reply to out. 0 ok, -1 out of memory
int resp_add_status(struct kvs_buf *out, const char *status);           // +status
int resp_add_error(struct kvs_buf *out, const char *fmt, ...)           // -message (printf style)
    __attribute__((format(printf, 2, 3)));
int resp_add_int(struct kvs_buf *out, long long n);                      // :n
int resp_add_bulk(struct kvs_buf *out, const char *data, size_t len);   // $len data
int resp_add_nil(struct kvs_buf *out);                                   // $-1

// append a command as a RESP array of bulk strings (used to send writes to replicas)
int resp_add_command(struct kvs_buf *out, int argc, const char *const argv[], const size_t argv_len[]);

#endif
