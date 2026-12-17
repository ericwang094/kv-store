#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h> // strncasecmp

#include "protocol/resp.h"

// ---------------- parsing ----------------

// index of the '\n' ending the line that starts at buf[start], -1 if it has not arrived yet
static ssize_t find_nl(const char *buf, size_t len, size_t start) {
    const char *nl = memchr(buf + start, '\n', len - start);
    return nl != NULL ? nl - buf : -1;
}

// strict decimal: optional '-', then 1..18 digits and nothing else. 0 ok, -1 not a number
static int parse_number(const char *s, size_t n, long long *out) {
    int neg = 0;
    if (n > 0 && s[0] == '-') {
        neg = 1;
        s++;
        n--;
    }
    if (n == 0 || n > 18) { // 18 digits always fit in a long long
        return -1;
    }
    long long v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return -1;
        }
        v = v * 10 + (s[i] - '0');
    }
    *out = neg ? -v : v;
    return 0;
}

/*
 * the "<c><number>\r\n" line at buf[start] (c is '*' or '$', already checked).
 * 1 number in *n and the index after the line in *next, 0 incomplete, -1 broken (*err set)
 */
static int read_number_line(const char *buf, size_t len, size_t start, long long *n, size_t *next,
                            const char **err, const char *bad) {
    ssize_t nl = find_nl(buf, len, start);
    if (nl < 0) {
        if (len - start > RESP_INLINE_MAX) {
            *err = bad;
            return -1;
        }
        return 0;
    }
    // at least <c>, one digit and '\r' before the '\n'
    if ((size_t)nl < start + 3 || buf[nl - 1] != '\r' ||
        parse_number(buf + start + 1, (size_t)nl - 1 - (start + 1), n) != 0) {
        *err = bad;
        return -1;
    }
    *next = (size_t)nl + 1;
    return 1;
}

// *<count>\r\n then count times $<len>\r\n<len bytes>\r\n
static ssize_t parse_multibulk(const char *buf, size_t len, const struct resp_limits *lim,
                               struct resp_cmd *cmd, const char **err) {
    long long count;
    size_t    p;
    int       r = read_number_line(buf, len, 0, &count, &p, err, "Protocol error: invalid multibulk length");
    if (r <= 0) {
        return r;
    }
    if (count > INT_MAX) {
        *err = "Protocol error: invalid multibulk length";
        return -1;
    }
    cmd->argc = 0;
    if (count <= 0) {
        return (ssize_t)p; // *0 / *-1: an empty command, nothing to run (like Redis)
    }

    for (long long i = 0; i < count; i++) {
        if (p >= len) {
            return 0;
        }
        if (buf[p] != '$') {
            *err = "Protocol error: expected '$'";
            return -1;
        }

        long long blen;
        r = read_number_line(buf, len, p, &blen, &p, err, "Protocol error: invalid bulk length");
        if (r <= 0) {
            return r;
        }
        if (blen < 0 || (lim != NULL && (unsigned long long)blen > lim->max_bulk)) {
            *err = "Protocol error: invalid bulk length";
            return -1;
        }

        size_t n = (size_t)blen;
        if (len - p < n + 2) {
            return 0; // the bytes (or their \r\n) have not all arrived
        }
        if (buf[p + n] != '\r' || buf[p + n + 1] != '\n') {
            *err = "Protocol error: bulk string not terminated by CRLF";
            return -1;
        }
        if (i < KVS_MAX_ARGS) {
            cmd->argv[i]     = buf + p;
            cmd->argv_len[i] = n;
        }
        p += n + 2;
    }

    cmd->argc = (int)count;
    return (ssize_t)p;
}

// one line of words separated by spaces / tabs, ending with '\n' (a '\r' before it is dropped)
static ssize_t parse_inline(const char *buf, size_t len, struct resp_cmd *cmd, const char **err) {
    ssize_t nl = find_nl(buf, len, 0);
    if (nl < 0) {
        if (len > RESP_INLINE_MAX) {
            *err = "Protocol error: too big inline request";
            return -1;
        }
        return 0;
    }
    if (nl > RESP_INLINE_MAX) {
        *err = "Protocol error: too big inline request";
        return -1;
    }

    size_t end = (size_t)nl;
    if (end > 0 && buf[end - 1] == '\r') {
        end--;
    }

    cmd->argc = 0;
    size_t i  = 0;
    while (i < end) {
        while (i < end && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r')) {
            i++;
        }
        if (i == end) {
            break;
        }
        size_t start = i;
        while (i < end && buf[i] != ' ' && buf[i] != '\t' && buf[i] != '\r') {
            i++;
        }
        if (cmd->argc < KVS_MAX_ARGS) {
            cmd->argv[cmd->argc]     = buf + start;
            cmd->argv_len[cmd->argc] = i - start;
        }
        cmd->argc++; // more words than KVS_MAX_ARGS are only counted
    }
    return nl + 1;
}

ssize_t resp_parse(const char *buf, size_t len, const struct resp_limits *lim, struct resp_cmd *cmd,
                   const char **err) {
    if (len == 0) {
        return 0;
    }

    ssize_t n = buf[0] == '*' ? parse_multibulk(buf, len, lim, cmd, err) : parse_inline(buf, len, cmd, err);

    // still incomplete with more bytes than any allowed command: it would only keep growing
    if (n == 0 && lim != NULL && len > lim->max_request) {
        *err = "Protocol error: request too large";
        return -1;
    }
    return n;
}

int resp_arg_is(const struct resp_cmd *cmd, int i, const char *s) {
    if (i >= cmd->argc || i >= KVS_MAX_ARGS) {
        return 0;
    }
    size_t n = strlen(s);
    return cmd->argv_len[i] == n && strncasecmp(cmd->argv[i], s, n) == 0;
}

// ---------------- replies ----------------

int resp_add_status(struct kvs_buf *out, const char *status) {
    if (kvs_buf_append(out, "+", 1) != 0 || kvs_buf_append(out, status, strlen(status)) != 0 ||
        kvs_buf_append(out, "\r\n", 2) != 0) {
        return -1;
    }
    return 0;
}

int resp_add_error(struct kvs_buf *out, const char *fmt, ...) {
    char    msg[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return -1;
    }
    if ((size_t)n >= sizeof(msg)) {
        n = sizeof(msg) - 1; // truncated
    }
    // an error is one line: a client's bytes in it (e.g. an unknown command name) must not
    // break the reply apart
    for (int i = 0; i < n; i++) {
        if (msg[i] == '\r' || msg[i] == '\n') {
            msg[i] = ' ';
        }
    }
    if (kvs_buf_append(out, "-", 1) != 0 || kvs_buf_append(out, msg, (size_t)n) != 0 ||
        kvs_buf_append(out, "\r\n", 2) != 0) {
        return -1;
    }
    return 0;
}

int resp_add_int(struct kvs_buf *out, long long v) {
    char line[32];
    int  n = snprintf(line, sizeof(line), ":%lld\r\n", v);
    return kvs_buf_append(out, line, (size_t)n);
}

int resp_add_bulk(struct kvs_buf *out, const char *data, size_t len) {
    char head[32];
    int  n = snprintf(head, sizeof(head), "$%zu\r\n", len);
    if (kvs_buf_append(out, head, (size_t)n) != 0 || kvs_buf_append(out, data, len) != 0 ||
        kvs_buf_append(out, "\r\n", 2) != 0) {
        return -1;
    }
    return 0;
}

int resp_add_nil(struct kvs_buf *out) {
    return kvs_buf_append(out, "$-1\r\n", 5);
}

int resp_add_command(struct kvs_buf *out, int argc, const char *const argv[], const size_t argv_len[]) {
    char head[32];
    int  n = snprintf(head, sizeof(head), "*%d\r\n", argc);
    if (kvs_buf_append(out, head, (size_t)n) != 0) {
        return -1;
    }
    for (int i = 0; i < argc; i++) {
        if (resp_add_bulk(out, argv[i], argv_len[i]) != 0) {
            return -1;
        }
    }
    return 0;
}
