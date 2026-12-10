# RESP 协议 + 特殊字符 + 大 key / 大 value

## Context
老师的要求：kvstore 要支持特殊字符和大 key / 大 value，做法是借鉴 Redis 的 RESP 协议，让 redis-cli、hiredis、redis-benchmark 可以直接操作 kvstore。

现在有三处限制：
- **协议：** 按空格和 `\r\n` 切分（`kvs_split_token`，strtok），所以 value 里不能有空格、`\r\n`。
- **引擎：** 用 C 字符串保存数据（strlen / strcmp / `_dup_string`），所以不能有 `\0`。
- **缓冲：** 一条命令最长 4KB（`KVS_RBUF_MAX`），一次回复最长 16KB（`KVS_RESPONSE_MAX`）。复制的 propagate 也受这个长度限制。

目标：
- 服务端能收 RESP 请求，所有回复都是 RESP；
- key 和 value 可以包含任意字节；
- key 和 value 的大小上限分别由配置文件里的 `max-key-size`、`max-value-size` 决定（见第 0 阶段）；
- 持久化和主从复制也是二进制安全的。

已经定下的选择：
- **命令名：** 只保留带前缀的命令（ASET / HGET / RBDEL …），不新增 Redis 标准的 SET / GET。
- **回复映射：** 用"状态 + 错误"的方式，见第 3 节的表。
- **inline 格式：** 保留。第一个字节是 `*` 就按 RESP 解析，否则按行解析，和 Redis 一样。
- **新测试：** 用 hiredis 写。`libhiredis-dev` 需要你自己用 sudo 安装。

执行的第一步：把这份计划保存到 `.ai/resp-protocol.md`。

计划分 6 个阶段（0–5），每个阶段完成后都能编译，也都能单独测试。

## 0. 配置：key / value 大小上限（`src/config/config.{h,c}`、两个 conf 文件）
- **新设置**，在 `kvstore.conf` 里新增 `# ===== limits =====` 一节：
  ```
  max-key-size        1m      # 一个 key 最多多少字节（required）
  max-value-size      512m    # 一个 value 最多多少字节（required）
  ```
  - 和其他设置一样没有默认值，两个都是 **required**；
  - 值用现有的 `parse_size` 解析，支持 k / m / g 后缀；
  - 不做范围检查，和你之前的要求一致；
  - `kvstore-replica.conf` 也要加上，**而且应该和 master 一样**：replica 的上限比 master 小的话，master 传过来的大写入会被 replica 拒绝，主从数据就不一致了。
- **`config.h`：** 新增 `struct kvs_limit_config { size_t max_key_size; size_t max_value_size; }`，作为 `struct kvs_config` 的 `limit` 字段。
- **`config.c`：** 新增 `apply_max_key_size`、`apply_max_value_size`，在 `settings[]` 里加两行，`required = 1`。
- **引擎不检查上限**：引擎不知道配置，上限由下面这些地方检查：
  - **协议层：** 解析 RESP 时，单个 bulk 的长度大于 `max(max-key-size, max-value-size)` 就算格式错误；按命令检查时，key 超过 `max-key-size` 回 `-ERR key too large`，value 超过 `max-value-size` 回 `-ERR value too large`；
  - **网络层：** rbuf 的增长上限是 `max-key-size + max-value-size + 64KB`；
  - **持久化不检查：** 上限只限制新写入。加载 snapshot / AOF 时文件里有多长就读多长，文件坏了就是坏了，不做额外的防护检查。

## 1. 引擎二进制安全（`src/kv_engine/*`）
- **`kvs_types.h`：**
  - 新增 `kvs_key_cmp(a, alen, b, blen)`：先对两者较短的长度做 memcmp，相等时再比较长度。rbtree 和 skiplist 用它来排序；
  - `kvs_traversal_cb` 改为 `(const char *key, size_t klen, const char *value, size_t vlen, void *ctx)`。
- **四个数据结构**（array / hash / rbtree / skiplist）：
  - 节点保存 `key, klen, value, vlen`；
  - `_dup_string` 改成 `_dup_bytes(m, data, len)`：拷贝 len 字节，末尾仍补一个 `'\0'`，只方便调试，不依赖它；
  - 比较：相等判断用"长度相同 + memcmp"，排序用 `kvs_key_cmp`；
  - hash 函数按 len 个字节计算，不再遇到 `'\0'` 就停。
- **接口改成带长度：**
  - `set(inst, key, klen, value, vlen)`、`mod(...)` 同样带长度；
  - `get(inst, key, klen, size_t *vlen)` 返回 `const char *`；
  - `del` 和 `exist` 改为 `(key, klen)`；
  - `engine.h`、`engine.c` 的 `kvs_engine_xxx` 跟着改。返回值的含义不变。
- **内存池不用改：** 大于一个 block 的申请本来就会 fallback 到 malloc（`kvs_malloc`）。
- **单元测试：** `tests/test_hash.c`、`test_array.c` 改成新签名，并增加 key 里含 `\0`、长度不同但前缀相同（`"ab"` 和 `"ab\0"`）的用例。

## 2. 持久化 + 复制二进制安全
- **snapshot 和 AOF 的文件格式不变**，本来就是 `klen u32 + bytes`，所以旧的 `dump.kvs` 和 `append.aof` 仍然能加载。
  - `snapshot_write_cb` 和 `kvs_aof_append(engine, op, key, klen, value, vlen)` 改用传进来的长度，不再用 strlen；
  - 删掉读文件时的 `KVS_SNAPSHOT_MAX_LEN`（1MB）检查（`snapshot.c` 的 `read_string`、`aof.c` 里的同一处），以及这个常量本身：加载时不检查长度，文件里写多长就读多长。
- **`kvs_repl_propagate(cmd, key, klen, value, vlen)`：** 不再用 snprintf 拼一行文本，改为用 `resp_write_command` 把命令组装成 RESP 数组，写进堆上的 `kvs_buf`，再调 `net_repl_broadcast`。
  - replica 收到的复制流本来就会经过 `kvs_protocol`，所以会自动走 RESP 解析，复制也就二进制安全了。
  - 这样也去掉了"命令太长无法 propagate"的限制。
- **不变的部分：** replica 发的 `SYNC\r\n`（inline）和 master 回的 `FULLSYNC <len>\r\n` 头。这部分由 replica 自己的阻塞代码读，不走 RESP。
- `tests/test_persist.c` 改成新签名，并增加带 `\0`、`\r\n`、1MB 以上 value 的 save → load 往返测试。

## 3. 协议层：新模块 `src/protocol/resp.{h,c}` + `src/common/kvs_buf.{h,c}`
- **`kvs_buf`：** 可增长的输出缓冲 `{char *data; size_t len, cap;}`，提供 `kvs_buf_append` 和 `kvs_buf_free`。
  - 放在 `common/` 下，因为网络层和协议层都要用，这样依赖方向仍然是向下的。
- **解析：** `int resp_parse(const char *buf, size_t len, struct resp_cmd *cmd)`，返回值：
  - `> 0`：一条完整的命令，返回它占的字节数；
  - `0`：命令不完整，等更多数据；
  - `-1`：格式错误，同时给出错误信息。
- **`KVS_MAX_ARGS` 代替 `KVS_MAX_TOKENS`：**
  - 删掉 `KVS_MAX_TOKENS`（128）以及使用它的 `kvs_split_token`；
  - 新增 `#define KVS_MAX_ARGS 3`，即 `commands[]` 里最大的 argc（`HSET key value`），注释写明这一点。以后加了参数更多的命令，再调大它；
  - 它只表示 `argv[]` 数组的容量，**不再是一种错误**：解析器会完整解析每一个参数，让流保持同步，但只把前 `KVS_MAX_ARGS` 个参数的指针和长度存进 `argv[]`，`argc` 记的是真实个数；
  - 参数太多和参数太少走同一条路：`kvs_filter_protocol` 里现有的 `argc != cmd->argc` 检查会回 `-ERR wrong number of arguments`，连接不会断开；
  - `*N` 不需要单独设上限：每个参数至少 6 字节（`$0\r\n\r\n`），读缓冲的上限已经限住了 N。
- **`struct resp_cmd`：** `{int argc; const char *argv[KVS_MAX_ARGS]; size_t argv_len[KVS_MAX_ARGS];}`。指针直接指向 rbuf。**解析时不修改 rbuf**：不完整的命令下次会从头重新解析。
  - 第一个字节是 `*`：按 RESP 数组解析，每个元素必须是 `$len\r\n<bytes>\r\n`。长度大于 `max(max-key-size, max-value-size)`、或者应该是 `$` 的地方不是，都算格式错误。
  - 否则按 inline 解析（多出来的词同样只计数、不存）：找到 `\n` 为止，按空格切分，只记录指针和长度。这部分代替 strtok 版本的 `kvs_split_token`。
- **回复：**
  - 写 RESP 回复的函数：`resp_add_status(out, "OK")`、`resp_add_error(out, "ERR ...")`、`resp_add_int`、`resp_add_bulk(out, data, len)`、`resp_add_nil`；
  - 组装命令的函数：`resp_write_command(out, argc, argv, lens)`，给 propagate 用。
- **`src/kvstore.c`：**
  - `kvs_protocol(msg, len, struct kvs_buf *out, int *consumed)` 循环调用 `resp_parse`。不完整就 break；格式错误就回 `-ERR Protocol error: ...`，并返回 1，表示"发完就关闭连接"，和 Redis 的做法一样。
  - pipeline 的反压：`out->len` 超过 `KVS_RESPONSE_SOFT_MAX`（16KB）就停止，剩下的命令下一轮再处理。单个回复可以超过这个值，比如 GET 一个大 value。
  - `kvs_filter_protocol(const struct resp_cmd *cmd, struct kvs_buf *out)`：查命令时按长度比较，并且不区分大小写，因为 redis-cli 会按用户输入的大小写发。

  回复对应表：

  | 情况 | 回复 |
  |---|---|
  | SET / MOD / DEL / SAVE 成功 | `+OK` |
  | xGET 找到 | `$<len>\r\n<bytes>\r\n` |
  | xGET 不存在 | `$-1` |
  | xEXIST | `:1` / `:0` |
  | SET 时 key 已存在 | `-ERR key exists` |
  | MOD / DEL 时 key 不存在 | `-ERR no such key` |
  | 在 replica 上写 | `-READONLY You can't write against a read only replica.` |
  | aof 模式下 SAVE | `-ERR SAVE is not available in aof mode` |
  | 不认识的命令 | `-ERR unknown command '<name>'`（包括 redis-cli 交互模式发的 `COMMAND DOCS`、redis-benchmark 启动时发的 `CONFIG GET`，它们收到错误会继续工作） |
  | 参数个数不对 | `-ERR wrong number of arguments for '<name>' command` |

- **`msg_handler` 的签名**（`src/net/net.h`）改成 `int (*)(char *msg, int length, struct kvs_buf *out, int *consumed)`，返回值：0 正常，1 发完就关闭，-1 出错。

## 4. 网络层（`src/net/reactor.c`、`src/net/proactor.c`，两个按同样方式改）
- **rbuf 改成堆上分配，按需增长：**
  - 初始 4KB；满了就翻倍，上限是 `max-key-size + max-value-size + 64KB`，留出命令名和协议头的空间；超过上限就回 `-ERR Protocol error: too big`，并关闭连接；
  - 处理完以后，如果 rbuf 已经清空、而且容量大于 64KB，就缩回 4KB，免得空闲连接一直占着大块内存。
- **回复缓冲：** 去掉固定的 `wbuffer[KVS_RESPONSE_MAX]`，改用每个连接一个 `kvs_buf` 加已发送偏移量。reactor 里现有的 `send_buf` 增长逻辑可以合并进 `kvs_buf`。
- 删除"满 4KB 还没有 `\n` 就报错"的判断（`reactor.c:314`、`proactor.c:272`），以及 `run_master_stream` 里的 `KVS_RBUF_MAX` 检查，改为上面的上限判断。
- `conn_list[1024]` 里不再内嵌 20KB 的数组，连接不活跃时只占很少内存。
- 在 `conn_close` 里释放 rbuf 和回复缓冲。

## 5. 测试、构建、文档
- **前提：** `sudo apt install libhiredis-dev`，由你执行。想用 redis-benchmark 的话再装 `redis-tools`。
- **Makefile：**
  - 新目标 `out/test_resp`，链接 `-lhiredis`，并加入 `make all`；
  - `SERVER_SRC` 和 `SERVER_HDR` 加上 `src/protocol/resp.c`、`src/common/kvs_buf.c`；
  - `compile_flags.txt` 不需要改。
- **新增 `tests/integration_test/test_resp.c`**（hiredis，地址固定 127.0.0.1:9999，和其他集成测试一致）。对四个引擎各测一遍：
  - **特殊字符：** key 和 value 里含空格、`\r\n`、`\0`、UTF-8 中文、长度为 0 的 value，写入后读回逐字节比较。用 `redisCommand(c, "HSET %b %b", k, klen, v, vlen)`；
  - **大 value：** 1KB、64KB、1MB、16MB，SET 以后 GET 回来比较；
  - **超过上限：** key 比 `max-key-size` 大 1 字节，应回 `-ERR key too large`；value 同理（测试用的服务端配置里把两个上限设小，比如 1k / 32m）；
  - **回复类型：** `REDIS_REPLY_STATUS "OK"`、`NIL`、`INTEGER 1/0`、`ERROR "ERR key exists"`；
  - **pipeline：** 用 `redisAppendCommand` 连续发 1000 条，再逐条 `redisGetReply` 检查。
- **原始 socket 测试**（同一个文件里，用 `net_util`）：
  - 一条 RESP 命令一次只发 1 个字节，结果必须正确；
  - 同一个 pipeline 里混合 inline 和 RESP 命令；
  - 发错误格式（比如 `*1\r\n$abc\r\n`），应收到 `-ERR Protocol error`，并且连接被关闭。
- **更新现有测试的期望回复**，请求仍然用 inline 格式：
  - `tests/test_kv_store.c`、`tests/test_replication.c`；
  - `tests/integration_test/` 下的 write_50k / read_50k / perf；
  - 例如 `"OK\r\n"` 改成 `"+OK\r\n"`，`"King\r\n"` 改成 `"$4\r\nKing\r\n"`，`"NO EXIST\r\n"` 改成 `"$-1\r\n"` 或 `"-ERR no such key\r\n"`。
- **README（中文）：** 新增 RESP / redis-cli 一节，更新命令回复说明，说明 `max-key-size` / `max-value-size` 两个设置。

## 涉及文件
- **修改：** `src/kv_engine/*`、`src/persistence/{snapshot.c,aof.c,persist.h}`、`src/replication/{replication.c,repl.h}`、`src/net/{net.h,reactor.c,proactor.c}`、`src/kvstore.c`、`Makefile`、`README.md`，以及前面列出的测试。
- **新增：** `src/protocol/resp.{h,c}`、`src/common/kvs_buf.{h,c}`、`tests/integration_test/test_resp.c`、`.ai/resp-protocol.md`。
- **复用：** `kvs_malloc` 的 malloc fallback（`mem_pool.c`），持久化文件里已有的长度前缀格式，`net_repl_broadcast`，以及 reactor 里 `send_buf_append` 的增长逻辑。

## 验证
服务端都起在 scratchpad 里，用自己的端口，不碰你在 9999 上跑的服务端。
1. 每个阶段：`make all` 没有警告（`NET_SRC=src/net/proactor.c` 也要能编译），`make test` 通过。
2. 第 1、2 阶段：单元测试通过；aof 和 snapshot 两种模式下，带 `\0` 的数据重启后仍然一致。
3. 第 3、4 阶段：
   - `test_kv_store`、`test_replication` 的 fill / check / stream / readonly 都通过；
   - `test_resp` 全部通过；
   - 起一对 master 和 replica，在 master 上写入带 `\r\n`、`\0` 和 1MB 的 value，在 replica 上用 hiredis 读回来比较。
4. **redis-cli 手动检查：**
   - `redis-cli -p <port> HSET "a b" "x\ny"`、`HGET "a b"`；
   - 交互模式能正常输入命令；
   - `redis-cli -p <port> HGET nokey` 显示 `(nil)`。
5. **redis-benchmark**（如果装了）：`redis-benchmark -p <port> -n 100000 -r 100000 HGET key:__rand_int__`，以及 `RBSET` 的自定义命令，用来测 QPS。只有前缀命令时，SET 撞到重复 key 会算错误，这一点会在 README 里说明。
