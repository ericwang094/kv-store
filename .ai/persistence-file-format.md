# 持久化文件格式调整：snapshot v3 + 可关闭的校验和，AOF 改成 RESP

## Context
现在的两种持久化文件（`src/persistence/persist.h`）：
- **snapshot（v2）：** `[magic "KVS1"][version u8][count u32]`，然后 `count` 条 `[engine u8][klen u32][key][vlen u32][value]`，最后 `[crc u32]`。CRC 只覆盖记录，不包括文件头。
- **AOF（v2）：** `[magic "KAOF"][version u8]`，然后每条 `[op u8][engine u8][klen u32][key][vlen u32][value][crc u32]`。

要改的：
1. **去掉 snapshot 头里的 `count u32`。** 它原来的作用：文件里没有结束标记，加载时靠 `count` 知道"读多少条记录后就该读 CRC 了"。因为保存前不知道总数，保存时先写一个 0 占位，遍历完再 `pwrite` 回偏移 5（`KVS_SNAPSHOT_COUNT_OFFSET`）。去掉它以后，要换成结束标记。
2. **每条记录不再带 1 字节的 engine。** 保存时按引擎逐个遍历，同一个引擎的数据在文件里本来就是连续的，所以改成"每个引擎写一次"。
3. **snapshot 的校验和可以关掉**，和 Redis 的 `rdbchecksum` 一样：新增配置 `snapshot-checksum yes|no`。
4. **AOF 改成 RESP 文本命令，和 Redis 一样**：去掉文件头和每条记录的 CRC；新增配置 `aof-load-truncated yes|no`。

已经定下的选择：
- **旧文件拒绝加载**：v2 的 snapshot 和二进制的 KAOF 文件，都识别出来并给出明确提示后拒绝启动，由你手动删除。不保留读旧格式的代码。
- **新配置按用途必填**：`snapshot-checksum` 在所有模式下都必填（aof 和 none 模式下，主节点给从节点做全量同步时仍然要写 `repl.kvs`）；`aof-load-truncated` 只在 `persistence aof` 时必填，和 none 模式下文件名可以不填是同一种规则。

执行的第一步：把这份计划保存到 `.ai/persistence-file-format.md`。

## 1. snapshot v3 格式（`src/persistence/snapshot.c`、`persist.h`）
```
[magic "KVS1"][version u8 = 3]
[engine u8]                                   ← 引擎段：后面的记录都属于这个引擎
  [klen u32][key][vlen u32][value]  ...         这个引擎的每一条记录，不再带 engine
  [0xFFFFFFFF]                                 ← 段结束：klen 位置上的特殊值
[engine u8] ... [0xFFFFFFFF]                   ← 四个引擎各一段，顺序就是遍历顺序
[0xFF]                                         ← 文件结束标记（EOF）
[crc u32]                                      ← magic 到 EOF 的每一个字节；0 = 没有计算
```
- **为什么这样区分引擎最省：**
  - 每个引擎的固定开销只有 5 字节（1 字节引擎号 + 4 字节段结束标记），**和记录条数无关**。原来是每条记录 1 字节。
  - 段结束标记复用 `klen` 的位置：读到 `0xFFFFFFFF` 就是段结束，否则就是下一条记录的 `klen`。所以记录本身不用多加任何字节。
  - 用结束标记，而不是在段头写条数：保存时边遍历边写，不用事先知道条数，也就不用回头 `pwrite`。这也是去掉 `count` 的同一个理由。
  - Redis 的 RDB 每条记录都有 1 字节类型，再加 `SELECTDB` 切换库，所以这个方案每条记录比 RDB 还少 1 字节。
  - 代价：固定开销从 13 字节（头 9 + crc 4）变成 30 字节（头 5 + 4 段 × 5 + EOF 1 + crc 4），记录超过 17 条就比原来小。空引擎也写一段（5 字节），这样保存逻辑最简单。
- **保存（`kvs_snapshot_save`）：**
  - 写 `magic + version`；每个引擎写 `[engine]`，遍历时只写 `klen key vlen value`，遍历完写 `0xFFFFFFFF`；最后写 `0xFF` 和 CRC；
  - 删掉 `count` 占位和回头 `pwrite`，以及 `KVS_SNAPSHOT_COUNT_OFFSET`；`snapshot_ctx_t` 不再需要 `count` 和 `engine`；
  - CRC 从第一个字节（magic）一直算到 EOF 字节，`put_bytes` 和 `write_bytes` 不再区分，统一累加；
  - `klen` 或 `vlen` 大于等于 `0xFFFFFFFF` 时保存失败。这样既避开段结束标记，也避开现在 `(uint32_t)` 强转时静默截断的问题。实际上受 `max-key-size` / `max-value-size` 限制，不会出现。
- **加载（`kvs_snapshot_load`）：** 读完 magic 和 version 后循环读 1 字节：
  - `< KVS_ENGINE_END`：进入这个引擎的段，循环读 u32，是 `0xFFFFFFFF` 就结束这一段，否则当作 `klen` 读一条记录；
  - `0xFF`：EOF，跳出循环；
  - 其他值：报 `bad engine`；
  - 文件在 EOF 之前就结束了：报 `truncated`；
  - 然后读 CRC 并检查（见第 2 节），EOF + CRC 之后不能再有多余字节；
  - 加载完打印 `snapshot loaded: N keys`，N 是加载时数出来的。
- **旧文件：** 只认 version 3。`version != KVS_SNAPSHOT_VERSION` 时一律报 `unsupported snapshot version N (only 3)`，拒绝加载，不再区分 1 和 2。
- `persist.h` 的格式注释改成上面的 v3，`KVS_SNAPSHOT_VERSION` 改成 3，新增 `KVS_SNAPSHOT_SECTION_END 0xFFFFFFFFu`、`KVS_SNAPSHOT_EOF 0xFF`。

## 2. snapshot-checksum（`config.{h,c}`、`snapshot.c`、`kvstore.c`）
- **配置：** `snapshot-checksum yes|no`，在所有模式下都必填。存到 `g_cfg.persist.snapshot_checksum`（int，0/1）。新增一个通用的 `apply_yes_no`，给第 3 节的配置项共用。
- **持久化模块不读 `g_cfg`：** 新增 `void kvs_snapshot_set_checksum(int on)`，由 `main` 在加载任何数据之前调用一次，和 `kvs_aof_open` 的做法一样，persistence 仍然不依赖 config。
- **保存：** `yes` 写真实的 CRC，`no` 写 0，并跳过 CRC 计算。
- **加载**（和 Redis 一样）：
  - `no`：不校验；
  - `yes` 且文件里的 CRC 是 0：说明保存时关掉了校验，打印 `<file> was saved with snapshot-checksum no: not checked`，然后接受；
  - `yes` 且不一致：`crc mismatch`，加载失败。主节点拒绝启动；从节点全量同步失败，也拒绝启动。
- **主从：** 主节点 `no`、从节点 `yes` 时，从节点收到的 `repl.kvs` 的 CRC 是 0，会打印警告并接受，不会因此同步失败。
- **注意：** 和 Redis 一样，真实 CRC 恰好为 0 的文件会被当成"没有校验"，概率是 1/2³²。

## 3. AOF 改成 RESP（`aof.c`、`persist.h`、`kvstore.c`）
- **格式：** 没有文件头，就是一条接一条的 RESP 数组，和发给从节点的复制流完全相同，可以直接 `cat`：
  ```
  *3\r\n$4\r\nHSET\r\n$4\r\nname\r\n$4\r\neric\r\n
  *2\r\n$5\r\nRBDEL\r\n$1\r\nk\r\n
  ```
  命令名本身就带了引擎和操作（`HSET` / `RBDEL` …），所以不需要 op 和 engine 字节。
- **写：** `kvs_aof_append(const char *cmd, const char *key, size_t klen, const char *value, size_t vlen)`，和 `kvs_repl_propagate` 的签名一样。
  - 用 `resp_add_command`（`src/protocol/resp.c`）把命令组装进一个复用的 `static struct kvs_buf`，然后照旧 `kvs_uring_write` + `kvs_uring_fsync`，写完 `kvs_buf_shrink(&buf, 64K)`；
  - `kvstore.c` 的 SET / MOD / DEL 三处改成传 `c->name`；
  - 删掉 `KVS_AOF_OP_*`、`KVS_AOF_MAGIC`、`KVS_AOF_VERSION`、`KVS_AOF_HEADER_SIZE`、`aof_record_t`、`aof_read_record`、`take_field`、`take_u32`，以及文件顶部的小端检查。
- **`kvs_aof_open`：** 不再写文件头，只用 `O_APPEND | O_CREAT` 打开。`kvs_aof_reset` 改成截断到 0。
- **读（`kvs_aof_load(path, int load_truncated)`）：**
  - 用 `kvs_map_open` 把整个文件 mmap 进来，循环调用 `resp_parse`（limits 都设成 `SIZE_MAX / 2`，不做大小限制，和"加载时不检查上限"一致）。每条命令必须以 `*` 开头，因为写入的一定是 RESP，碰到 inline 格式就算文件损坏；
  - **命令怎么执行：** 命令表在第 3a 部分已经抽成了 `src/command/command.{h,c}`，所以 `aof.c` 自己就能执行命令，不需要回调：用 `kvs_find_command` 找到命令，用 `kvs_is_write` 只接受 SET / MOD / DEL，检查 argc，再调用 `kvs_command_exec_write`；不回复、不传播给从节点、不再写 AOF、不检查大小。它的返回值 0 = 执行了，> 0 = 跳过（比如 SET 的 key 已存在），< 0 = 引擎出错；不认识的命令、不是写命令、参数个数不对，都算损坏；
  - `resp_parse` 返回 `> 0`：执行这条命令。查不到命令、参数不对或者引擎出错，都报出偏移量并拒绝启动；
  - 返回 `-1`（格式错误）：报 `corrupt command at offset X: <原因>`，拒绝启动，文件不动；
  - 返回 `0`（文件在命令中间结束）：尾部被截断，按 `aof-load-truncated` 处理（见下）；
  - 文件开头是 `KAOF` 时报 `<file> is the old binary AOF format, no longer supported (delete it)`。
- **`aof-load-truncated yes|no`**（只在 `persistence aof` 时必填，由 `check_persist` 检查）：
  - `yes`：打印 `aof: last command is incomplete, dropping N bytes at offset X`，把文件截断到最后一条完整命令的末尾，然后正常启动。这就是现在 TORN 的处理方式；
  - `no`：打印 `aof ends with an incomplete command at offset X: fix the file, or set aof-load-truncated yes`，拒绝启动，文件不动。
- **已知局限（Redis 也一样）：** 中间某条命令的 `$长度` 坏成一个很大的数时，看起来也像"尾部被截断"。在 `yes` 下，它后面的命令都会被截掉。日志会打印偏移量和丢掉的字节数，方便发现；不想冒这个险就设成 `no`。
- **依赖方向：** persistence 开始引用 `protocol/resp.h` 和 `common/kvs_buf.h`，这两个都是更底层的模块，不会形成循环。Makefile 里 `out/test_persist` 要加上 `src/protocol/resp.c`、`src/common/kvs_buf.c` 和它们的头文件。

## 4. 配置文件和启动（`config.{h,c}`、`kvstore.c`、两个 conf）
- `struct kvs_persist_config` 加 `int snapshot_checksum; int aof_load_truncated;`。`settings[]` 加两行：`snapshot-checksum` 是 `required = 1`，`aof-load-truncated` 是 `required = 0`。
- `check_persist`：模式是 aof 而没有填 `aof-load-truncated`，报 `persistence aof needs aof-load-truncated`。因为 yes/no 解析后是 0/1，要另外记一个"填过没有"的标记，比如用 -1 表示没填，在 `kvs_config_load` 开头初始化。
- `main`：
  - 在加载数据之前调用 `kvs_snapshot_set_checksum(g_cfg.persist.snapshot_checksum)`；
  - aof 分支调用 `kvs_aof_load(appendfilename, g_cfg.persist.aof_load_truncated)`；
  - 启动打印加上 `snapshot-checksum yes/no`，aof 模式再加 `aof-load-truncated yes/no`。
- `kvstore.conf` 和 `kvstore-replica.conf`：
  - 加 `snapshot-checksum yes`，注释说明它对应 Redis 的 `rdbchecksum`，以及 no 时写 0、加载时跳过；
  - 加 `aof-load-truncated yes`，注释说明只在 aof 模式下需要。

## 5. 测试
- **`tests/test_persist.c`：**
  - 更新文件头注释里的字节布局和 `OFF_*` 常量，`TWO_KEYS_SIZE` 改成新的大小；
  - `test_save_byte_layout`：按 v3 逐字节比较，包括 4 个引擎段、段结束标记、EOF 和 CRC；
  - 损坏文件：原来的 `count too small/large` 换成 `missing EOF`、`bad section byte`、`truncated inside a section`、`version 1 / 2 / 4 refused`；`flipped data byte` 分 checksum yes（失败）和 no（成功）两种；再加 `crc 0 + yes 时接受`；
  - AOF：`kvs_aof_append` 改成新签名，加载不用回调（`test_persist` 多链接 `src/command/command.c`）；补充以下用例：
    - 文件内容是 RESP 文本（直接比较字节）；
    - 二进制 key / value 的往返；
    - 尾部截断：yes 时截断并加载前面的命令，no 时拒绝且文件不变；
    - 中间损坏（`$` 后面不是数字）时拒绝；
    - `KAOF` 开头的旧文件被拒绝；
    - 不认识的命令被拒绝。
- **服务端**（scratchpad 里，端口不和你的冲突）：
  - aof 模式：用 redis-cli 写入，`cat append.aof` 能看到 RESP 命令，重启后数据还在；手动截掉文件最后几个字节，yes 能启动、no 拒绝启动；
  - snapshot 模式：`snapshot-checksum no` 时文件最后 4 字节是 0，改坏一个字节后仍能加载；`yes` 时同样改坏会拒绝启动；
  - 旧格式文件（`git stash` 前用旧版本生成的 `dump.kvs` / `append.aof`）被拒绝，提示清楚；
  - 主从：主节点 `snapshot-checksum no`、从节点 `yes`，`test_replication` fill / check / stream / sync / syncstream 通过；
  - 配置：`persistence aof` 缺 `aof-load-truncated`、任何模式缺 `snapshot-checksum`、值不是 yes/no，都拒绝启动。
- **回归：** `make all` 没有警告（NtyCo 和 `NET_SRC=src/net/reactor.c` 都编译），`make test`、`test_kv_store`、`test_ntyco` 通过。

## 6. 文档
- `persist.h` 的两段格式注释改成新格式。
- `config.h` 头部注释加两个配置项。
- README：配置说明加两项（对应 Redis 的 `rdbchecksum`、`aof-load-truncated`）；"实现的功能"里描述 snapshot v3 和 RESP 格式的 AOF，并说明旧文件不再支持。

## 涉及文件
- **修改：** `src/persistence/{persist.h,snapshot.c,aof.c}`、`src/config/config.{h,c}`、`src/kvstore.c`、`Makefile`（`out/test_persist`）、`tests/test_persist.c`、`kvstore.conf`、`kvstore-replica.conf`、`README.md`。
- **复用：** `resp_add_command` / `resp_parse`（`src/protocol/resp.c`）、`kvs_buf`（`src/common/kvs_buf.c`）、`kvs_map_*`（`persist_util.c`）、`kvs_uring_write` / `kvs_uring_fsync`（`uring_file.c`）、`kvs_find_command` / `kvs_is_write` / `kvs_command_exec_write`（第 3a 部分抽出的 `src/command/command.c`）。
- **不改：** `replication.c`（全量同步仍然收发 snapshot 文件，magic 还是 `KVS1`，`test_replication` 的检查不受影响）。

## 验证
1. `make all` 没有警告，`make test` 通过（ASan）。
2. 第 5 节的服务端检查全部符合预期。
3. 用自带的 `kvstore.conf` 启动：SAVE 后的 `dump.kvs` 按 v3 格式写出；切到 aof 模式后，`append.aof` 用 `cat` 能直接读。

## 分步执行
上面的内容一次改完太多，分成 4 个部分做。每个部分做完都能编译、测试通过，可以单独提交；做完一个部分就停下来汇报，确认后再做下一个。具体做法和上面各节相同。

### 顺序和依赖
```
第 1 部分 snapshot v3 格式  ──▶  第 2 部分 snapshot-checksum
第 3a 部分 抽出 command 模块 ──▶  第 3 部分 AOF 改成 RESP  ──▶  第 4 部分 aof-load-truncated
```
snapshot 和 AOF 两条线互不依赖，按 1 → 2 → 3a → 3 → 4 的顺序做。第 2 部分改的是第 1 部分写出的 CRC 代码；第 3 部分的 AOF 加载要用第 3a 部分抽出的命令表；第 4 部分改的是第 3 部分写出的加载代码。所以每条线内部必须按顺序。

### 第 1 部分：snapshot v3 格式（不加任何配置）
**做什么**（原计划第 1 节）：
- 去掉头里的 `count u32` 和回头 `pwrite`（`KVS_SNAPSHOT_COUNT_OFFSET`）；
- 每个引擎写一段：`[engine u8]` + 记录 + 段结束标记 `[0xFFFFFFFF]`，记录里不再带 engine；
- 文件末尾 `[0xFF]` EOF + `[crc u32]`，CRC 从 magic 一直算到 EOF（文件头也包括）；
- `klen` / `vlen` ≥ `0xFFFFFFFF` 时保存失败；
- 只认 version 3，其他一律报 `unsupported snapshot version N (only 3)`。

这一部分 CRC **总是写、总是校验**，行为和现在一样。

**文件：**
- `src/persistence/snapshot.c`：save、load、`snapshot_ctx_t`；
- `src/persistence/persist.h`：格式注释，`KVS_SNAPSHOT_VERSION 3`，`KVS_SNAPSHOT_SECTION_END`、`KVS_SNAPSHOT_EOF`；
- `tests/test_persist.c`：snapshot 部分的字节布局、`OFF_*` / `TWO_KEYS_SIZE`，以及损坏文件的用例；
- README 里描述 snapshot 格式的那一句。

**验证：**
- `make test` 通过；
- 服务端在 snapshot 模式下 SAVE 后重启，数据还在；
- `test_replication` 的 sync / syncstream 通过（全量同步用的也是 snapshot 文件）；
- 旧的 v2 `dump.kvs` 被拒绝，提示清楚。

### 第 2 部分：snapshot-checksum yes|no
**做什么**（原计划第 2 节，以及第 4 节里和它相关的部分）：
- **配置：** `snapshot-checksum` 在所有模式下都必填。新增通用的 `apply_yes_no`，字段 `g_cfg.persist.snapshot_checksum`；
- **接口：** `kvs_snapshot_set_checksum(int on)`，由 `main` 在加载数据之前调用；
- **保存：** `no` 时 CRC 写 0；
- **加载：** `no` 时跳过校验；`yes` 遇到 0 时打印警告并接受；`yes` 时不一致就失败；
- **启动打印：** 加上 `snapshot-checksum yes/no`。

**文件：**
- `src/config/config.{h,c}`；
- `src/persistence/{snapshot.c,persist.h}`；
- `src/kvstore.c`；
- `kvstore.conf`、`kvstore-replica.conf`；
- `tests/test_persist.c`：checksum 的 yes / no / 0 三种情况；
- README 配置说明。

**验证：**
- `make test` 通过；
- 缺少这一项、或者值不是 yes/no，都拒绝启动；
- `no` 时文件最后 4 字节是 0，改坏一个数据字节仍能加载；`yes` 时同样改坏会拒绝启动；
- 主节点 `no`、从节点 `yes` 时，`test_replication` fill / check / stream / sync / syncstream 通过。

### 第 3a 部分：把命令表抽成 command 模块（纯搬迁，不改行为）
**为什么：** 第 3 部分的 AOF 加载要把 `HSET` 这样的命令名翻译成"哪个引擎、什么操作"，这张表现在在 `kvstore.c` 里，persistence 看不到。原计划用回调绕过去；改成把命令表抽成独立模块，kvstore 和 persistence 都直接用它，和 Redis 加载 AOF 时用同一张命令表（`lookupCommand`）是一个思路。

**依赖关系：**
```
   kvstore.c          persistence/aof.c
        ╲                  ╱
         ▼                ▼
     command/command.{h,c}        ← 命令表 + 查找 + 执行写命令
              │
              ▼
     kv_engine/engine.h
```
依赖只往下走：`command` 只依赖 engine，不依赖网络、复制、配置、回复。

**做什么：**
- 新建 `src/command/command.h`、`src/command/command.c`，从 `kvstore.c` 原样搬入：
  - `enum KVS_OP_*`；
  - `struct kvs_command` 和 `commands[]`（表本身放在 `command.c` 里，`static`）；
  - `kvs_find_command(name, len)`：按长度比较、不区分大小写；
  - `kvs_is_write(op)`：SET / MOD / DEL。
- 新增 `int kvs_command_exec_write(const struct kvs_command *c, const char *key, size_t klen, const char *value, size_t vlen)`：
  - 按 `c->op` 调用 `kvs_engine_set` / `kvs_engine_mod` / `kvs_engine_del`，返回引擎的返回值（0 成功，> 0 SET 时 key 已存在、MOD / DEL 时 key 不存在，< 0 出错）；
  - 不是写命令就返回 -1；
  - 只做"改引擎"这一件事：回复、传播给从节点、写 AOF、检查大小，都由调用方决定。
- `kvstore.c`：
  - 删掉搬走的部分，改成 `#include "command/command.h"`；
  - `kvs_filter_protocol` 里 SET / MOD / DEL 三个分支的引擎调用改成 `kvs_command_exec_write`。三个分支后面的传播、写 AOF、回复保持不变（它们的回复文字不同：SET 是 `key exists`，MOD / DEL 是 `no such key`）。
- `Makefile`：`SERVER_SRC` 加 `src/command/command.c`，`SERVER_HDR` 加 `src/command/command.h`。
- `compile_flags.txt` 不用改（已经有 `-Isrc`）。

**文件：** 新增 `src/command/command.{h,c}`；修改 `src/kvstore.c`、`Makefile`。

**验证：**
- `make all` 没有警告（NtyCo 和 reactor 两种都编译）；
- `make test`、`test_kv_store`（覆盖所有命令、错误回复、pipeline）、`test_ntyco` 通过；
- `test_replication` 的 fill / check / stream / readonly 通过（只读检查用到 `kvs_is_write`）；
- 行为和改动前完全一样。

### 第 3 部分：AOF 改成 RESP（不加配置，截断的处理方式保持现在的样子）
**做什么**（原计划第 3 节，`aof-load-truncated` 除外）：
- **格式：** AOF 没有文件头，内容就是一条条 RESP 命令；
- **写：** `kvs_aof_append(cmd, key, klen, value, vlen)` 用 `resp_add_command` 组装，`kvstore.c` 的三处传 `c->name`；
- **读：** `kvs_aof_load(path)` 用 `resp_parse` 解析，再用第 3a 部分的 `kvs_find_command` + `kvs_is_write` 找到命令、检查参数个数，由 `kvs_command_exec_write` 执行，不需要回调；
- **截断：** 文件最后一条命令不完整时，和现在一样**自动截掉后启动**（相当于固定为 yes）；
- **报错：** 格式错误、命令不认识，都报出偏移量并拒绝启动；`KAOF` 开头的旧文件被拒绝；
- **删掉：** 二进制格式的全部代码和常量（`KVS_AOF_OP_*`、`KVS_AOF_MAGIC/VERSION/HEADER_SIZE`、`aof_record_t` 等）。

**文件：**
- `src/persistence/{aof.c,persist.h}`；
- `src/kvstore.c`：三处 `kvs_aof_append` 改传 `c->name`；
- `Makefile`：`out/test_persist` 加上 `resp.c`、`kvs_buf.c`、`command.c`；
- `tests/test_persist.c`：AOF 部分；
- README 里描述 AOF 的那一句。

**验证：**
- `make test` 通过；
- aof 模式下用 redis-cli 写入后，`cat append.aof` 能看到 RESP 命令，重启后数据还在；
- 截掉文件最后几个字节后仍能启动，日志打印丢掉的字节数；
- 中间改坏的文件被拒绝；旧的 `KAOF` 文件被拒绝；
- `test_kv_store` 通过。

### 第 4 部分：aof-load-truncated yes|no
**做什么**（原计划第 3 节的截断配置，以及第 4 节里和它相关的部分）：
- **配置：** `aof-load-truncated` 只在 `persistence aof` 时必填，由 `check_persist` 检查。用 -1 表示没填；
- **接口：** `kvs_aof_load` 加一个参数 `load_truncated`。`yes` 时保持第 3 部分的行为；`no` 时打印偏移量，拒绝启动，文件不动；
- **启动打印：** aof 模式下加上 `aof-load-truncated yes/no`。

**文件：**
- `src/config/config.{h,c}`；
- `src/persistence/{aof.c,persist.h}`；
- `src/kvstore.c`；
- 两个 conf 文件；
- `tests/test_persist.c`：截断时 yes / no 两种情况；
- README 配置说明。

**验证：**
- `make test` 通过；
- 截断的文件：`yes` 能启动，`no` 拒绝启动，而且文件不变；
- aof 模式下缺少这一项会拒绝启动；snapshot / none 模式下不写也能启动。

### 每个部分做完都要跑
- **编译：** `make all` 没有警告，NtyCo 和 `NET_SRC=src/net/reactor.c` 两种都编译；
- **单元测试：** `make test`；
- **服务端测试：** `test_kv_store`、`test_ntyco`。服务端起在临时目录里，用不冲突的端口，不碰你正在运行的服务端；
- **汇报：** 改了哪些函数、每个函数的逻辑、测试结果，然后停下来等你。
- **不提交：** 除非你说要提交。
