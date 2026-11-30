# 批量指令（一）：Pipeline + 半行缓冲

## Context
现在服务器每次 recv 只执行一条命令：`kvs_split_token`（src/kvstore.c）把 `" \r\n"` 都当分隔符，
`SET a 1\r\nSET b 2\r\n` 被切成一串 token，只执行第一条，后面的命令被**静默丢弃**。
目标：
1. 支持 Redis 式 **pipeline**：一次 send 里的多行命令按行逐条执行，每条命令按顺序回复一行。
2. 正确处理**一条命令被 TCP 拆到两次 recv** 的情况（见下文「背景」）：每个连接保存未完成的半行，等收完再执行。

后续依赖：`.ai/replication.md` 建立在这个 plan 之上（replication 的复制流是连续的命令流，必须有半行缓冲）。

## 背景：什么是「被拆到两次 recv」
- TCP 是**字节流**，没有「消息」的边界。客户端调用一次 `send`，服务器不一定一次 `recv` 就能收完；反过来，客户端调用多次 `send`，服务器也可能一次 `recv` 就全部收到。`recv` 只是把**当前已经到达的字节**（最多填满缓冲区）交给你。
- 例如客户端一次发送 `SET a 1\r\nSET b 2\r\n`，服务器可能分两次收到：
  ```
  第 1 次 recv: "SET a 1\r\nSET b"
  第 2 次 recv: " 2\r\n"
  ```
- 什么时候会发生：
  1. 一个批次比 recv 缓冲区大，这时**一定**会被拆开；
  2. 数据经过真实网络时被分成多个 TCP 段（以太网上每段大约 1460 字节），段与段之间有延迟；
  3. 客户端自己分几次 `send`（比如逐行写入），或者发送端很慢。
  在本机（localhost）测试时，小消息基本上都能一次收完，所以问题不容易暴露。
- 如果把半行当成完整命令执行：
  - 上面的例子里 `SET b`（缺 value）回 `ERROR`，`2` 又回一个 `ERROR`，客户端收到的回复和命令对不上；
  - 拆在 value 中间更糟：`SET k 123\r\n` 被拆成 `"SET k 12"` 和 `"3\r\n"`，服务器会**成功**存入 `k = 12`，数据被悄悄写错。
- 正确的做法（也是 Redis 的做法）：**只执行以 `\n` 结尾的完整行**，不完整的部分留着，等后面的字节到了再拼起来。

## 协议约定（行为变化）
- **每条命令必须以 `\n` 结尾**（`\r\n` 或 `\n` 都可以，行尾的 `\r` 会被去掉）。
- 没有换行的数据会一直等待，不执行、不回复。这一点和现在不同：现在 `tests/test_kv_store.c` 发送的命令不带 `\r\n`，测试需要相应修改。
- 空行跳过，不回复。

## 改动

### 1. `src/kvstore.h`
- `#define KVS_RBUF_MAX 4096`：每个连接的读缓冲区大小，也就是**单行命令**的最大长度（批次大小不再受限，见下文）。
- `#define KVS_RESPONSE_MAX 16384`：一次处理产生的回复的最大长度。
- `#define KVS_RESP_RESERVE 64`：执行每条命令之前必须剩余的回复空间。
- `msg_handler` 签名增加一个输出参数：
  ```c
  // 处理 msg 中所有完整的行，回复写入 response，返回回复长度。
  // *consumed 返回已经处理掉的字节数（总是落在某个 '\n' 之后），剩下的是半行或还没处理的行。
  typedef int (*msg_handler)(char *msg, int length, char *response, int *consumed);
  ```
  `src/reactor.c` 里有自己的一份旧 typedef，并且没有参与编译，这次不改；以后要启用 reactor 时再同步。

### 2. `src/kvstore.c` — 协议层
- `kvs_protocol(msg, length, response, consumed)`：
  - 从头扫描，用 `memchr(p, '\n', remain)` 找每一行；**找不到 `\n` 就停止**，剩下的半行不处理。
  - 把 `\n` 改成 `\0`，去掉行尾 `\r`，空行跳过。
  - 每行用现有 `kvs_split_token` 切 token，再调用 `kvs_filter_protocol`，回复依次追加到 `response`。
  - 执行每一行之前，如果剩余回复空间 < `KVS_RESP_RESERVE`，**停止**：这一行和后面的行都不执行，`*consumed` 停在上一行末尾。剩下的行会在这批回复发完以后继续处理（见 proactor 部分），所以不需要回 `ERROR`，也不会丢命令。
  - 切行用 `memchr` 手动遍历，不用嵌套 `strtok`（`kvs_split_token` 内部已经用了 strtok，嵌套会互相覆盖状态）。
- `kvs_split_token` 增加上限：token 数超过 `KVS_MAX_TOKENS` 时返回 -1，这一行回 `ERROR`（现在没有边界检查，会写越界）。
- `kvs_filter_protocol(tokens, count, response)` 增加参数 `int cap`（response 剩余空间），所有 `sprintf` 改成 `snprintf`。
  - GET 的回复（value 很长）放不下时，用 `ERROR\r\n` 代替。读命令没有副作用，丢掉回复是安全的。
- 参数个数检查：SET/MOD 需要 3 个 token，GET/DEL/EXIST 需要 2 个，SAVE 需要 1 个，否则回 `ERROR`（现在缺参数会把 NULL 传进引擎）。

### 3. `src/proactor.c` — 每个连接的读缓冲区
- `conn_info` 改为：
  ```c
  struct conn_info {
      int  fd;
      int  event;
      int  rlen;                         // rbuf 中已有的字节数（还没处理的数据）
      char rbuf[KVS_RBUF_MAX + 1];       // +1 留给 '\0'
      char wbuffer[KVS_RESPONSE_MAX];
  };
  ```
  `#include "kvstore.h"` 使用这些宏，删掉 proactor.c 里重复的 `msg_handler` typedef 和 `BUFFER_LENGTH`。
- `set_event_recv`：接收到 `rbuf + rlen`，长度为 `KVS_RBUF_MAX - rlen`；**不再** `memset` 整个缓冲区（会把保留的半行清掉）。accept 新连接时把 `rlen` 置 0。
- 新增一个处理函数 `process_conn(ring, conn)`，READ 完成和 WRITE 完成后都调用它：
  1. `rbuf[rlen] = '\0'`，调用 `kvs_handler(rbuf, rlen, wbuffer, &consumed)`。
  2. `memmove(rbuf, rbuf + consumed, rlen - consumed)`，`rlen -= consumed`，把剩下的数据移到开头。
  3. 回复长度 > 0：提交 send；send 完成后再回到 `process_conn`。这样因为回复空间不够而暂停的行，会在发送完后继续执行。
  4. 回复长度 == 0（没有完整的行）：
     - `rlen == KVS_RBUF_MAX`：缓冲区满了还没有 `\n`，说明单行太长。回 `ERROR\r\n` 并在发送后关闭连接。
     - 否则提交 recv，继续接收。
- READ 完成：`ret <= 0` 关闭连接；否则 `rlen += ret`，然后 `process_conn`。
- WRITE 完成：`ret <= 0` 关闭连接；`ret` 小于要发送的长度时（部分发送），从偏移处继续 send 剩下的回复，发完以后再 `process_conn`。这需要在 `conn_info` 里增加 `wlen` / `woff` 两个字段。
- 结果：批次的大小不再受缓冲区限制。大批次会分多次 recv，每次处理掉完整的行；回复太多时分多次 send。

## 已知限制（不在本次范围）
- 单行命令最长 `KVS_RBUF_MAX`（4096）字节，key + value 不能超过这个长度。
- 处理一个连接时会先把这批回复发完，再继续读这个连接（每个连接同一时间只有一个 recv 或 send）。其他连接不受影响。
- 不支持 MULTI/EXEC 事务。

## 验证
1. `make all` 编译 4 个引擎，无警告。
2. 修改 `tests/test_kv_store.c`：
   - 现有用例的命令全部加上 `\r\n`。
   - `testcase` 的接收改成循环 recv，直到收到的长度达到期望回复的长度（客户端这边的回复也可能被拆开），再比较。
   - 新增用例：
     - pipeline：一次发送 `SET a 1\r\nSET b 2\r\nGET a\r\nGET b\r\nDEL a\r\n`，期望 `OK\r\nOK\r\n1\r\n2\r\nOK\r\n`。
     - **半行**：先发送 `SET k 12`，`usleep(100000)`，再发送 `3\r\n`，期望 `OK\r\n`；然后 `GET k\r\n` → `123\r\n`（证明没有存成 `12`）。
     - **拆在行中间的批次**：先发送 `SET x 1\r\nSET y`，等一下，再发送 ` 2\r\nGET y\r\n`，期望 `OK\r\nOK\r\n2\r\n`。
     - **大批次**：一次发送 1000 条 `SET bk<i> <i>\r\n`（远超 4096 字节），期望收到 1000 行 `OK\r\n`；再用一个批次 GET 回来逐个核对。
     - 只用 `\n` 结尾：`GET b\n` → `2\r\n`。
     - 参数错误：`SET a\r\n` → `ERROR\r\n`；`GET\r\n` → `ERROR\r\n`。
     - 一个批次里混合正确和错误的命令：`SET c 1\r\nFOO\r\nGET c\r\n` → `OK\r\nERROR\r\n1\r\n`。
     - 单行太长：发送 5000 个字符、不带换行，期望收到 `ERROR\r\n`，然后连接被关闭（recv 返回 0）。
3. 在 scratchpad 目录中启动 `out/kvstore_hash <port>`（避免改动仓库里的 dump.kvs/append.aof），运行 `out/test_kv_store`；再对 `kvstore_rb_tree`、`kvstore_skiptable`、`kvstore_array` 各跑一遍（array 引擎的容量有限，大批次用例的数量要在它的范围内）。
4. 用 `nc` 手动测试：`printf 'SET m 1\r\nGET m\r\n' | nc 127.0.0.1 <port>`。
5. AOF：pipeline 写入后重启服务器，GET 确认数据都从 AOF 恢复了。
6. `make test` 原有测试仍然通过。
