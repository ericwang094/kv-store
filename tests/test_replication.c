/*
 * Replication stage 1 (full sync) test client.
 *
 *   test_replication fill  <ip> <port> [n]        SET rk00001..rkN, 100-byte values
 *   test_replication sync  <ip> <port> [min_len]  act as a replica: SYNC, read the whole snapshot
 *   test_replication check <ip> <port> [n]        GET rk00001..rkN and compare the values
 *
 * Typical run (see .ai/replication-phase1.md):
 *   master:  kvstore_hash 9096                      -> fill 127.0.0.1 9096
 *                                                   -> sync 127.0.0.1 9096
 *   replica: kvstore_hash 9097 --replicaof 127.0.0.1 9096
 *                                                   -> check 127.0.0.1 9097
 *
 * Commands go in batches of BATCH and each batch's replies are read before the next
 * batch is sent. Sending everything first would deadlock: the server does either a
 * recv or a send per connection, so once our receive buffer is full of unread replies
 * its send blocks, it stops reading, and then our send blocks too.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

#include "net_util.h"

#define DEFAULT_KEYS  10000
#define MAX_KEYS      99999 // key format rk%05d
#define BATCH         100
#define VALUE_LEN     100   // + '\0' stays within one 128-byte mem_pool block
#define DEFAULT_MIN_SNAPSHOT (16 * 1024 + 1) // bigger than wbuffer (KVS_RESPONSE_MAX)

static void make_key(char *buf, int i) {
    sprintf(buf, "rk%05d", i);
}

// value of key i: i as a zero-padded VALUE_LEN-digit number
static void make_value(char *buf, int i) {
    sprintf(buf, "%0*d", VALUE_LEN, i);
}

static int cmd_fill(int connfd, int n) {
    static char batch[MAX_MSG_LENGTH];
    static char expect[MAX_MSG_LENGTH];
    char        key[16], value[VALUE_LEN + 1];

    for (int start = 1; start <= n; start += BATCH) {
        int blen = 0, elen = 0;
        for (int i = start; i < start + BATCH && i <= n; i++) {
            make_key(key, i);
            make_value(value, i);
            blen += sprintf(batch + blen, "SET %s %s\r\n", key, value);
            elen += sprintf(expect + elen, "OK\r\n");
        }
        // testcase exits on any non-OK reply (e.g. EXIST when the store is not empty)
        testcase(connfd, batch, expect, "fill");
    }

    printf("fill -> %d keys written\n", n);
    return 0;
}

static int cmd_check(int connfd, int n) {
    static char batch[MAX_MSG_LENGTH];
    static char expect[MAX_MSG_LENGTH];
    static char result[MAX_MSG_LENGTH + 1];
    char        key[16], value[VALUE_LEN + 1];

    for (int start = 1; start <= n; start += BATCH) {
        int blen = 0, elen = 0;
        for (int i = start; i < start + BATCH && i <= n; i++) {
            make_key(key, i);
            make_value(value, i);
            blen += sprintf(batch + blen, "GET %s\r\n", key);
            elen += sprintf(expect + elen, "%s\r\n", value);
        }

        send_msg(connfd, batch, blen);
        recv_msg(connfd, result, elen);

        if (strcmp(result, expect) == 0) {
            continue;
        }

        // report the first key whose reply differs
        char *got = result, *want = expect;
        for (int i = start; i < start + BATCH && i <= n; i++) {
            char *got_end  = strstr(got, "\r\n");
            char *want_end = strstr(want, "\r\n");
            int   glen     = got_end ? (int)(got_end - got) : (int)strlen(got);
            int   wlen     = (int)(want_end - want);
            if (glen != wlen || strncmp(got, want, wlen) != 0) {
                make_key(key, i);
                printf("==> FAILED -> check, key %s: got '%.*s', want '%.*s'\n", key, glen, got, wlen, want);
                exit(1);
            }
            got  = got_end + 2;
            want = want_end + 2;
        }
        printf("==> FAILED -> check, replies differ (batch starting at %d)\n", start);
        exit(1);
    }

    printf("check -> %d keys match\n", n);
    return 0;
}

// read one line byte by byte so nothing after '\n' is consumed; strips "\r\n"
static int read_line(int fd, char *line, int cap) {
    int i = 0;
    while (i < cap - 1) {
        char c;
        if (recv(fd, &c, 1, 0) != 1) {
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

static int cmd_sync(const char *ip, unsigned short port, long min_len) {
    int connfd = connect_tcp_server(ip, port);
    if (connfd < 0) {
        exit(1);
    }

    send_msg(connfd, "SYNC\r\n", 6);

    char line[64];
    if (read_line(connfd, line, sizeof(line)) < 0) {
        printf("==> FAILED -> sync, no FULLSYNC header\n");
        exit(1);
    }

    char *end = NULL;
    long  len = -1;
    if (strncmp(line, "FULLSYNC ", 9) == 0) {
        len = strtol(line + 9, &end, 10);
    }
    if (len < 0 || end == NULL || *end != '\0') {
        printf("==> FAILED -> sync, bad header '%s'\n", line);
        exit(1);
    }
    if (len < min_len) {
        printf("==> FAILED -> sync, snapshot is %ld bytes, want >= %ld (fill more keys)\n", len, min_len);
        exit(1);
    }

    // read exactly len bytes, the way a replica does
    static char buf[64 * 1024];
    char        magic[4];
    long        got = 0;
    while (got < len) {
        long want = len - got < (long)sizeof(buf) ? len - got : (long)sizeof(buf);
        int  n    = recv(connfd, buf, want, 0);
        if (n <= 0) {
            printf("==> FAILED -> sync, snapshot cut short: %ld of %ld bytes\n", got, len);
            exit(1);
        }
        for (int i = 0; i < n && got + i < 4; i++) {
            magic[got + i] = buf[i];
        }
        got += n;
    }
    if (len < 4 || memcmp(magic, "KVS1", 4) != 0) {
        printf("==> FAILED -> sync, snapshot does not start with KVS1\n");
        exit(1);
    }
    close(connfd);

    // dropping the replica link must leave the master working
    int probe = connect_tcp_server(ip, port);
    if (probe < 0) {
        exit(1);
    }
    testcase(probe, "EXIST __sync_probe__\r\n", "NO EXIST\r\n", "sync-master-alive");
    close(probe);

    printf("sync -> FULLSYNC %ld bytes received, master still serving\n", len);
    return 0;
}

int main(int argc, char *argv[]) {
    if (argc < 4 || argc > 5) {
        printf("usage: %s fill|check <ip> <port> [n]\n", argv[0]);
        printf("       %s sync <ip> <port> [min_snapshot_bytes]\n", argv[0]);
        return -1;
    }

    const char    *cmd  = argv[1];
    const char    *ip   = argv[2];
    unsigned short port = (unsigned short)atoi(argv[3]);

    // check the command before connecting: with it missing, every argument shifts by one
    // ("test_replication 127.0.0.1 9999 10000" would try to connect to ip "9999")
    if (strcmp(cmd, "fill") != 0 && strcmp(cmd, "check") != 0 && strcmp(cmd, "sync") != 0) {
        printf("unknown command '%s' (want fill, check or sync)\n", cmd);
        return -1;
    }

    if (strcmp(cmd, "sync") == 0) {
        long min_len = argc == 5 ? atol(argv[4]) : DEFAULT_MIN_SNAPSHOT;
        return cmd_sync(ip, port, min_len);
    }

    int n = argc == 5 ? atoi(argv[4]) : DEFAULT_KEYS;
    if (n < 1 || n > MAX_KEYS) {
        printf("n must be in 1..%d\n", MAX_KEYS);
        return -1;
    }

    int connfd = connect_tcp_server(ip, port);
    if (connfd < 0) {
        return -1;
    }

    int ret;
    if (strcmp(cmd, "fill") == 0) {
        ret = cmd_fill(connfd, n);
    } else if (strcmp(cmd, "check") == 0) {
        ret = cmd_check(connfd, n);
    } else {
        printf("unknown command '%s'\n", cmd);
        ret = -1;
    }

    close(connfd);
    return ret;
}
