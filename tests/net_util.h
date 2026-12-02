#ifndef __NET_UTIL_H__
#define __NET_UTIL_H__

// client-side helpers shared by the server tests

#define MAX_MSG_LENGTH      (64 * 1024)
#define RECV_TIMEOUT_SEC    2

// send all of msg; exits on error
int send_msg(int connfd, const char *msg, int length);

// read until `expect` bytes arrived, the peer closed, or the timeout hit; msg gets a '\0'.
// Returns the number of bytes read.
int recv_msg(int connfd, char *msg, int expect);

// send msg, expect exactly pattern back; exits with a message on mismatch
void testcase(int connfd, const char *msg, const char *pattern, const char *casename);

// connect with a RECV_TIMEOUT_SEC receive timeout; -1 on error
int connect_tcp_server(const char *ip, unsigned short port);

#endif
