# 主从复制（Master-Replica）

## Context
现在只有单节点。目标：本机运行 master，另一台机器运行 replica。replica 保存一份完整的数据副本，并实时跟上 master 的写入，可以分担读请求，master 宕机后数据也还在。
参考 Redis replication：**全量同步（快照）+ 增量命令传播**，异步复制。

前置依赖：`.ai/batch-command-pipeline.md`（包含「每个连接的半行缓冲」）。复制流是连续的多行命令，一条命令被拆到两次 recv 里的情况一定会出现。

## 协议设计
- 启动参数：`./out/kvstore_hash <port> [--replicaof <host> <port>]`，不带参数时就是 master。
- replica → master：`SYNC\r\n`
- master → replica：
  1. `FULLSYNC <len>\r\n` + `<len>` 字节快照内容（复用现有 snapshot 二进制格式 `KVS1`，自带 CRC 校验）
  2. 之后是持续的文本命令流：`SET k v\r\n`、`MOD k v\r\n`、`DEL k\r\n`，和客户端协议完全相同，replica 不回复。
- 复制流用文本命令而不是 AOF 二进制记录，这样 replica 可以直接复用 `kvs_protocol` 执行（key/value 不能含空格的限制和客户端协议一样）。

## 实现阶段

### 阶段 0：前置
- 完成 `.ai/batch-command-pipeline.md`：按行执行 + 每个连接的半行缓冲（`rbuf`/`rlen`）+ 部分发送处理。

### 阶段 1：全量同步
- 新文件 `src/replication/replication.c` + `src/replication/repl.h`，加入 Makefile 的 `SERVER_SRC`/`SERVER_HDR`。
- **master 端**（`kvs_filter_protocol` 新增 `SYNC` 命令）：
  - 调用 `kvs_snapshot_save("repl.kvs")`，用单独的路径，**不调用** `kvs_aof_reset`（不影响本地持久化）。
  - 读出文件内容，写入这个连接的输出缓冲区：`FULLSYNC <len>\r\n` + 内容。
  - 把这个 fd 标记为 replica，加入 replica 列表。
  - 服务器是单线程的，快照生成期间不会插入写操作，所以快照对应的时间点是确定的。
- **replica 端**：
  - 启动时（加载完本地快照和 AOF 之后）阻塞 `connect` master，发送 `SYNC`，阻塞读 `FULLSYNC <len>` 和快照内容，写到 `repl.kvs`。
  - 清空引擎：`kvs_engine_destroy()` + `kvs_engine_init(&g_pool)`（现有引擎没有 clear 接口，先 destroy 再 init）。
  - `kvs_snapshot_load("repl.kvs")`，然后执行一次本地 `SAVE` 流程（`kvs_snapshot_save(KVS_SNAPSHOT_PATH)` + `kvs_aof_reset()`），让本地持久化和 master 对齐。
  - 把 master fd 交给 proactor，注册 recv，并标记为 `CONN_MASTER`。
  - 全量同步用阻塞 IO 完成，简单可靠；之后的增量阶段走 io_uring。

### 阶段 2：增量传播
- **master 端**：
  - `kvs_filter_protocol` 里每个成功的写操作旁边（就是现在调用 `kvs_aof_append` 的位置，包括 MSET 的每一对）调用 `kvs_repl_propagate(op, key, value)`。
  - `kvs_repl_propagate` 把文本命令追加到**每个 replica 的输出缓冲区**，不能直接 `send`。这样能保证顺序：快照字节之后才是增量命令；而且 io_uring 的 send 是异步的，可能只发出一部分。
  - proactor 增加按连接的输出缓冲区和发送逻辑：缓冲区非空并且当前没有正在进行的 send 时，提交 send；send 完成后根据返回值移动偏移，剩余部分继续发。
  - replica 连接断开（recv/send 返回 ≤ 0）时，从 replica 列表中移除。
- **replica 端**：
  - 从 `CONN_MASTER` 读到的数据交给 `kvs_protocol` 执行，**丢弃回复**，不向 master 发送任何内容。执行的写操作照常写本地 AOF，重启后能自己恢复。
  - 普通客户端连接上的 SET/MOD/DEL/MSET/SAVE 回复 `ERROR READONLY\r\n`；GET/MGET/EXIST 正常执行。
  - 通过一个全局 `g_role`（MASTER/REPLICA）加上连接类型来区分。`kvs_protocol` 需要知道当前命令来自哪种连接：增加一个全局的「当前连接是 master」标志，或者给内部函数加参数，handler 的签名不变。

### 阶段 3（可选）
- `ROLE` 命令：master 返回 replica 数量；replica 返回 master 地址和连接状态。
- master 断开后 replica 自动重连，重新执行全量 SYNC。
- PSYNC：复制偏移量 + 环形 backlog，断线后只补发缺少的部分。

## 已知限制
- 异步复制：master 写完、还没传播出去就宕机，这部分数据 replica 上没有（Redis 默认也是这样）。
- 不做自动故障转移（sentinel）；只支持一层 master → 多个 replica，不支持级联。
- 快照通过文件中转，数据量大时有一次额外的磁盘 IO；以后可以改成直接序列化到内存。

## 关键文件
- `src/kvstore.c`：`main` 解析 `--replicaof`；`kvs_filter_protocol` 增加 SYNC 处理、传播调用、只读检查。
- `src/proactor.c`：（半行缓冲已在 pipeline 中完成）replica 的输出缓冲区、连接类型（client / replica / master）、注册外部 fd 的接口。
- `src/replication/replication.c`（新）：replica 列表、`kvs_repl_propagate`、replica 端同步流程。
- 复用：`kvs_snapshot_save` / `kvs_snapshot_load`（src/persistence/snapshot.c）、`kvs_protocol`、`kvs_engine_*`。

## 验证
1. 本机启动 master：`./out/kvstore_hash 9096`（在单独的目录里运行，避免改动仓库里的 dump.kvs/append.aof）。
2. 先往 master 写一批数据，再在另一个目录（或另一台机器）启动 `./out/kvstore_hash 9097 --replicaof <master_ip> 9096`，然后对 replica 执行 GET，数据应该都在（验证全量同步）。
3. 继续往 master 写 SET/MOD/DEL/MSET，在 replica 上立即 GET，确认能看到变化（验证增量传播）。
4. 对 replica 发 SET，应该返回 `ERROR READONLY`。
5. 一次写入大量数据（比如 1 万个 key），确认半行缓冲和输出缓冲区正确：replica 的 key 数量和 master 一致（用 MGET 或 snapshot traversal 计数对比）。
6. 重启 replica，确认它从本地 AOF 和快照恢复后再次全量同步，数据仍然一致。
7. 分别用 hash / rb_tree / skiptable 引擎各跑一遍。
