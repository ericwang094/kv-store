/*
 * Replication stage 1 (full sync) test client.
 *
 *   test_replication fill  <ip> <port> [n]        SET rk00001..rkN, 100-byte values
 *   test_replication sync  <ip> <port> [min_len]  act as a replica: SYNC, read the whole snapshot
 *   test_replication check <ip> <port> [n]        GET rk00001..rkN and compare the values
 *
 * Stage 2 (incremental propagation, see .ai/replication-phase2.md):
 *   test_replication stream <master_ip> <master_port> <replica_ip> <replica_port> [n]
 *       SET n keys on the master, MOD the first half, DEL the last 10, then wait until
 *       the replica shows exactly that
 *   test_replication readonly <replica_ip> <replica_port>
 *       clients may not write to a replica (ERROR READONLY) nor SYNC from it
 *   test_replication syncstream <master_ip> <master_port> [n]
 *       act as a replica that does not read at first: SYNC, write n keys through another
 *       connection, then expect FULLSYNC + snapshot followed by exactly those n SETs, in order
 *
 * stream and syncstream use keys tagged with the process id, so they can be rerun
 * against the same master.
 *
 * Every command picks its engine from the key number: key i goes to engine
 * prefixes[i % 4] (ASET / HSET / RBSET / SSET ...), so all four engines replicate.
 *
 * Typical run (see .ai/replication-phase1.md):
 *   master:  kvstore --config m.conf   (port 9096)                     -> fill 127.0.0.1 9096
 *                                                                     -> sync 127.0.0.1 9096
 *   replica: kvstore --config r.conf   (port 9097, role replica,
 *                                       master-ip 127.0.0.1, master-port 9096)
 *                                                                     -> check 127.0.0.1 9097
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
#include <time.h>

#include "net_util.h"

#define READONLY_REPLY "-READONLY You can't write against a read only replica.\r\n"
#define DEFAULT_KEYS  10000
#define MAX_KEYS      99999 // key format rk%05d
#define BATCH         100
#define VALUE_LEN     100   // + '\0' stays within one 128-byte mem_pool block
#define DEFAULT_MIN_SNAPSHOT (16 * 1024 + 1) // more than one 16 KB batch of replies
#define DEFAULT_STREAM_KEYS 1000
#define STREAM_DEL_LAST     10   // stream: how many keys at the end get deleted
#define MOD_DELTA           500000 // modified value of key i: make_value(i + MOD_DELTA)
#define WAIT_TRIES          50   // stream: poll the replica every 100 ms, 5 s in total

// the RESP reply GET gives for value: "$<len>\r\n<value>\r\n", or "$-1\r\n" (nil) for NULL.
// Written to buf; returns its length
static int bulk_reply(char *buf, const char *value) {
    if (value == NULL) {
        return sprintf(buf, "$-1\r\n");
    }
    return sprintf(buf, "$%zu\r\n%s\r\n", strlen(value), value);
}

// command prefix of each engine: A array, H hash, RB rbtree, S skiplist
static const char *prefixes[] = {"A", "H", "RB", "S"};
#define NUM_ENGINES ((int)(sizeof(prefixes) / sizeof(prefixes[0])))

// engine of key i: the keys are spread over all four engines
static const char *prefix_of(int i) {
    return prefixes[i % NUM_ENGINES];
}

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
            blen += sprintf(batch + blen, "%sSET %s %s\r\n", prefix_of(i), key, value);
            elen += sprintf(expect + elen, "+OK\r\n");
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
            blen += sprintf(batch + blen, "%sGET %s\r\n", prefix_of(i), key);
            elen += bulk_reply(expect + elen, value);
        }

        send_msg(connfd, batch, blen);
        recv_msg(connfd, result, elen);

        if (strcmp(result, expect) == 0) {
            continue;
        }

        // report the first key whose reply differs
        int  off = 0;
        char want[VALUE_LEN + 32];
        for (int i = start; i < start + BATCH && i <= n; i++) {
            make_value(value, i);
            int wlen = bulk_reply(want, value);
            if (strncmp(result + off, want, wlen) != 0) {
                make_key(key, i);
                printf("==> FAILED -> check, key %s: got '%.*s', want '%s'\n", key, wlen,
                       result + off, want);
                exit(1);
            }
            off += wlen;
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
    testcase(probe, "HEXIST __sync_probe__\r\n", ":0\r\n", "sync-master-alive");
    close(probe);

    printf("sync -> FULLSYNC %ld bytes received, master still serving\n", len);
    return 0;
}

// ---------------- stage 2 ----------------

static void sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

// key i of this run: tagged with the pid so reruns don't hit EXIST
static void make_tagged_key(char *buf, const char *tag, int i) {
    sprintf(buf, "%s%05d", tag, i);
}

/*
 * send "<prefix><op> key [value]" for keys from..to (values make_value(i + value_delta)) in
 * batches of BATCH, expecting OK for every one. op is SET, MOD or DEL; the prefix
 * (engine) comes from the key number, see prefix_of.
 */
static void write_range(int connfd, const char *op, const char *tag, int from, int to, int value_delta) {
    static char batch[MAX_MSG_LENGTH];
    static char expect[MAX_MSG_LENGTH];
    char        key[32], value[VALUE_LEN + 1];

    for (int start = from; start <= to; start += BATCH) {
        int blen = 0, elen = 0;
        for (int i = start; i < start + BATCH && i <= to; i++) {
            make_tagged_key(key, tag, i);
            if (strcmp(op, "DEL") == 0) {
                blen += sprintf(batch + blen, "%sDEL %s\r\n", prefix_of(i), key);
            } else {
                make_value(value, i + value_delta);
                blen += sprintf(batch + blen, "%s%s %s %s\r\n", prefix_of(i), op, key, value);
            }
            elen += sprintf(expect + elen, "+OK\r\n");
        }
        testcase(connfd, batch, expect, op);
    }
}

// read until exactly nlines '\n' arrived; 0 ok, -1 on timeout / close
static int read_lines(int connfd, char *buf, int cap, int nlines) {
    int got = 0, seen = 0;
    while (seen < nlines) {
        if (got >= cap - 1) {
            return -1;
        }
        int n = recv(connfd, buf + got, cap - 1 - got, 0);
        if (n <= 0) {
            return -1;
        }
        for (int i = got; i < got + n; i++) {
            seen += buf[i] == '\n';
        }
        got += n;
    }
    buf[got] = '\0';
    return 0;
}

// the reply GET key i should get on the replica after stream's writes (see bulk_reply)
static int stream_expected(char *buf, int i, int n) {
    char value[VALUE_LEN + 1];
    if (i > n - STREAM_DEL_LAST) {
        return bulk_reply(buf, NULL); // deleted
    } else if (i <= n / 2) {
        make_value(value, i + MOD_DELTA);
    } else {
        make_value(value, i);
    }
    return bulk_reply(buf, value);
}

// one pass over the replica: 1 if every key already shows the expected value
static int stream_replica_matches(int connfd, const char *tag, int n, int report) {
    static char batch[MAX_MSG_LENGTH];
    static char expect[MAX_MSG_LENGTH];
    static char result[MAX_MSG_LENGTH + 1];
    char        key[32];

    for (int start = 1; start <= n; start += BATCH) {
        int blen = 0, elen = 0, lines = 0;
        for (int i = start; i < start + BATCH && i <= n; i++) {
            make_tagged_key(key, tag, i);
            blen += sprintf(batch + blen, "%sGET %s\r\n", prefix_of(i), key);
            int rlen = stream_expected(expect + elen, i, n);
            for (int j = elen; j < elen + rlen; j++) {
                lines += expect[j] == '\n'; // a value reply is 2 lines, nil is 1
            }
            elen += rlen;
        }
        send_msg(connfd, batch, blen);
        if (read_lines(connfd, result, sizeof(result), lines) != 0) {
            printf("==> FAILED -> stream, no reply from the replica\n");
            exit(1);
        }
        if (strcmp(result, expect) != 0) {
            if (report) {
                printf("==> FAILED -> stream, replica differs in the batch starting at key %d\n", start);
            }
            return 0;
        }
    }
    return 1;
}

static int cmd_stream(const char *mip, unsigned short mport, const char *rip, unsigned short rport, int n) {
    char tag[16];
    sprintf(tag, "st%d_", (int)(getpid() % 100000));

    int master = connect_tcp_server(mip, mport);
    int replica = connect_tcp_server(rip, rport);
    if (master < 0 || replica < 0) {
        exit(1);
    }

    write_range(master, "SET", tag, 1, n, 0);
    write_range(master, "MOD", tag, 1, n / 2, MOD_DELTA);
    int del_from = n - STREAM_DEL_LAST + 1 > 1 ? n - STREAM_DEL_LAST + 1 : 1;
    write_range(master, "DEL", tag, del_from, n, 0);

    // replication is asynchronous: give the replica a moment to catch up
    for (int t = 0; t < WAIT_TRIES; t++) {
        if (stream_replica_matches(replica, tag, n, t == WAIT_TRIES - 1)) {
            printf("stream -> replica has all %d SET / %d MOD / %d DEL (keys %s*), after ~%d ms\n",
                   n, n / 2, n - del_from + 1, tag, t * 100);
            close(master);
            close(replica);
            return 0;
        }
        sleep_ms(100);
    }
    exit(1);
}

static int cmd_readonly(const char *ip, unsigned short port) {
    int connfd = connect_tcp_server(ip, port);
    if (connfd < 0) {
        exit(1);
    }
    char cmd[64];
    for (int e = 0; e < NUM_ENGINES; e++) {
        const char *p = prefixes[e];
        snprintf(cmd, sizeof(cmd), "%sSET __ro__ v\r\n", p);
        testcase(connfd, cmd, READONLY_REPLY, "readonly SET");
        snprintf(cmd, sizeof(cmd), "%sMOD __ro__ v\r\n", p);
        testcase(connfd, cmd, READONLY_REPLY, "readonly MOD");
        snprintf(cmd, sizeof(cmd), "%sDEL __ro__\r\n", p);
        testcase(connfd, cmd, READONLY_REPLY, "readonly DEL");
        // reads still work, and the rejected SET did not happen
        snprintf(cmd, sizeof(cmd), "%sGET __ro__\r\n", p);
        testcase(connfd, cmd, "$-1\r\n", "readonly GET");
        snprintf(cmd, sizeof(cmd), "%sEXIST __ro__\r\n", p);
        testcase(connfd, cmd, ":0\r\n", "readonly EXIST");
    }
    testcase(connfd, "SAVE\r\n", READONLY_REPLY, "readonly SAVE");
    testcase(connfd, "SYNC\r\n", "-ERR SYNC is not available on a replica\r\n", "readonly SYNC");
    // one pipeline mixing both: replies stay in order
    testcase(connfd, "HGET __ro__\r\nRBSET __ro__ v\r\nSEXIST __ro__\r\n",
             "$-1\r\n" READONLY_REPLY ":0\r\n", "readonly pipeline");
    close(connfd);
    printf("readonly -> writes rejected, reads served\n");
    return 0;
}

// receive exactly len bytes (contents dropped except the first 4, checked to be KVS1)
static void recv_snapshot_bytes(int connfd, long len) {
    static char buf[64 * 1024];
    char        magic[4] = {0};
    long        got      = 0;
    while (got < len) {
        long want = len - got < (long)sizeof(buf) ? len - got : (long)sizeof(buf);
        int  n    = recv(connfd, buf, want, 0);
        if (n <= 0) {
            printf("==> FAILED -> snapshot cut short: %ld of %ld bytes\n", got, len);
            exit(1);
        }
        for (int i = 0; i < n && got + i < 4; i++) {
            magic[got + i] = buf[i];
        }
        got += n;
    }
    if (len < 4 || memcmp(magic, "KVS1", 4) != 0) {
        printf("==> FAILED -> snapshot does not start with KVS1\n");
        exit(1);
    }
}

static int cmd_syncstream(const char *ip, unsigned short port, int n) {
    char tag[16];
    sprintf(tag, "ss%d_", (int)(getpid() % 100000));

    // the fake replica: SYNC, then leave everything unread for now
    int repl = connect_tcp_server(ip, port);
    if (repl < 0) {
        exit(1);
    }
    send_msg(repl, "SYNC\r\n", 6);

    // a client writes while the snapshot is (possibly) still queued on the master
    int client = connect_tcp_server(ip, port);
    if (client < 0) {
        exit(1);
    }
    write_range(client, "SET", tag, 1, n, 0);
    close(client);

    // now read: FULLSYNC header, the snapshot, then exactly the n SETs in order
    char line[64];
    if (read_line(repl, line, sizeof(line)) < 0 || strncmp(line, "FULLSYNC ", 9) != 0) {
        printf("==> FAILED -> syncstream, no FULLSYNC header\n");
        exit(1);
    }
    long len = atol(line + 9);
    recv_snapshot_bytes(repl, len);

    // the master sends each write as a RESP array: *3 $<len> <cmd> $<len> <key> $<len> <value>
    char key[32], value[VALUE_LEN + 1], cmd[16], want[256], got[256];
    for (int i = 1; i <= n; i++) {
        make_tagged_key(key, tag, i);
        make_value(value, i);
        snprintf(cmd, sizeof(cmd), "%sSET", prefix_of(i));
        int wlen = snprintf(want, sizeof(want), "*3\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n",
                            strlen(cmd), cmd, strlen(key), key, strlen(value), value);
        if (recv_msg(repl, got, wlen) != wlen) {
            printf("==> FAILED -> syncstream, stream ended after %d of %d commands\n", i - 1, n);
            exit(1);
        }
        if (strcmp(got, want) != 0) {
            printf("==> FAILED -> syncstream, command %d: got '%s', want '%s'\n", i, got, want);
            exit(1);
        }
    }
    close(repl);

    printf("syncstream -> FULLSYNC %ld bytes, then all %d SETs in order (keys %s*)\n", len, n, tag);
    return 0;
}

int main(int argc, char *argv[]) {
    if (argc < 4 || argc > 7) {
        printf("usage: %s fill|check <ip> <port> [n]\n", argv[0]);
        printf("       %s sync <ip> <port> [min_snapshot_bytes]\n", argv[0]);
        printf("       %s stream <master_ip> <master_port> <replica_ip> <replica_port> [n]\n", argv[0]);
        printf("       %s readonly <replica_ip> <replica_port>\n", argv[0]);
        printf("       %s syncstream <master_ip> <master_port> [n]\n", argv[0]);
        return -1;
    }

    const char    *cmd  = argv[1];
    const char    *ip   = argv[2];
    unsigned short port = (unsigned short)atoi(argv[3]);

    // check the command before connecting: with it missing, every argument shifts by one
    // ("test_replication 127.0.0.1 9999 10000" would try to connect to ip "9999")
    if (strcmp(cmd, "stream") == 0) {
        if (argc < 6) {
            printf("usage: %s stream <master_ip> <master_port> <replica_ip> <replica_port> [n]\n", argv[0]);
            return -1;
        }
        int n = argc == 7 ? atoi(argv[6]) : DEFAULT_STREAM_KEYS;
        if (n < 1 || n > MAX_KEYS) {
            printf("n must be in 1..%d\n", MAX_KEYS);
            return -1;
        }
        return cmd_stream(ip, port, argv[4], (unsigned short)atoi(argv[5]), n);
    }
    if (strcmp(cmd, "readonly") == 0) {
        return cmd_readonly(ip, port);
    }
    if (strcmp(cmd, "syncstream") == 0) {
        int n = argc == 5 ? atoi(argv[4]) : DEFAULT_STREAM_KEYS;
        if (n < 1 || n > MAX_KEYS) {
            printf("n must be in 1..%d\n", MAX_KEYS);
            return -1;
        }
        return cmd_syncstream(ip, port, n);
    }

    if (strcmp(cmd, "fill") != 0 && strcmp(cmd, "check") != 0 && strcmp(cmd, "sync") != 0) {
        printf("unknown command '%s' (want fill, check, sync, stream, readonly or syncstream)\n", cmd);
        return -1;
    }
    if (argc > 5) {
        printf("too many arguments for %s\n", cmd);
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
