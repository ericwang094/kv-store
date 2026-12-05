# 四个存储引擎合并到一个服务，用命令前缀区分

## Context
现在 array / hash / rbtree / skiplist 四个引擎是**编译期**选择的：Makefile 用 `out/kvstore_%` 模式规则为每个引擎各编译一个二进制，每个 `src/kv_engine/engine_xxx.c` 各自实现一份同名的 `kvs_engine_*` 接口，客户端统一使用 `SET/GET/DEL/MOD/EXIST`。

目标：只编译**一个**二进制 `out/kvstore`，四个引擎**同时存在**，客户端通过命令前缀来选择引擎：

| 引擎 | 前缀 | 命令 |
|---|---|---|
| array | `A` | `ASET AGET ADEL AMOD AEXIST` |
| hash | `H` | `HSET HGET HDEL HMOD HEXIST` |
| rbtree | `RB` | `RBSET RBGET RBDEL RBMOD RBEXIST` |
| skiplist | `S` | `SSET SGET SDEL SMOD SEXIST` |

`SAVE`、`SYNC` 保持不变，作用于全部引擎。

已确认的决定：
- **删除**不带前缀的 `SET/GET/DEL/MOD/EXIST`，发送这些命令一律回复 `ERROR`。
- 持久化仍然只用**一个** `dump.kvs` 和**一个** `append.aof`，每条记录加 1 字节的引擎 id，文件格式升级到 **version 2**。
- **不兼容** version 1 的旧文件：遇到旧文件就拒绝启动。现有的 `"unsupported version"` 检查本来就会这样处理，不需要另外写代码。
- 四个引擎的 key 空间**互相独立**：`HSET k 1` 和 `RBSET k 2` 可以同时存在，互不影响。

执行第一步：把这份 plan 保存为 `.ai/multi-engine-commands.md`。

---

## 1. 引擎层：把编译期选择改成运行时的 ops 表

**新建 `src/kv_engine/engine.c`**，替换 `engine_array.c`、`engine_hash.c`、`engine_rb_tree.c`、`engine_skiptable.c`，这 4 个文件删除。
- 4 个 static 实例：`kvs_array_t`、`kvs_hash_t`、`kvs_rbtree_t`、`kvs_skiplist_t`。
- 每个引擎写一组很薄的 static 包装函数，内容就是现在 `engine_xxx.c` 里的函数体，比如 `static int hash_set(char *k, char *v) { return kvs_hash_set(&g_hash, k, v); }`。不直接对函数指针做强制类型转换，因为那样调用属于未定义行为。
- 一张 ops 表：
  ```c
  struct kvs_engine_ops {
      const char *name;   // "array" / "hash" / "rbtree" / "skiplist"
      int   (*set)(char *k, char *v);
      char *(*get)(char *k);
      int   (*del)(char *k);
      int   (*mod)(char *k, char *v);
      int   (*exist)(char *k);
      int   (*traversal)(kvs_traversal_cb cb, void *ctx);
  };
  static const struct kvs_engine_ops engines[KVS_ENGINE_COUNT];
  ```
- array 的容量沿用现在的 `block_count / 2`（`engine_array.c`）。hash 沿用 1024 个桶。

**修改 `src/kvstore.h` 中的引擎接口**，所有函数第一个参数都改成引擎 id：
```c
enum { KVS_ENGINE_ARRAY = 0, KVS_ENGINE_HASH, KVS_ENGINE_RBTREE, KVS_ENGINE_SKIPLIST, KVS_ENGINE_COUNT };

int   kvs_engine_init(mempool_t *m);   // 初始化全部 4 个；任何一个失败就销毁已经建好的，返回 -1
void  kvs_engine_destroy(void);        // 销毁全部 4 个
int   kvs_engine_set(int eng, char *key, char *value);
char *kvs_engine_get(int eng, char *key);
int   kvs_engine_del(int eng, char *key);
int   kvs_engine_mod(int eng, char *key, char *value);
int   kvs_engine_exist(int eng, char *key);
int   kvs_engine_traversal(int eng, kvs_traversal_cb cb, void *ctx);
const char *kvs_engine_name(int eng);
```
- `eng` 越界时：返回 -1，`get` 返回 NULL。
- 四个引擎共用同一个内存池 `g_pool`（`kvstore.c`）。

## 2. 协议层：`src/kvstore.c`

- 用一张**命令表**代替现在的 `command[]` 数组、`KVS_CMD_*` 枚举和 `command_argc[]`：
  ```c
  enum { KVS_OP_SET, KVS_OP_GET, KVS_OP_DEL, KVS_OP_MOD, KVS_OP_EXIST, KVS_OP_SAVE, KVS_OP_SYNC };
  struct kvs_command { const char *name; int op; int engine; int argc; };
  // 22 行：{"ASET", KVS_OP_SET, KVS_ENGINE_ARRAY, 3}, ... {"SAVE", KVS_OP_SAVE, -1, 1}, {"SYNC", KVS_OP_SYNC, -1, 1}
  ```
  表是显式写出来的，不做前缀解析，这样容易 grep，也避免 `S` 前缀和 `SAVE`、`SYNC` 混淆。
- `kvs_filter_protocol`：先查表得到 `op` 和 `engine`，再按 `op` 进入 switch。每个分支里的逻辑都和现在一样，只是调用 `kvs_engine_*` 时多传一个 `engine`。
- replica 只读检查改成按 `op` 判断：SET、MOD、DEL、SAVE 都拒绝，不管是哪个引擎。
- `kvs_protocol` 里判断 SYNC 的地方（`is_sync`）改成和 `"SYNC"` 比较。
- 回复格式不变：`OK` / `EXIST` / `NO EXIST` / `ERROR` / value。
- `init_kvengine` 打印 `Init KV engines: array hash rbtree skiplist`。

## 3. 持久化：两种文件格式都升级到 version 2

**AOF**（`src/persistence/aof.c`、`persist.h`）
- 记录格式：`[op u8][engine u8][klen u32][key][vlen u32][value][crc u32]`，CRC 覆盖从 op 到 value 的全部内容。
- `KVS_AOF_VERSION` 改为 2；接口改为 `kvs_aof_append(uint8_t engine, uint8_t op, const char *key, const char *value)`。
- `aof_record_t` 增加 `engine` 字段；`aof_read_record` 读完 op 之后再读 engine，并把它算进 CRC。engine ≥ `KVS_ENGINE_COUNT` 时视为 `AOF_READ_CORRUPT`，读到一半就结束时视为 TORN。
- `aof_apply` 调用 `kvs_engine_*` 时传入 `rec->engine`。
- 遇到 version 1 的旧 AOF：已有的 `"unsupported version"` 检查会直接拒绝启动。

**快照**（`src/persistence/snapshot.c`）
- 格式：`[magic "KVS1"][version u8 = 2][count u32]`，之后每条记录是 `[engine u8][klen][key][vlen][value]`，最后是 `[crc u32]`。CRC 也覆盖 engine 字节。
- 保存时，`snapshot_ctx_t` 增加一个 `engine` 字段；`kvs_snapshot_save` 依次遍历 4 个引擎，每遍历一个之前先设置好 `ctx.engine`，`snapshot_write_cb` 先写 engine 字节再写 key 和 value。`count` 是全部引擎的记录总数。整个过程仍然只写一个 tmp 文件、只 rename 一次，所以 **4 个引擎的快照是原子的，而且是同一时刻的**。
- 加载时，每条记录先读 engine 字节，越界就报 `"bad engine"`；然后调用 `kvs_engine_set(engine, key, value)`。
- `KVS_SNAPSHOT_VERSION` 改为 2。遇到 version 1 的旧快照，已有的 `"Unsupported version"` 检查会拒绝启动。

## 4. 主从同步：`src/replication/replication.c`

- 全量同步：直接复用新的快照格式，不需要改动。
- 增量传播：`kvs_repl_propagate(cmd, key, value)` 的 `cmd` 传入**实际执行的命令名**，比如 `"HSET"`、`"RBDEL"`，也就是命令表里的 `name`。replica 收到后照常交给 `kvs_protocol` 执行，所以 replica 也会按引擎写入。
- 要求 master 和 replica 运行同一个版本（快照都是 version 2）。

## 5. 构建：`Makefile`

- 删除 4 条 `out/kvstore_<engine>` 规则和 `out/kvstore_%` 模式规则，改成一个目标：
  ```make
  ENGINE_SRC = src/kv_engine/engine.c src/kvs_array.c src/kvs_hash.c src/kvs_rb_tree.c src/kvs_skip_table.c
  out/kvstore: $(SERVER_SRC) $(ENGINE_SRC) $(SERVER_HDR)
  ```
- `all` 改为 `out/kvstore out/test_kv_store out/test_replication`。
- `out/test_persist` 的依赖里，把 `engine_hash.c + kvs_hash.c` 换成 `$(ENGINE_SRC)`。

## 6. 测试

- `tests/test_persist.c`：
  - 所有 `kvs_engine_*` 调用都加上引擎参数，现有用例统一使用 `KVS_ENGINE_HASH`。
  - 文件布局常量要跟着改：第一条记录多了 1 字节 engine，`OFF_FIRST_KLEN` 从 9 变成 10，`OFF_FIRST_KEY` 从 13 变成 14，`TWO_KEYS_SIZE` 从 42 变成 44。
  - 新增用例：同一个 key 在 4 个引擎里存不同的 value，经过 SAVE、重启、加载后都能正确读回来；AOF 里混着不同引擎的记录时，重放结果正确；version 1 的文件被拒绝；engine 字节越界时加载失败。
- `tests/test_kv_store.c`：
  - 把基础用例抽成函数 `run_basic(connfd, prefix)`，用 `"A"`、`"H"`、`"RB"`、`"S"` 各跑一遍，代替原来分别启动 4 个二进制的做法。
  - pipeline 和半行的用例改用 `H` 前缀。
  - 新增用例：旧命令 `SET a 1` 回复 `ERROR`；同一个 key 在不同引擎中互相独立（`HSET k 1`、`RBSET k 2`，然后 `HGET k` 得到 1、`RBGET k` 得到 2）；在一个 pipeline 里混合使用多个引擎的命令。
- `tests/test_replication.c`：`SET`、`GET`、`MOD`、`DEL` 改成 `HSET`、`HGET`、`HMOD`、`HDEL`；文件头注释里的 `kvstore_hash` 改为 `kvstore`。再加一个 stream 用例，把写命令分散到 4 个引擎，验证 replica 上的数据一致。
- `tests/test_hash.c` 和 `tests/test_mem_pool.c` 直接测试底层结构，**不需要改动**。

## 7. 文档

- `README.md`：编译产物改成一个 `out/kvstore`；运行示例改用 `./out/kvstore 9000`，客户端示例改用 `HSET name eric`；加一张"引擎和命令前缀"的对照表；在功能列表的"存储引擎"一项里说明：四个引擎同时可用，通过命令前缀选择。

## 8. 修复 array 引擎的 bug：`src/kvs_array.c`、`src/kvstore.h`

返回值统一按其他引擎的约定：`< 0` 出错，`0` 成功，`> 0` 表示"已存在"（SET）或"不存在"（DEL/MOD）。

| bug | 现在的行为 | 修复 |
|---|---|---|
| `total` 只增不减 | 新 key 填进空洞时也执行 `total++`，`del` 只在删最后一个时才 `total--`，结果 `total` 虚高，表里还有空位就报"满了" | `kvs_array_t` 增加 `count` 字段（实际 key 数），`total` 只表示高水位。`set`：先在 `[0, total)` 里找空洞，找不到且 `total < size` 才用 `table[total]` 并 `total++`，两者都不行就返回 -1（满）；成功后 `count++`。`del`：`count--`，然后从尾部往回收缩 `total`，跳过末尾的所有空槽 |
| 对空表 DEL 返回成功 | `total == 0` 时循环不执行，`return i` 等于 0，被当成成功：回复 OK，还会写 AOF、传播给 replica | 找不到 key 时统一 `return 1` |
| MOD 先释放旧值 | 先 free 旧 value，再分配新的；分配失败时留下悬空指针，而且返回 2 会被当成"不存在" | 先分配新 value，失败返回 -2，旧值保持不变；成功后再 free 旧值。找不到 key 时返回 1，不再返回 `kvs_array_size` 或下标 |
| SET 分配失败时泄漏 | key 已经分配好，value 分配失败时直接返回，key 泄漏 | value 分配失败时先释放 key，再返回 -2 |
| destroy 不完整 | 只 free 了 `table`，没释放每个 key/value（超过块大小、用 malloc 分配的会泄漏）；也没把 `table` 置为 NULL，导致之后再 `create` 会因为 `inst->table != NULL` 失败（test_persist 的 `restart()` 就是先 destroy 再 init） | 逐个释放 key/value，然后 `free(table)`，把 `table`、`total`、`count`、`pool` 都清零 |
| traversal 拒绝 NULL ctx | `ctx == NULL` 时返回 -1，和其他引擎的行为不一致 | 去掉对 `ctx` 的检查 |

另外：
- 新增 `kvs_array_count()`，和其他引擎保持一致。
- `kvs_array_exists` 改名为 `kvs_array_exist`，和其他三个引擎统一命名。

**新增单元测试 `tests/test_array.c`**，参照 `tests/test_hash.c` 的写法，开 ASan，并加进 `make test`：
- 反复 SET/DEL 远超容量的次数（比如容量 8，循环 1000 次），之后 SET 仍然成功，`count` 正确；
- 填满后再 SET 返回 -1；删掉中间一个后，再 SET 能填进这个空洞；
- 删除最后几个 key 后，`total` 正确收缩；
- 对空表 DEL 返回 1，对空表 MOD 返回 1，对不存在的 key DEL/MOD 返回 1；
- MOD 之后 GET 得到新值；
- destroy 之后再 create 能成功；value 超过块大小（走 malloc）时 ASan 不报泄漏；
- traversal 传 NULL ctx 也能正常工作，并且只访问非空槽位。

## 不在本次范围内
- 不做运行时开关单个引擎，也不做 `--engine` 参数。

## 关键文件
- 新建：`src/kv_engine/engine.c`
- 删除：`src/kv_engine/engine_{array,hash,rb_tree,skiptable}.c`
- 新建：`tests/test_array.c`
- 修改：`src/kvs_array.c`、`src/kvstore.h`、`src/kvstore.c`、`src/persistence/{persist.h,aof.c,snapshot.c}`、`src/replication/replication.c`、`Makefile`、`tests/{test_persist,test_kv_store,test_replication}.c`、`README.md`
- 直接复用、不改动的代码：`kvs_array_* / kvs_hash_* / kvs_rbtree_* / kvs_skiplist_*`、`kvs_protocol` 的切行逻辑、`net_repl_broadcast`、`crc32_update`、`read_exact`

## 验证
1. `make clean && make all` 编译出 `out/kvstore`，没有警告；用 `make all NET_SRC=src/proactor.c` 也能编译通过（如果本机装了 liburing）。
2. `make test`：test_mem_pool、test_hash、test_array、test_persist 全部通过，并且都开着 ASan。
3. 在 scratchpad 目录里启动 `out/kvstore <port>`，避免碰到仓库里的旧文件，然后运行 `out/test_kv_store 127.0.0.1 <port>`，全部通过。
4. 用 nc 手动测试：`HSET k 1`、`RBSET k 2`、`HGET k` 得到 1、`RBGET k` 得到 2、`SET k 1` 得到 ERROR；对空的 array 执行 `ADEL x` 得到 `NO EXIST`，并且 AOF 里没有多出这条记录。
5. 持久化：往 4 个引擎各写一些数据，执行 SAVE，再写一些，然后 `kill -9`；重启后 4 个引擎的数据都还在。把旧的 version 1 `dump.kvs` 放进运行目录，服务应该打印 `Unsupported version` 并拒绝启动。
6. 主从同步：在两个不同的目录里分别启动 master 和 replica，用 test_replication 的 fill、check、stream 跑一遍；另外手动往 4 个引擎写数据，在 replica 上读到的结果一致；在 replica 上执行 `HSET` 会得到 `ERROR READONLY`。
7. 提醒用户：仓库根目录下的 `dump.kvs` 和 `append.aof` 是 version 1 格式（它们没有被 git 跟踪）。新版本在仓库目录下启动会被拒绝，需要用户自己删掉或者挪走。我不会主动删除这两个文件。
