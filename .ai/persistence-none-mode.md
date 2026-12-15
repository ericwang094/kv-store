# 持久化模式 none：不做任何持久化

## Context
`persistence` 现在只能是 `snapshot` 或 `aof`。有些场景不需要数据在重启后保留，比如压测或者纯缓存，所以加第三种模式 `none`：不读也不写任何持久化文件，每次启动都是空库。

Redis 没有单独的 none 选项，它用 `save ""` 加 `appendonly no` 关掉持久化，但启动时**仍然会加载**已有的 `dump.rdb`。我们的 `none` 更彻底：什么都不读。

已经定下的选择：
- **`none` 启动时不加载** `dir` 里已有的 `dump.kvs` / `append.aof`，也不删除它们。
- **`none` 下 `dbfilename` / `appendfilename` 可以不填**；填了也允许，只是用不上。
- **`dir` 仍然必填**：`none` 下它仍然有用，主节点做全量同步时的临时文件 `repl.kvs` 放在这里，进不去照样拒绝启动。

## 1. 配置（`src/config/config.{h,c}`）
- **`config.h`：**
  - `enum` 里在 `KVS_PERSIST_AOF` 后面加 `KVS_PERSIST_NONE`（这个值不写进文件，加在末尾改动最少），注释写 `nothing is saved or loaded; every start is empty`；
  - `kvs_persist_name` 的注释改成 `"snapshot" / "aof" / "none"`；
  - 头部注释的示例：`persistence` 那一行写上三种取值；`dbfilename` / `appendfilename` 两行从 `required` 改成 `required unless persistence is none`；
  - `struct kvs_persist_config` 两个文件名字段的注释补上"none 下可以为空"。
- **`config.c`：**
  - `persist_names[]` 加 `[KVS_PERSIST_NONE] = "none"`，报错信息改成 `want snapshot, aof or none`；
  - `settings[]` 里 `dbfilename`、`appendfilename` 的 `required` 改成 `0`，行尾注释写明由 `check_persist` 检查；
  - 新增 `check_persist(path)`，照 `check_repl` 的写法：模式不是 `none` 时，两个文件名有一个为空，就报 `config: <file>: persistence <mode> needs dbfilename and appendfilename` 并失败。用"字段为空"判断有没有填：解析器读不出空值，所以填过的一定不为空。
  - 在 `check()` 里调用 `check_persist`。

## 2. 启动（`src/kvstore.c` 的 `main`）
- 现在的结构是 `if replica … else if snapshot … else（aof）`。把主节点的加载部分改成按模式的 `switch`，三种模式各一个分支，没有 `default`。以后再加模式，编译器会提示漏掉的分支（`-Wall` 带 `-Wswitch`），不会悄悄落进 aof 的分支：

  | 模式 | 主节点启动 | 从节点全量同步之后 |
  |---|---|---|
  | snapshot | 加载 `dbfilename` | 存一份 `dbfilename`（现在的条件不变） |
  | aof | 重放并打开 `appendfilename` | 什么都不做 |
  | none | 什么都不读，打印 `persistence none: start with an empty store` | 什么都不做 |

- `none` 下 AOF 从不打开，`kvs_aof_append` 本来就会在"没打开"时直接返回，所以 SET / MOD / DEL 三处**不用改**，只把 `kvstore.c` 里"kvs_aof_append writes only in aof mode"那段注释补上 none。
- 启动打印：`none` 下文件名可能为空，打印成 `config: persistence none, dir /abs/path`，不打印两个文件名；另外两种模式不变。
- `main` 上方讲持久化的注释补一行 none。

## 3. SAVE
- `none` 下拒绝，回复 `-ERR SAVE is not available in none mode`。
- 用 `kvs_persist_name(g_cfg.persist.mode)` 拼出模式名，aof 和 none 共用一句，aof 的回复内容和现在一样。

## 4. 主从复制：不用改
- 主节点是 `none` 时，`SYNC` 照样把快照写到 `dir/repl.kvs` 再发出去。这只是传输用的临时文件，不算持久化，Redis 关掉持久化后做全量同步时也会生成 RDB。
- 主从的模式可以不同，比如主节点 `none`、从节点 `snapshot`。

## 5. 配置文件和文档
- `kvstore.conf`、`kvstore-replica.conf`：
  - persistence 的注释加一行 `none  nothing is saved or loaded: every start is empty (dir is still used for repl.kvs)`；
  - `dbfilename` / `appendfilename` 的注释写明 `required unless persistence is none`；
  - 两个文件的值不变，仍然是 `snapshot`。
- README：
  - 配置说明里的 persistence 加上 `none`，并说明 none 下两个文件名可以不填；
  - `SAVE` 那一句改成"只在 `persistence snapshot` 模式下可用"后面补"（aof / none 下会被拒绝）"；
  - "实现的功能"的持久化那一条改成三种方式。

## 6. 测试（在 scratchpad 里起服务端，不碰你正在运行的服务端）
- **配置检查：**
  - `persistence none` 且不写 `dbfilename` / `appendfilename` → 正常启动；
  - `persistence snapshot` 或 `aof` 缺少任一文件名 → `needs dbfilename and appendfilename`，拒绝启动；
  - `persistence none` 但 `dir` 不存在 → 仍然拒绝启动；
  - `persistence bogus` → `want snapshot, aof or none`。
- **功能：**
  - `none`：写入数据，`SAVE` 回 `-ERR SAVE is not available in none mode`；重启后数据没了；`dir` 里没有生成 `dump.kvs` / `append.aof`；
  - `dir` 里预先放一个有数据的 `dump.kvs`，用 `none` 启动：库是空的，文件原封不动（字节相同）；
  - aof 模式下 `SAVE` 仍然回 `-ERR SAVE is not available in aof mode`。
- **主从：** 主节点 `none`、从节点 `snapshot`，跑 `test_replication` 的 fill / check / stream / sync / syncstream；从节点的 `dir` 里有 `dump.kvs`，主节点的 `dir` 里只有 `repl.kvs`。
- **回归：** snapshot 和 aof 的重启测试再跑一遍；`make all` 没有警告（NtyCo 和 `NET_SRC=src/net/reactor.c` 都编译），`make test`、`test_kv_store`、`test_ntyco` 通过。

## 涉及文件
- **修改：** `src/config/config.{h,c}`、`src/kvstore.c`、`kvstore.conf`、`kvstore-replica.conf`、`README.md`。
- **不改：** `snapshot.c`、`aof.c`、`replication.c`、`persist.h`。
