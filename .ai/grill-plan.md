# kv-store 答辩拷问题库

用于和老师 catchup 前复习。按模块排列，每题后面是参考答案要点；🐞 标记的是代码里真实存在的 bug 或缺陷，老师最可能拿来挑刺。

### 0. 整体架构
- Q0.1 一条 `SET k v\r\n` 从网卡到回复，完整经过哪些函数？
  要点：`reactor.c` `on_readable` → `process_conn` → `kvs_protocol`（按行切分）→ `kvs_split_token` → `kvs_filter_protocol` → `kvs_engine_set` → `kvs_repl_propagate` → `kvs_aof_append`(fsync) → 回复写入 `wbuffer` → `conn_flush`。
- Q0.2 为什么整个服务是单线程的？单线程带来了哪些简化（不需要锁、SYNC 时的快照天然是一个时间点）？瓶颈又在哪里（每次写都 fsync、SAVE 阻塞）？
- Q0.3 存储引擎是怎么"可插拔"的？
  要点：`kvstore.h` 里的 `kvs_engine_*` 接口，每个 `engine_xxx.c` 各实现一份；Makefile 中 `out/kvstore_%` 是模式规则，每个引擎链接一个 `.c`，所以是**编译期**选择而不是运行时。追问：为什么不用函数指针表在运行时选择？

### 1. 存储引擎
**数组 `kvs_array.c`**
- Q1.1 SET / GET / DEL 的复杂度？`total` 这个字段到底表示什么，是 key 的数量还是"最高水位"？
- 🐞 Q1.2 `kvs_array_set` 把新 key 填进空洞时也执行了 `total++`，而 `del` 只有删最后一个元素时才执行 `total--`。反复 SET/DEL 之后会怎样？（`total` 会虚高，导致还有空位时就误报"满了"。）
- 🐞 Q1.3 对一个空数组执行 `DEL`，返回值是什么？（循环一次都不执行，`return i` = 0，于是被当成成功：客户端收到 OK，这条 DEL 还会写进 AOF 并传播给 replica。）
- 🐞 Q1.4 `kvs_array_mod` 先 free 旧 value 再 malloc 新 value，如果 malloc 失败会怎样？（悬空指针，并且返回 2 会被当成 NO EXIST。）对比 hash / skiplist 的写法：先分配新的，成功后再释放旧的。`kvs_array_set` 中 value 分配失败时，key 的内存也泄漏了。
- Q1.5 数组容量为什么是 `block_count / 2`（`engine_array.c`）？

**哈希表 `kvs_hash.c`**
- Q1.6 用的什么哈希函数？djb2 的原理是 `h*33+c`。为什么要转成 `unsigned char`（UTF-8 字节大于 0x7F 时在 x86 上 char 会是负数）？
- Q1.7 冲突怎么解决？（链地址法，新节点头插。）为什么头插？
- Q1.8 桶数固定为 1024 且**没有 rehash**。现在 dump.kvs 里有 1 万个 key，负载因子是多少？查找复杂度退化成什么？如果要做扩容，怎么做（参考 Redis 的渐进式 rehash）？
- Q1.9 `kvs_hash_del` 中的 `hashnode_t **pp` 二级指针技巧：为什么它能把"删头节点"和"删中间节点"统一成一种写法？
- Q1.10 hash 的遍历是无序的，这会影响快照吗？（不影响，快照不要求顺序。）

**红黑树 `kvs_rb_tree.c`**
- Q1.11 说出红黑树的 5 条性质。为什么能保证高度不超过 2·log(n+1)？
- Q1.12 `nil` 哨兵节点有什么作用？为什么它不从内存池分配？
- Q1.13 插入修复的 3 种情况（叔叔是红色 / 叔叔是黑色且是三角形 / 叔叔是黑色且是直线）分别怎么处理？左旋的代码一步步讲。
- Q1.14 删除：为什么只有 `y_original_color == BLACK` 时才需要 fixup？删除修复的 4 种情况分别是什么？`_transplant` 会写 `nil->parent`，为什么这样没问题？
- Q1.15 `_destroy_subtree` 是递归实现，会不会栈溢出？

**跳表 `kvs_skip_table.c`**
- Q1.16 `_random_level` 的概率分布？期望层数和期望复杂度？为什么 MAX_LEVEL 取 16（大约能支撑 2^16 个元素）？
- Q1.17 `_find` 里的 `update[]` 数组记录的是什么？插入时如果新层数比当前层数高，怎么处理？
- Q1.18 节点用了柔性数组 `forward[]`，只按自己的层数分配。为什么这对内存池很重要？（一个 16 层的节点大约 152 字节，超过 128 字节的块大小，会退回到 malloc。）
- Q1.19 跳表和红黑树怎么取舍？（实现简单、范围查询友好、并发友好；Redis 的 zset 为什么用跳表？）

**横向比较**
- Q1.20 四种引擎的 GET / SET / DEL 复杂度、是否有序、内存开销分别是什么？如果只能选一个上线，选哪个，为什么？

### 2. 内存池 `mem_pool.c`
- Q2.1 定长内存池的原理：空闲链表**嵌在空闲块本身里**（`*(char **)ptr`）。为什么块大小至少要 8 字节？
- Q2.2 `memp_create` 循环里的 `block_count - 1` 为什么要减 1？
- Q2.3 alloc 和 free 的复杂度？free 用的是 LIFO 头插，好处是什么（cache 更热）？
- Q2.4 `memp_free` 只检查指针在不在池的地址范围内。它防不了哪些错误？（重复释放、没有对齐到块边界的指针。）重复释放之后会发生什么？（空闲链表成环，之后两次分配拿到同一块内存。）
- Q2.5 `kvs_malloc` 的回退策略：超过块大小直接 malloc，池用完也 malloc；`kvs_free` 根据返回值 -2 判断要不要 `free`。这样设计的风险是什么？
- Q2.6 **内部碎片**：块大小是 128，key 是 "a"（2 字节）、hash 节点 24 字节，各占一个 128 字节的块，浪费率是多少？怎么改进？（多级 size class，类似 slab / jemalloc / tcmalloc。）
- Q2.7 为什么说内存池比 malloc 快？malloc 本身慢在哪里（锁、元数据、查找合适的块）？你测过性能吗？
- Q2.8 内存池是线程安全的吗？如果改成多线程要怎么改？
- Q2.9 `mempool_size` 和 `block_size` 改成从配置文件读取：如果 block_size 配成 9 会怎样？（会导致指针没有对齐，config 现在没检查这一点。）

### 3. 持久化
**快照 `snapshot.c`（全量，类似 RDB）**
- Q3.1 文件格式是什么？为什么用二进制加长度前缀，而不是文本？
- Q3.2 原子写的流程：写 tmp → fflush → fsync → rename → fsync 目录。每一步分别防的是什么？为什么 rename 之后还要 fsync 目录？
- Q3.3 fflush 和 fsync 有什么区别（用户态缓冲 → 内核页缓存 → 磁盘）？
- 🐞 Q3.4 header 里的 count 先写 0，之后用 fseek 回填。CRC 覆盖了 count 吗？（没有，count 不在 CRC 范围内；不过如果 count 被改坏，后续解析或 CRC 校验大概率会失败，trailing-bytes 检查也能兜住一部分。）
- Q3.5 `SAVE` 是同步执行的，数据量大时整个服务会卡住多久？Redis 的 BGSAVE 是怎么用 fork + COW 解决的？内存池在 fork 之后还能直接遍历吗？
- Q3.6 为什么文件格式只支持小端（`#error`）？如果要跨平台，该怎么改？

**AOF `aof.c`（增量）**
- Q3.7 记录格式：`[op][klen][key][vlen][value][crc]`。为什么每条记录都带自己的 CRC？
- Q3.8 刷盘策略选的是 always（每次写都 fsync）。和 everysec、no 比较，各自的可靠性和性能如何？always 的 QPS 大概能有多少？
- Q3.9 加载时怎么区分 TORN 和 CORRUPT？为什么 TORN 只截断最后一条，而 CORRUPT 直接拒绝启动？
- Q3.10 快照 + AOF 混合方案：SAVE 之后 `ftruncate` AOF。**在"快照已经 rename、AOF 还没截断"时崩溃**，重启后会把整个 AOF 重放到新快照上，为什么结果仍然正确？
  要点：AOF 里只记录执行成功的操作；SET 只会在 key 不存在时成功，所以一个 key 的第二次 SET 前面一定有一条 DEL。按 key 看，最后一条操作决定最终状态；重放时，SET 遇到 key 已存在会被跳过，也不会出错。
- Q3.11 为什么 `kvs_aof_reset` 截断之后不需要 lseek？（因为文件是用 `O_APPEND` 打开的。）
- Q3.12 写命令的顺序是：先改引擎 → 传播给 replica → 写 AOF → 回复客户端。
  🐞 如果 AOF 写失败：引擎已经改了，replica 也收到了，但客户端收到的是 ERROR，会出现什么不一致？为什么不先写日志（WAL）再改引擎？
- Q3.13 重放 AOF 时为什么直接调用 `kvs_engine_*`，而不是走 `kvs_protocol`？（一是避免重放的操作又被写回 AOF；二是 strtok 会改写输入。）
- Q3.14 AOF 只能靠 SAVE 来"压缩"，没有 rewrite。如果一直不 SAVE 会怎样？

### 4. 多指令（Pipeline）
- Q4.1 什么是"半行"？举出一个 TCP 把一条命令拆到两次 recv 的例子；如果不处理半行，`SET k 123` 会被存成什么？
- Q4.2 `kvs_protocol` 怎么切行？为什么用 `memchr` 而不是嵌套 strtok？
- Q4.3 `*consumed` 的含义是什么？剩下的字节是怎么用 `memmove` 移到缓冲区开头的？
- Q4.4 回复缓冲区只剩不到 `KVS_RESP_RESERVE`（64）字节时会怎样？为什么不直接回 ERROR？剩下的命令什么时候执行？
- Q4.5 GET 的回复太长放不下时回 ERROR，为什么说这是"安全"的？如果 SET 的回复放不下呢？
- Q4.6 单行超过 4096 字节会怎样？（回 ERROR 并关闭连接。）
- Q4.7 背压：一个连接还有回复没发完时，**不再读它**（只监听 EPOLLOUT）。为什么？如果客户端只发不收会怎样？
- Q4.8 pipeline 和事务（MULTI/EXEC）有什么区别？pipeline 有原子性吗？

### 5. 网络层 Reactor / Proactor
- Q5.1 epoll 的 LT 和 ET 有什么区别？这里用的是哪种？为什么 `on_accept` 要循环 accept 直到 EAGAIN？
- Q5.2 `conn_list` 直接用 fd 作为下标。fd ≥ 1024 时会怎样？
- Q5.3 `send` 为什么要加 `MSG_NOSIGNAL`？（防止对端关闭时收到 SIGPIPE 导致进程退出。）
- Q5.4 reactor 和 proactor（io_uring）的本质区别：一个是"就绪通知"，一个是"完成通知"。为什么增量复制只在 reactor 下支持？（io_uring 有 send 正在执行时，realloc 输出缓冲区会让内核读到已释放的内存。）
- Q5.5 `repl_flush_dirty`：为什么要等一整批事件处理完，再统一发给 replica？
- Q5.6 主循环里，同一个 fd 先处理 IN 再处理 OUT，为什么每次都要检查 `conn->fd == fd`？

### 6. 主从同步
- Q6.1 全量同步的流程：replica 发 SYNC → master 做快照，写到 `repl.kvs` → 把 `FULLSYNC <len>\r\n` 和快照字节放进这个连接的输出缓冲 → replica 阻塞接收，写入 `repl.kvs`，加载 → 保存成本地的 dump.kvs，清空 AOF。
- Q6.2 怎么保证"快照之后的写操作"既不丢、也不重复？（单线程：快照和放进缓冲之间没有别的写；之后传播的命令追加在同一个缓冲后面，顺序天然正确。）
- Q6.3 replica 端的 `read_line` 为什么要逐字节 recv？（为了不把 header 后面的快照字节多读出来。）
- Q6.4 增量传播用的是文本命令，而不是 AOF 二进制记录，为什么？代价是什么？（value 不能含空格；行长受 4096 限制。）
- Q6.5 replica 怎么做到只读？`g_cur_from_master` 这个全局变量是在哪里设置的？为什么 replica 不允许别的节点向它 SYNC（不支持级联）？
- Q6.6 replica 跟不上时会怎样？（`KVS_REPL_OUTBUF_MAX` = 64MB，超过就断开这个 replica。）断开后 replica 会自动重连吗？（不会，没有实现重连，也没有实现 PSYNC。）
- Q6.7 这是异步复制：master 回复 OK 之后宕机，replica 可能没收到这次写。怎么改成半同步（类似 Redis 的 WAIT）？
- Q6.8 replica 启动时不加载本地文件、总是全量同步，那它本地的 AOF 还有什么意义？
- Q6.9 master 做 SYNC 时同步写快照会阻塞服务，数据量很大时怎么办？（diskless 复制、fork。）

### 7. 配置 & 大 value
- Q7.1 配置文件是怎么解析的（`sscanf " %63s %63s %1s"`）？那个 `extra` 字段是干什么的？
- Q7.2 为什么 `--config` 指定的文件必须存在，而默认的 kvstore.conf 可以没有？
- Q7.3 （blob-value 分支）大 value 要改哪几处？（读缓冲改成动态大小、`$<n>` 长度前缀协议、回复缓冲、内存池超过块大小走 malloc、快照有 1MB 的上限。）为什么 replica 的大小限制必须不小于 master 的？

---

## 关键文件
- `src/kvstore.c`：协议、pipeline、启动流程
- `src/kvs_{array,hash,rb_tree,skip_table}.c`、`src/kv_engine/*`
- `src/mem_pool/mem_pool.c`、`src/config/config.c`
- `src/persistence/{snapshot,aof,persist_util}.c`
- `src/reactor.c`、`src/proactor.c`、`src/replication/replication.c`
- 设计文档：`docs/plans/persistence.md`、`.ai/batch-command-pipeline.md`、`.ai/replication*.md`

