# 主从复制 阶段 1：全量同步

## Context
`.ai/replication.md` 的阶段 1：replica 启动时从 master 拿到一份完整数据副本。
pipeline（阶段 0）已合入 main，`master-slave` 分支当前在 `4c782c9`。
本文件补上原 plan 里写得太简单的两处（大快照的输出缓冲区、SYNC 不知道当前连接），
并确定：
- **replica 启动时连不上 master → 打印错误并退出**。
- **replica 启动时不加载本地数据**（不调 `kvs_snapshot_load` / `kvs_aof_load`），只打开 AOF；引擎从空开始，全量同步时直接加载快照，不需要清空引擎。
- **`conn_info` 按用途拆分**：待发送数据统一成 `struct send_buf`；replica 专用状态放进 `struct repl_link *repl`（普通连接为 NULL），不在 `conn_info` 里平铺 `obuf/olen/ooff/ocap`。

## 流程
1. **master 正常启动**：`out/kvstore_hash 9096`，和现在完全一样，平时照常服务客户端，不知道也不关心有没有 replica。
2. **replica 启动，只打开 AOF**：`out/kvstore_hash 9097 --replicaof <host> 9096`。初始化引擎（空的），**不加载**本地 `dump.kvs` 和 `append.aof`（反正马上会被 master 的数据替换），但要 `kvs_aof_open` 打开 AOF：第 8 步的 `kvs_aof_reset` 和阶段 2 的 `kvs_aof_append` 都依赖它，没打开时这两个函数会静默地什么都不做。此时还没有开始接受客户端连接。
3. **replica 连接 master，发送 `SYNC`**：用阻塞 IO `connect` master，连不上就打印错误并退出。连上后发 `SYNC\r\n`。对 master 来说，这只是一个普通的新连接发来了一条普通命令。
4. **master 生成快照**：master 执行到 SYNC，调用 `kvs_snapshot_save("repl.kvs")`，把当前全部数据写进一个单独的快照文件（不动本地的 `dump.kvs` 和 AOF）。服务器是单线程的，这期间不会插入其他写操作，所以快照对应一个确定的时间点。
5. **master 把这个连接升级为 replica 连接，开始发送**：给这个连接分配 `repl_link`，把 `FULLSYNC <len>\r\n` 和整个快照文件内容放进 `repl->out`，由 proactor 分多次 send 出去（快照可能远大于 16KB，靠动态缓冲区 + 部分发送续发）。这个连接从此不再执行命令。
6. **replica 接收快照**：逐字节读出头部 `FULLSYNC <len>`，再正好读 `len` 个字节写到本地 `repl.kvs` 并 fsync。一个字节都不多读，后面的数据（阶段 2 的增量命令）留在 socket 里。
7. **replica 加载快照**：引擎本来就是空的，直接 `kvs_snapshot_load("repl.kvs")`（CRC 校验在这里做）。加载走引擎的 set，不经过 `kvs_filter_protocol`，所以不会写进 AOF。
8. **replica 把本地持久化和 master 对齐**：执行一次和 SAVE 命令相同的流程：`kvs_snapshot_save("dump.kvs")` + `kvs_aof_reset()`。这样 replica 以后重启时，从本地文件恢复出来的是 master 的数据。
9. **replica 进入正常服务**：把 master 连接的 fd 交给 proactor，标记 `is_master_link = 1` 并挂上 recv，然后开始接受客户端连接。阶段 1 到此结束：master 之后还不会发任何东西过来（增量传播是阶段 2），这条连接只是保持着。

## 改动

### 1. `src/proactor.c` — 连接结构重构（先做，单独可验证）
```c
// 一段待发送的字节；普通回复和复制流共用同一套发送逻辑
struct send_buf {
    char *data;
    int   len;   // 一共要发多少
    int   off;   // 已经发了多少
    int   cap;   // 动态分配时的容量；指向固定数组时为 0（不能 realloc/free）
};

// 只有 replica 连接（master 端）才有，普通连接为 NULL
struct repl_link {
    struct send_buf out;   // FULLSYNC 头 + 快照；阶段 2 追加增量命令
};

struct conn_info {
    int fd;
    int event;
    int close_after_send;
    int is_master_link;               // replica 进程里：这是连向 master 的连接（接收方向，阶段 2 执行命令但丢弃回复）
                                      // 注意和 repl 不同：repl != NULL 表示 master 进程里连向某个 replica 的连接（发送方向）

    int  rlen;
    char rbuf[KVS_RBUF_MAX + 1];

    struct send_buf reply;            // reply.data 指向 wbuffer，cap = 0
    char   wbuffer[KVS_RESPONSE_MAX];

    struct repl_link *repl;           // SYNC 时 malloc，conn_close 时 free
};
```
- `send_buf` 辅助函数：`send_buf_append`（cap > 0 时按需 realloc）、`send_buf_pending`（len - off）、`send_buf_free`（cap > 0 才 free）。
- `set_event_send(ring, conn, struct send_buf *b)`：发送 `b->data + b->off`，长度 `send_buf_pending(b)`；记录当前在发哪个 buf（如 `conn->sending = b`）。
- WRITE 完成：`b->off += ret`；没发完继续发同一个 buf；发完时 `reply` 清零（len = off = 0），`repl->out` 清零以复用容量；然后：`reply` 有待发 → 发 `reply`，否则 `repl && pending(&repl->out)` → 发 `repl->out`，否则 `close_after_send` → 关闭，否则 `process_conn`。
- `process_conn`：调用 `kvs_handler` 前设置 `g_cur_fd = conn->fd`；`n > 0` 时 `reply.len = n` 并发送；`n == 0` 但 `repl->out` 有待发数据时也发送。
- `conn_reset`：`reply = {wbuffer, 0, 0, 0}`、`is_master_link = 0`、`repl = NULL`；`conn_close` 先 `send_buf_free(&repl->out)` + `free(repl)`。
- 去掉旧的 `wlen` / `woff`，原有 `woff` 部分发送逻辑由 `send_buf` 统一处理。
- 导出给复制模块：`int proactor_repl_attach(int fd)`（malloc `repl_link`）、`int proactor_repl_append(int fd, const char *data, int len)`。
- `proactor_start(port, handler, master_fd)`：`master_fd >= 0` 时 `conn_reset` + `is_master_link = 1` + `set_event_recv`。

### 2. `src/replication/repl.h` + `replication.c`（新）
- `#define KVS_REPL_SNAPSHOT_PATH "repl.kvs"`
- `int kvs_repl_handle_sync(int fd)`（master 端）：
  `kvs_snapshot_save(KVS_REPL_SNAPSHOT_PATH)`（不调 `kvs_aof_reset`）→ 读整个文件（复用 `read_exact`，src/persistence/persist_util.c）
  → `proactor_repl_attach(fd)` → `proactor_repl_append(fd, "FULLSYNC <len>\r\n" + 内容)`。
- `int kvs_repl_replicaof(const char *host, int port)`（replica 端，阻塞 IO，返回 master fd，失败 -1）：
  connect → send `SYNC\r\n` → `read_line` 逐字节读头部 → 正好读 `len` 字节写 `repl.kvs` 并 fsync
  → `kvs_snapshot_load("repl.kvs")`（引擎为空，不清空） → `kvs_snapshot_save(KVS_SNAPSHOT_PATH)` + `kvs_aof_reset()`。
- `static int read_line(int fd, char *line, int cap)`：每次 `recv` 1 字节，读到 `\n` 为止，去掉 `\r`。

### 3. `src/kvstore.c` / `kvstore.h`
- `command[]` / enum / `command_argc` 增加 `SYNC`（argc 1）；分支调用 `kvs_repl_handle_sync(g_cur_fd)`，成功时不写 response，失败回 `ERROR`。SYNC 之后该连接 `rbuf` 中剩余的行不再执行。
- `int g_cur_fd`：由 proactor 在调用 handler 前设置（阶段 2 的只读检查也用它）。
- `main`：接受 `<port>` 或 `<port> --replicaof <host> <port>`，其他参数打印用法并退出。
  启动顺序：
  - master：和现在一样，`init_kvengine` → `kvs_snapshot_load` → `kvs_aof_load` → `kvs_aof_open`。
  - replica：`init_kvengine` → **跳过** `kvs_snapshot_load` 和 `kvs_aof_load` → `kvs_aof_open` → `kvs_repl_replicaof`；**失败时打印错误、关闭 AOF、释放引擎和内存池、返回 -1**。本地文件损坏不影响 replica 启动（不读它们，第 8 步会用 master 的数据重写）。
- `proactor_start` 声明增加 `master_fd` 参数。

### 4. `Makefile`
`SERVER_SRC` 加 `src/replication/replication.c`，`SERVER_HDR` 加 `src/replication/repl.h`。
新增 `out/test_replication` 目标（`tests/test_replication.c` + `tests/net_util.c`），加入 `all`；`out/test_kv_store` 也链接 `tests/net_util.c`。

### 5. `tests/test_replication.c`（新）+ `tests/net_util.c/.h`（抽出来共用）
- 把 `tests/test_kv_store.c` 里的 `send_msg` / `recv_msg` / `connect_tcp_server` / `testcase` 移到 `tests/net_util.c/.h`，两个测试共用，不复制代码。
- 用法：`out/test_replication <cmd> <ip> <port> [n]`，n 默认 10000（array 引擎传小一点的值）。
  - `fill`：写入 `SET rk%05d <%0100d>`（key 7 字节，value 100 字节 < 内存池 block 128，快照约 n × 115 字节，10000 个约 1.15MB）。
  - `sync`：直接对 master 发 `SYNC\r\n`，逐字节读 `FULLSYNC <len>\r\n`，检查 `len > 16384`，再循环 recv 正好 `len` 字节，检查开头是 `KVS1`，打印 len。不经过 replica，单独验证 master 端的大快照发送（`repl->out` 扩容 + 部分发送）；结束时关闭连接，顺带测 `repl_link` 释放。
  - `check`：对目标服务器 GET 全部 key，和期望值比较，失败时打印第一个不一致的 key 并 `exit(1)`。
- **按批收发**：每批 100 条命令，发完一批就把这批的回复收完，再发下一批。不能把 1MB 的命令一次全发出去再收：服务器同一时间只做 recv 或 send，客户端不读回复时，服务器 send 会卡住、不再读，客户端 send 也卡住，两边互相等（GET 的回复约 1MB，一定会出现）。

## 已知限制
- replica 启动时不使用本地数据，所以 master 不可用时 replica 无法启动。阶段 3 如果改成「master 连不上时用本地数据启动」或实现 PSYNC，需要恢复 replica 启动时的 `kvs_snapshot_load` / `kvs_aof_load`；断线重连后的再次全量同步也需要先清空引擎（`kvs_engine_destroy` + `kvs_engine_init`，届时要确认 4 个引擎的 destroy 会把内存还给 `g_pool`）。
- 第 3–8 步之间 replica 崩溃：本地文件仍是旧的，下次启动重新全量同步即可。
- **给阶段 2 的提醒**：io_uring 正在发送 `repl->out` 时，不能往里追加（`send_buf_append` 可能 `realloc` 把缓冲区挪走，内核读到的是已释放的内存）。阶段 2 的增量传播需要另一个缓冲区排队（例如发送中时先写入第二个 `send_buf`，发完后交换），或者用别的办法。`send_buf_append` 的注释里已经写了这一点。

## 实现记录：和计划的偏差
实现时按下面的方式处理了计划里没写到的细节：
1. **新增 `proactor_repl_detach(fd)`**（声明在 `kvstore.h`）：SYNC 已经 attach、但追加快照失败时用它撤销 attach，否则连接会卡在 replica 状态、没有任何数据可发。`conn_close` 也改为调用它来释放 `repl_link`。
2. **「SYNC 之后的行不再执行」在 `kvs_protocol` 里实现**：执行前记下这一行是不是 SYNC，SYNC 成功（回复长度为 0）后把 `pos` 设为 `length`，整个 `rbuf` 视为已处理。之后 `process_conn` 遇到 `conn->repl != NULL` 的连接不再调用 handler，收到的数据直接丢弃；保留 recv 只是为了发现连接断开。
3. **快照分块追加**：`kvs_repl_handle_sync` 先 attach、追加 `FULLSYNC <len>\r\n`，再每次 `read_exact` 64KB 追加一次，不先把整个文件读进一块临时内存，内存里只有 `repl->out` 一份快照。
4. **`proactor_start` 在 `bind` 失败时返回 -1**：原来会带着无效的 socket 继续运行。
5. **新增 `kvs_shutdown()`**（`kvstore.c`）：`kvs_aof_close` + `kvs_engine_destroy` + `memp_destroy`，`main` 的所有退出路径共用；replica 同步失败时也会关闭 AOF。
6. **replica 端读快照**：`recv_snapshot` 每次最多读 64KB、直接写入 `repl.kvs`，读满 `len` 后 `fflush` + `fsync`。`FULLSYNC` 头部用 `strtol` 严格解析，master 回 `ERROR` 等其他内容时打印出来并退出。
7. **`test_replication sync` 额外检查**：断开 replica 连接后，新建一个连接发 `EXIST`，确认 master 仍在正常服务；可选的第 4 个参数是快照最小字节数（默认 16KB + 1），key 很少时可以调小。

## 实现结果（2026-12-01）
- 第 1 步结构重构后：4 个引擎的 `test_kv_store` 全部通过。
- `make -B all` 无警告；`fill` 10000 → `sync` 收到 `FULLSYNC 1150013`；replica `check` 10000 个 key 全部一致，本地 `dump.kvs` 已更新、`append.aof` 只有 5 字节头部；4 个引擎都通过。
- 插桩版本（只在 scratchpad 编译）确认 1.15MB 快照分 18 次部分发送。
- replica 目录放损坏的 `dump.kvs` 不影响启动；连不上 master 时退出码非 0；replica 目录以普通服务器重启后数据都在。
- **未完成**：最终版本上的 `test_kv_store` 回归和 `make test`（权限检查临时故障没跑成）；valgrind 未安装，没有做内存泄漏检查。

## 验证
1. 第 1 步（结构重构）完成后先单独验证：`make all` 无警告，`out/test_kv_store` 全部通过（尤其大批次、部分发送相关用例），确认重构没有改变行为。
2. 在 scratchpad 的目录 A 运行 master：`out/kvstore_hash 9096`，然后 `out/test_replication fill 127.0.0.1 9096 10000`。
3. `out/test_replication sync 127.0.0.1 9096`：打印的 len 约 1.15MB；之后 master 仍能正常响应（可在 valgrind 下运行 master，确认 `repl_link` 无泄漏）。
4. 在目录 B 启动 `out/kvstore_hash 9097 --replicaof 127.0.0.1 9096`，然后 `out/test_replication check 127.0.0.1 9097 10000` 全部通过；目录 B 下 `dump.kvs` 已更新、`append.aof` 只有头部。
5. master 未启动时启动 replica：打印错误并退出，返回值非 0。
6. 停掉 master 后单独以 master 身份（不带 `--replicaof`）在 replica 目录启动，数据仍在（验证本地持久化）。
7. hash / rb_tree / skiptable 各跑一遍；`make test` 仍通过。
