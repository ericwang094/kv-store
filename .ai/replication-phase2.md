# 主从复制 阶段 2：增量传播 + replica 只读（reactor）

## Context
阶段 1（`.ai/replication-phase1.md`）已经完成：replica 启动时通过 `SYNC` / `FULLSYNC <len>` 拿到 master 的快照，之后 master 连接上收到的数据直接丢弃，master 也不再发任何东西。
阶段 2 的目标：master 每次写成功，就把这条写命令实时推给所有 replica；replica 执行这些命令（写本地 AOF，不回复），并拒绝普通客户端的写操作。

网络层已经从 proactor（io_uring）换成 **reactor（epoll，`src/reactor.c`，Makefile 默认 `NET_SRC ?= src/reactor.c`）**。reactor 的 `send()` 在返回前就把数据拷进内核，所以输出缓冲区随时可以追加；replica 连接可以同时监听 `EPOLLIN`（发现断开）和 `EPOLLOUT`。proactor 版 plan 里的双缓冲、`busy` 标志、「replica 连接不挂 recv」都不再需要。

`.ai/replication.md` 里阶段 2 的描述已经过时，这份 plan 取代它：
- 没有 MSET/MGET：只传播 `SET` / `MOD` / `DEL`。
- 连接类型沿用阶段 1 的 `repl != NULL`（master 上连向 replica）和 `is_master_link`（replica 上连向 master），不用 `g_role` + 连接类型。

已确定：
- replica 上普通客户端的 **SET / MOD / DEL / SAVE** 都回 `ERROR READONLY`；GET / EXIST 正常；`SYNC` 回 `ERROR`（不支持级联）。
- master 上某个 replica **未发送**的数据超过 `KVS_REPL_OUTBUF_MAX`（64MB）时，master 关闭这个 replica 连接；replica 要重启才能重新全量同步（自动重连是阶段 3）。
- **proactor 只保留阶段 1**：`proactor.c` 提供一个占位的 `net_repl_broadcast`，打印「proactor 不支持增量复制」并返回 -1，保证 `make all NET_SRC=src/proactor.c` 仍能编译，全量同步照常可用。

## 流程
1. **master 收到客户端写命令**：`SET k v` 在 `kvs_filter_protocol` 里执行成功（引擎返回 0），照常写 AOF、回 `OK`。
2. **master 生成复制命令**：在同一个位置调用 `kvs_repl_propagate`，拼出 `SET k v\r\n`（MOD、DEL 同理），交给网络层。只有引擎真正改了数据才传播；`EXIST` / `NO EXIST` 这类没改数据的结果不传。
3. **追加到每个 replica 的 `out`**：reactor 扫一遍 `conn_list`，对每个 `repl != NULL` 的连接（即 replica），把这条命令追加到每个 replica 的 `out` 末尾（快照没发完也一样，直接排在后面，顺序天然正确），并把这个 replica 标记为 dirty。未发送量超过 64MB 的 replica 直接关闭。
4. **本轮事件处理完后统一发送**：一次 `epoll_wait` 返回的事件全部处理完后，对每个 dirty 的 replica 调一次 `conn_flush`：发得完就结束；socket 满了（`EAGAIN`）就挂上 `EPOLLOUT`，由 `on_writable` 接着发。这样客户端一个 pipeline 批次里的 100 条写命令，每个 replica 只需要一次 send。
5. **replica 收到命令流**：master 连接（`is_master_link`）上的数据交给 `kvs_protocol` 执行。这里是字节流，一条命令可能被拆到两次 recv，靠 pipeline 已有的半行缓冲拼起来。
6. **replica 执行但不回复**：命令照常写引擎、写本地 AOF；回复直接丢弃，不发给 master。回复缓冲区满了导致 `kvs_protocol` 中途暂停时，立刻再调用一次，直到 `rbuf` 里的完整行全部执行完。
7. **replica 拒绝普通客户端写入**：普通客户端连接上的 SET/MOD/DEL/SAVE 回 `ERROR READONLY`，只有来自 master 连接的写命令才执行。
8. **连接断开**：replica 掉线时，master 上这个连接的 `EPOLLIN` 马上读到 0，`conn_close` → `net_repl_detach` 把 `repl` 置回 `NULL`，之后扫 `conn_list` 时就不再算它；发送失败或超限时同样关闭。replica 的 master 连接断开时打印日志，replica 继续以只读方式提供（可能过时的）读服务。

## 改动

### 1. `src/reactor.c`
- **`out` 压缩**：`send_buf_append` 追加前，如果 `off > 0` 且 `off` 超过容量的一半，`memmove` 把未发送部分挪到开头（`len -= off; off = 0`）。否则持续写入时 `off` 一直追不上 `len`，已发送的部分永远不释放，缓冲区无限变大。
- **不单独维护 replica 列表**：需要所有 replica 时直接扫 `conn_list[0..MAX_CONN)`，`repl != NULL` 的就是 replica（`net_repl_attach` 设置、`conn_close` → `net_repl_detach` 清除，已有逻辑不变）。每次扫 1024 格，代价约 1µs，相对当前 QPS 可以忽略；好处是不用同步维护第二份状态。`struct repl_link` 增加 `int dirty`。
- **`int net_repl_broadcast(const char *data, int len)`**（新，声明在 `kvstore.h`）：扫 `conn_list`，对每个 `repl != NULL` 的连接：未发送量 `len - off` 加上新数据超过 `KVS_REPL_OUTBUF_MAX` 时打印日志并 `conn_close`；否则 `send_buf_append` 到 `out`、`dirty = 1`。返回成功追加的 replica 数。
  - 扫描中途 `conn_close` 只改动当前这一格（`repl` 置 `NULL`、`fd` 重置），不影响其余格子，可以直接继续往后扫。
- **主循环末尾 flush**：`for` 处理完本轮全部事件后，扫 `conn_list`，对 `repl != NULL && repl->dirty` 的连接：`dirty = 0`，`conn_flush` → 失败就 `conn_close`，否则 `conn_update_watch`（还有未发数据时会挂上 `EPOLLOUT`）。
- **master 连接（replica 端）**：`on_readable` 里 `is_master_link` 分支，把现在的「丢弃数据」换成：设置 `g_cur_from_master = 1`，循环调用 `kvs_handler` 直到 `consumed == 0`（每次 `memmove` 剩余数据），回复全部丢弃，结束后把 `g_cur_from_master` 清零。`rlen == KVS_RBUF_MAX` 且没有完整行（master 发来超长行）时打印错误并关闭。

### 2. `src/proactor.c`
- 新增占位 `int net_repl_broadcast(const char *data, int len)`：只在第一次调用时打印 `proactor: incremental replication is not supported, use NET_SRC=src/reactor.c`，返回 -1。没有 replica 时（从未 SYNC 过）直接返回 0，不打印。

### 3. `src/replication/replication.c` + `repl.h`
- `#define KVS_REPL_OUTBUF_MAX (64 * 1024 * 1024)`
- `void kvs_repl_propagate(const char *cmd, const char *key, const char *value)`：拼 `"%s %s %s\r\n"`（DEL 没有 value），调用 `net_repl_broadcast`。

### 4. `src/kvstore.c` / `kvstore.h`
- 全局：`int g_is_replica`（`main` 里设置）、`int g_cur_from_master`（网络层设置）；`kvstore.h` 声明 `net_repl_broadcast`。
- `kvs_filter_protocol`：
  - 开头：`g_is_replica && !g_cur_from_master` 时，SET/MOD/DEL/SAVE 回 `ERROR READONLY\r\n`，SYNC 回 `ERROR\r\n`，都不执行。
  - SET/MOD/DEL 分支：引擎返回 0 时调用 `kvs_repl_propagate`（放在 AOF 判断之前：只要引擎改了数据就传播，保证 replica 内存和 master 一致；AOF 写失败只影响 master 本地持久化，照常回 `ERROR`）。
- `main`：replica 设置 `g_is_replica = 1`。

### 5. `tests/test_replication.c`
新增子命令（复用 `make_key` / `make_value` / 按批收发）：
- `stream <master_ip> <master_port> <replica_ip> <replica_port> [n]`：对 master 执行 n 个 `SET sk%05d`，再 MOD 前一半、DEL 最后 10 个；然后轮询 replica（每 100ms，最多 5 秒）直到 GET 结果全部符合预期（MOD 后的新值、DEL 的 `NO EXIST`）。验证增量传播和顺序。
- `readonly <replica_ip> <replica_port>`：对 replica 发 `SET`/`MOD`/`DEL`/`SAVE` → 都是 `ERROR READONLY`；`SYNC` → `ERROR`；`GET rk00001` 正常。
- `syncstream <master_ip> <master_port> [n]`：扮演 replica，发 `SYNC` 后**先不读**；用另一个连接对 master 写 n 条 `SET ss%05d`；然后读完 `FULLSYNC` + 快照，再读到恰好 n 行 `SET ss…\r\n` 并且顺序正确。这些写入追加在还没发完的快照后面，验证顺序和 `out` 压缩。

## 已知限制
- 异步复制：master 写成功、还没发出去就宕机，这部分 replica 上没有。
- replica 的 master 连接断开后不会自动重连，要重启 replica（阶段 3）。
- 只支持一层 master → 多个 replica，replica 拒绝 SYNC。
- 增量复制只在 reactor 上实现；proactor 只有全量同步。

## 验证
1. `make -B all` 无警告；4 个引擎的 `test_kv_store` 和 `make test` 都通过（master 上普通命令的行为不变）；`make all NET_SRC=src/proactor.c` 仍能编译（编译后恢复默认）。
2. 在 scratchpad 两个目录启动 master（9096）和 replica（9097 --replicaof），先 `fill` 再启动 replica，`check` 通过（阶段 1 不回退）。
3. `test_replication stream 127.0.0.1 9096 127.0.0.1 9097 1000`：通过。
4. `test_replication readonly 127.0.0.1 9097`：通过。
5. `test_replication syncstream 127.0.0.1 9096 2000`：通过。
6. 超限：在 scratchpad 的编译副本里把 `KVS_REPL_OUTBUF_MAX` 调小，用 `syncstream` 不读的方式让未发送量超限，确认 master 关闭这个连接并继续服务。
7. 掉线：`syncstream` 结束断开后，master 日志/行为显示 replica 被移除，之后的写入不再尝试发给它。
8. 重启 replica：重新全量同步，`stream` 写入的数据仍然一致。
9. replica 的本地 AOF：停掉 master 和 replica，在 replica 目录以普通服务器启动，`stream` 写入的数据都在。
10. hash / rb_tree / skiptable / array 各跑一遍 3–5。
11. 两台机器：master 在本机（192.168.131.128），replica 在另一台机器，重复 3、4。
