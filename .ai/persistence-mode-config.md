# 持久化文件的目录和文件名可配置

## Context
现在持久化文件的名字写死在代码里：
- `dump.kvs`：`src/persistence/persist.h` 的 `KVS_SNAPSHOT_PATH`；
- `append.aof`：同一文件的 `KVS_AOF_PATH`；
- `repl.kvs`：`src/replication/repl.h` 的 `KVS_REPL_SNAPSHOT_PATH`，主从全量同步用的临时快照。

它们都是相对路径，文件会落在"启动服务器时所在的目录"。在哪里启动就读写哪里的文件，主从在同一台机器上只能靠在不同目录启动来分开。

目标：照 Redis 的做法，把目录和文件名放进配置文件。

| Redis | kvstore | 作用 |
|---|---|---|
| `dir` | `dir` | 持久化文件所在的目录 |
| `dbfilename` | `dbfilename` | snapshot 的文件名 |
| `appendfilename` | `appendfilename` | AOF 的文件名 |

已经定下的选择：
- **三项都必填**，和其他设置一样没有内置默认值；不管 `persistence` 选哪种，两个文件名都要写。
- **新建结构体** `struct kvs_persist_config`，`persistence` 也移进去。
- **`dir` 不存在或进不去就拒绝启动**，不自动创建（和 Redis 一样）。

执行的第一步：把这份计划保存到 `.ai/persistence-mode-config.md`。

## 1. 配置（`src/config/config.{h,c}`）
- **`config.h`：**
  ```c
  struct kvs_persist_config {
      int  mode;                       // KVS_PERSIST_xxx（原来的 g_cfg.persistence）
      char dir[PATH_MAX];              // 持久化文件所在的目录
      char dbfilename[NAME_MAX + 1];   // snapshot 文件名，不能带 '/'
      char appendfilename[NAME_MAX + 1]; // AOF 文件名，不能带 '/'
  };
  ```
  `struct kvs_config` 里的 `int persistence` 换成 `struct kvs_persist_config persist`。
- **`config.c`：**
  - `apply_persistence` 改写 `g_cfg.persist.mode`；
  - 新增 `apply_dir`、`apply_dbfilename`、`apply_appendfilename`，照 `apply_host_ip` 的写法用 `snprintf` 拷贝；
  - 文件名为空、带 `/`、是 `.` 或 `..`、太长，都报 `config: <file>:<line>: ...` 并失败；`dir` 太长同样报错；
  - `settings[]` 加三行，`required = 1`；
  - 头部的文档注释补上这三项。
- **配置文件只负责读值，不检查目录是否存在**：`chdir` 放在 `main` 里做（见第 2 节），这样 config 模块仍然不碰文件系统。

## 2. 启动时切换目录（`src/kvstore.c`）
- `kvs_config_load` 成功后、加载任何数据之前，执行 `chdir(g_cfg.persist.dir)`。失败就打印 `refuse to start: cannot use dir '<dir>': <strerror>` 并退出，和"文件损坏拒绝启动"的做法一致。
- `chdir` 之后所有持久化文件都用"只有文件名"的相对路径打开，所以：
  - `kvs_snapshot_save(path)`、`kvs_snapshot_load(path)`、`kvs_aof_load(path)`、`kvs_aof_open(path)` **都不用改**，本来就接收路径参数；
  - `snapshot.c` 里的 `<文件名>.tmp` 也落在 `dir` 里，和正式文件在同一个文件系统上，`rename` 仍然是原子的；
  - `repl.kvs` 不需要配置，也自动落在 `dir` 里。
- `dir` 是相对路径时，相对的是启动时的当前目录（和 Redis 一样）。`--config` 的文件在 `chdir` 之前就读完了，不受影响。
- 把 `KVS_SNAPSHOT_PATH`、`KVS_AOF_PATH` 的 4 处调用（SAVE、从节点同步后保存、启动加载 snapshot、重放和打开 AOF）换成 `g_cfg.persist.dbfilename` / `g_cfg.persist.appendfilename`，然后从 `persist.h` 删掉这两个宏。
- `g_cfg.persistence` 的其他用法（`kvstore.c` 的 SAVE 判断、启动打印等）改成 `g_cfg.persist.mode`。
- 启动打印改成：`config: persistence snapshot, dir /abs/path, dbfilename dump.kvs, appendfilename append.aof`。`dir` 用 `chdir` 后的 `getcwd` 打印绝对路径，方便确认实际用的是哪个目录。

## 3. 配置文件和注释
- **`kvstore.conf`**，在 persistence 一节加：
  ```
  # directory of the persistence files (dbfilename, appendfilename, and repl.kvs of a full sync).
  # Relative to the directory the server starts in. It must exist: the server refuses to start otherwise.
  dir                 ./
  # snapshot file name, inside dir (no '/')
  dbfilename          dump.kvs
  # AOF file name, inside dir (no '/')
  appendfilename      append.aof
  ```
  主节点用 `./`，行为和现在完全一样。
- **`kvstore-replica.conf`**：`dir ./replica-data`，并注释说明这个目录要先建好；和主节点在同一台机器上时，`dir` 必须和主节点不同，否则会读写同一个文件。
- 注释里写死 `dump.kvs` / `append.aof` / `repl.kvs` 的地方改成配置项的名字：`kvstore.c` 的 main 上方注释、`config.h` 的 `KVS_PERSIST_xxx` 和 `kvs_limit_config` 注释、`repl.h`。
- `.gitignore` 加上 `replica-data/`。

## 4. 测试
- **`tests/test_persist.c`** 自己传路径，不受影响，照常跑。
- **配置检查**（在 scratchpad 里起服务端，每个用例一份配置）：
  - `dir` 指向不存在的目录 → 拒绝启动，打印目录名；
  - `dbfilename` 写成 `a/b.kvs`、`..`、空值 → 配置报错，拒绝启动；
  - 缺少三项中的任何一项 → `missing '<name>'`。
- **功能检查**：
  - snapshot：`dir` 设成一个新目录、`dbfilename` 换个名字，写数据、`SAVE`、重启，数据还在；文件出现在 `dir` 里，启动目录里没有；
  - aof：同样换目录和 `appendfilename`，写数据后重启，数据还在；
  - 主从：主从用不同的 `dir`，跑 `test_replication` 的 fill / check / sync / syncstream，`repl.kvs` 分别出现在各自的 `dir` 里。
- 现有测试：`make test`、`test_kv_store`、`test_ntyco` 照常通过。

## 5. 文档
- README 的配置说明里，persistence 一组加上 `dir` / `dbfilename` / `appendfilename`，说明 Redis 用的是同样的名字；"实现的功能"里持久化那一条把写死的文件名改成配置项。

## 涉及文件
- **修改：** `src/config/config.{h,c}`、`src/kvstore.c`、`src/persistence/persist.h`（删两个宏）、`src/replication/repl.h`（注释）、`kvstore.conf`、`kvstore-replica.conf`、`.gitignore`、`README.md`。
- **新增：** `.ai/persistence-mode-config.md`（这份计划）。
- **不改：** `snapshot.c`、`aof.c`、`replication.c` 的逻辑，以及 `KVS_REPL_SNAPSHOT_PATH`（`chdir` 后自然落在 `dir` 里）。

## 验证
服务端都起在 scratchpad 里，用自己的端口，不碰你正在运行的服务端。
1. `make all` 没有警告（默认 NtyCo，另外 `NET_SRC=src/net/reactor.c` 也编译一次），`make test` 通过。
2. 第 4 节的配置检查和功能检查全部按预期。
3. 用仓库自带的 `kvstore.conf`（`dir ./`）启动，行为和改动前一样：`dump.kvs` 仍在启动目录里。
