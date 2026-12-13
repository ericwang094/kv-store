# NtyCo 网络层 + io_uring 落盘 + mmap 加载

> 状态：**阶段 1、2.1、2.2、3 已完成；2.3（合并落盘）先跳过，下一步是阶段 4。** 每一步都等你说可以改再动手。

## Context
老师的要求：网络层用 [NtyCo](https://github.com/wangbojing/NtyCo)，持久化数据落盘用 io_uring，数据加载用 mmap。

现在的情况：
- **网络层：** reactor（epoll，默认）和 proactor（io_uring）二选一，用 Makefile 的 `NET_SRC` 切换。
- **AOF：** 每条写命令一次 `write + fsync`，等落盘时整个服务卡住。
- **SAVE：** 用 `fwrite` 写快照，期间整个服务卡住。
- **加载：** 用 `fread` 逐个字段读，每个 key / value 都要 malloc 一次。

已经定下的选择：
- **三个网络层都保留**，NtyCo 作为默认。
- **`reactor.c` 和 `proactor.c` 一行都不改。**
- **AOF 合并落盘（2.3，先跳过）：** 现在三个网络层都是每条写命令落盘一次。以后做的话：同一时段的多条写命令合并成一次落盘，落盘后才回复 OK。只在 NtyCo 下启用。
- **落盘时阻塞等待：** 不让协程停下来等磁盘，所以不需要 eventfd 和唤醒机制。落盘期间整个服务会停住，和现在一样，但次数少很多。
- **NtyCo 源码：** 把 `core/` 拷贝到 `deps/ntyco/`，**一行都不改**。它已知的缺陷由我们自己的代码和编译选项绕开。
- **NtyCo 许可：** 已确认可以复制进仓库。
- **AOF 落盘失败：** 现在和以前一样，回复 `ERR engine error` 后继续运行。做 2.3 时改成 NtyCo 下打印错误并退出进程。
- **SAVE 不额外占用内存：** 用固定大小的小缓冲区边遍历边写，不把整份快照放进内存。代价是 SAVE 期间服务仍然会卡住，和现在一样。
- **压测：** 如果做了 2.3，NtyCo 的 AOF 成绩可以包含合并落盘带来的提升，在结果里注明。
- **协程切换：** 用 NtyCo 默认的 `makecontext` / `swapcontext`，不写 ARM64 汇编。

不变的东西：客户端协议、snapshot 和 AOF 的文件格式、配置文件。


## 必须遵守的规则
这些规则来自 NtyCo 的源码，违反了会崩溃或者写坏数据：
1. **所有协程共用一个栈。** 协程让出时，它的栈内容被拷到堆上，栈给别的协程用。所以协程让出期间，其他协程会访问的内存必须在堆上或者是 static，不能是局部变量。（io_uring 落盘是阻塞等待，中间不让出，不受这条限制。）
2. **一个 fd 只能有一个协程在等**，否则 NtyCo 会 assert，进程退出。
3. **连接只能由它自己的协程关闭。** 其他协程要断开它，只能 `shutdown(fd)`，把它唤醒后由它自己关。
4. **"改引擎 → 追加 AOF → 发给从节点"中间不能让出**，否则不同连接的命令会交错，顺序就乱了。
5. **协程里不能用 `read()` / `write()` 读写普通文件。** NtyCo 会替换这些全局函数，`read()` 普通文件会让那个连接永远卡住。`fopen` / `fread`、io_uring、mmap 都不受影响。

## 1. 引入 NtyCo（`deps/ntyco/`）
只拷贝 `core/` 下的 `.c` 和 `.h`，**和 GitHub 上的原版完全一致**。另外写一个 README，记录来源和 commit。

已知的缺陷这样绕开：

| NtyCo 的问题 | 怎么绕开 |
|---|---|
| 替换全局的 `read` / `write` / `recv` 等函数 | 直接利用它：在协程里调用 `recv` / `send` / `accept` 就会自动切换协程。同时遵守规则 5 |
| `nty_recv` / `nty_accept` 内部又调用被替换的函数，会等两次 | 不用 `nty_` 开头的版本，直接用 `recv` / `send` / `accept` |
| `nty_poll` 只有声明，没有实现 | 不用它 |
| `nty_schedule_search_wait` 找不到协程时访问空指针 | 遵守规则 3 就不会触发 |
| `_save_stack` 被内联后可能漏存一部分栈 | 编译 NtyCo 时用 `-O0`，不会内联 |
| `nty_coroutine_sleep(ms)` 在 ms > 0 时实际不会让出 | 只用 `nty_coroutine_sleep(0)`，它能正常让出 |
| 有些函数缺少 `return` | 返回值没有人用，不影响 |

不能用 `-DNDEBUG` 编译，因为 NtyCo 的一些 assert 里有必须执行的代码。

## 2. NtyCo 网络层（新增 `src/net/ntyco.c`）
实现 `net.h` 里现有的接口（`net_start`、`net_repl_*`），接口本身不变。

- **监听：** 一个协程负责 accept，每个新连接起一个协程。
- **每个连接：** 循环执行"收数据 → 执行命令 → 等 AOF 落盘 → 发回复"。回复发完才继续读，所以天然有反压。读写缓冲用现有的 `kvs_buf`。
- **全局变量 `g_cur_fd` / `g_cur_from_master`：** 每次执行命令前设置。命令执行过程中从不让出，所以不会被别的连接改掉，`net.h` 和另外两个网络层都不用动。
- **主节点 → 从节点：**
  - SYNC 之后，原来的协程继续读，只用来发现从节点断开；另起一个协程负责发送，用 `dup(fd)`（规则 2）；
  - 用两个缓冲区：新数据写进 `out`，正在发送的是 `sending`，发完再交换。只用一个的话，发送途中追加数据可能触发 realloc，正在用的指针就失效了；
  - 从节点积压超过 `KVS_REPL_OUTBUF_MAX`（64MB）时断开它（规则 3）。
- **从节点 → 主节点：** 也是一个协程，执行主节点发来的命令，丢弃回复。

**Makefile：** `NET_SRC` 的默认值改成 `src/net/ntyco.c`，选中它时才编译和链接 `deps/ntyco`。切换 `NET_SRC` 之前要先 `make clean`，否则 make 不会重新编译（现在就有这个问题）。

## 3. io_uring 写文件（新增 `src/persistence/uring_file.{h,c}`）
- 提供两个函数：写一段数据、fsync，内部用 io_uring 提交并等待完成。如果只写了一部分，就接着写剩下的。
- **不处理被信号中断（`EINTR`）的情况**，当成落盘失败，让代码简单。
- 有自己的 ring，和 proactor 的 ring 互不影响。
- **只有阻塞等待一种方式：** 提交后一直等到完成才返回。三个网络层、启动阶段、单元测试、写快照都用同一套代码。
- **和 NtyCo 完全无关**，不知道协程的存在。

## 4. AOF 合并落盘（`src/persistence/aof.c`）
> **先跳过。** 这只是性能优化，不影响功能：2.2 完成后，AOF 已经用 io_uring 落盘，收到 OK 就代表已经落盘。阶段 3、4 不依赖它，可以在压测之前再做。下面是以后要做时的设计。

- **`kvs_aof_append`：** 把记录编码后放进内存缓冲区。
  - reactor / proactor：接着立刻落盘再返回，行为和现在一样，只是 `write` 换成了 io_uring；
  - NtyCo：直接返回，落盘留给 `kvs_aof_commit()`。由 `ntyco.c` 在启动时开启这种方式。
- **新增 `kvs_aof_commit()`：** 把缓冲区里的所有记录一次写完并 fsync，阻塞等待完成。没有新记录时什么都不做。
- **`ntyco.c` 怎么合并：** 执行完命令、发送回复之前，如果有还没落盘的记录：
  ```c
  nty_coroutine_sleep(0);   // 排到队尾，让这一轮的其他连接先执行完
  kvs_aof_commit();         // 第一个醒来的把大家的记录一起落盘，后面的发现没有新记录，直接返回
  ```
  ```
  一轮：A 执行 → B 执行 → C 执行 → 一起落盘一次 → 回复 A、B、C
  ```
  落盘期间到达的命令留在内核的 socket 缓冲区里，下一轮一起执行、一起落盘。
- **为什么不让协程停下来等磁盘：** 停下来是为了让其他连接继续执行，但它们执行完也要等落盘才能回复，所以好处不大，却要多写 eventfd、唤醒协程、两种等待方式。预计速度差不多，没有实测过。
- **代价：** 落盘期间整个服务停住，包括接受新连接和给从节点发数据。提速来自合并落盘，不是来自 io_uring 的异步能力。
- **内存：** 缓冲区只存还没落盘的记录，落盘后清空，变大了就释放（`kvs_buf_shrink`）。
- **读命令也会等：** 如果这一轮有还没落盘的写，GET 的回复也要等它落盘，这样客户端不会读到宕机后可能丢失的数据。
- **落盘失败（NtyCo 下）：** 打印错误并退出进程，和 Redis 的 `appendfsync always` 一样。这时内存已经改了，磁盘没写成，继续服务会让两边不一致。

## 5. 快照落盘（`src/persistence/snapshot.c`、`src/replication/replication.c`）
- **写快照（SAVE 和 SYNC 共用 `kvs_snapshot_save`）：** 流程和现在一样，只把 `fwrite` / `fsync` 换成 io_uring：
  1. 遍历引擎，把数据编码进一个固定大小的缓冲区（64KB，static），写满就用 io_uring 写进 tmp 文件，然后重复使用这个缓冲区；
  2. 比缓冲区大的 value 直接从引擎的内存写，不拷贝；
  3. 最后回填 count → fsync → rename → fsync 目录。
- **不额外占用内存：** 除了这个缓冲区，内存占用不随数据量增长。
- **中间不让出，所以 SAVE 期间服务会卡住，和现在一样。** 遍历途中如果让别的连接改了引擎，快照就不是同一时刻的数据，遍历用的指针也可能失效。不想卡住就得有一份数据副本，也就是多占内存，已经决定不这样做。
- **这里用 io_uring 不会更快：** 每次都要等写完再继续，主要是满足"落盘用 io_uring"的要求。
- **主节点处理 SYNC：** 流程不变，仍然先写 `repl.kvs`，再读进发送缓冲区。
- **从节点接收快照：** 仍然先存成 `repl.kvs` 再加载，写文件改用 io_uring。

## 6. mmap 加载（`src/persistence/{persist_util.c,snapshot.c,aof.c}`）
- 以只读方式映射整个文件，key / value 直接从映射区传给引擎（引擎会自己拷贝），不再逐个 malloc。
- **边界检查必须自己做：** 读任何字段之前先检查剩余字节够不够。`fread` 读过头会返回错误，mmap 读过头会直接崩溃。
- **空文件不能 mmap**，单独处理，结果和现在一样。
- 出错时的行为都不变：AOF 最后一条记录不完整就截掉；CRC 不对就拒绝启动。

## 阶段
每个阶段完成后都能编译，也都能单独测试。每个阶段开始前先等你同意。

| 阶段 | 内容 | 对应章节 |
|---|---|---|
| 1 | 引入 NtyCo，写新网络层 | 1、2 |
| 2 | io_uring 写文件，AOF 用 io_uring 落盘（合并落盘先跳过） | 3、4 |
| 3 | 快照用 io_uring 落盘 | 5 |
| 4 | mmap 加载 | 6 |
| 5 | 压测，更新 README | — |

阶段 2 分三步，每步做完停下来：

| 步骤 | 内容 | 改哪些文件 | 状态 |
|---|---|---|---|
| 2.1 | 写 `uring_file`：写一段数据、fsync | 新增 `uring_file.{h,c}`，改 `Makefile` | 已完成 |
| 2.2 | AOF 的 `write + fsync` 换成 2.1 的函数，仍然每条命令落盘一次 | `aof.c` | 已完成 |
| 2.3 | NtyCo 下合并落盘，加落盘测试 | `aof.c`、`persist.h`、`ntyco.c`、`tests/` | **先跳过** |

阶段 3 分两步：

| 步骤 | 内容 | 改哪些文件 | 状态 |
|---|---|---|---|
| 3.1 | SAVE 和 SYNC 写快照用 io_uring，`fsync_dir` 也一起换 | `snapshot.c`、`persist_util.c` | 已完成 |
| 3.2 | 从节点接收快照时，写文件用 io_uring | `replication.c` | 已完成 |

阶段 4 分三步：

| 步骤 | 内容 | 改哪些文件 | 状态 |
|---|---|---|---|
| 4.1 | 写 mmap 的公共函数：打开映射、带边界检查地取数据、关闭 | `persist_util.c`、`persist.h` | 未开始 |
| 4.2 | 加载快照（`dump.kvs`、从节点的 `repl.kvs`）改用 4.1 的函数 | `snapshot.c` | 未开始 |
| 4.3 | 加载 AOF（`append.aof`）改用 4.1 的函数 | `aof.c` | 未开始 |

## 涉及文件
| 文件 | 阶段 | 为什么要改 |
|---|---|---|
| `deps/ntyco/*`（新增） | 1 | NtyCo 原版源码，不改 |
| `src/net/ntyco.c`（新增） | 1、2 | 新网络层；阶段 2 接入 AOF 落盘 |
| `src/persistence/uring_file.{h,c}`（新增） | 2 | io_uring 写文件 |
| `Makefile` | 1、2 | 编译 NtyCo；所有版本都要链接 liburing |
| `src/persistence/aof.c` | 2、4 | 合并落盘；mmap 加载 |
| `src/persistence/persist.h` | 2、4 | 声明新增的函数 |
| `src/persistence/snapshot.c` | 3、4 | io_uring 落盘；mmap 加载 |
| `src/persistence/persist_util.c` | 4 | mmap 和边界检查的公共函数 |
| `src/replication/replication.c` | 3 | 从节点接收快照用 io_uring 写 |
| `tests/`、`README.md` | 2、5 | 新增落盘测试；更新说明 |

**不改：** `src/net/reactor.c`、`src/net/proactor.c`、`src/net/net.h`、`src/kvstore.c`、`src/protocol/*`、`src/kv_engine/*`、`src/config/*`。

`liburing-dev` 会从可选变成必需依赖，因为持久化也要用它。

## 验证
数据文件放在本地 ext4 上。项目目录是 CIFS 网络共享，在上面测落盘没有意义。
0. **NtyCo（阶段 1 最先做）：** 用原版跑 500 个读协程 + 500 个写协程的测试，检查切换后栈上的数据完整（之前只用打过补丁的版本跑过）；用 `diff` 确认 `deps/ntyco/` 的源码和 GitHub 原版一致。
1. **每个阶段：** `make all` 没有警告，三个 `NET_SRC` 都能编译，`make test` 通过。
2. **协议：** 三个网络层都通过 `test_kv_store` 和 `test_resp`。
3. **复制（NtyCo、reactor）：** `test_replication` 的 fill / sync / check / stream / readonly / syncstream 都通过；从节点突然断开、或者一直不读数据时，主节点不受影响。
4. **落盘：** 多个连接同时写，中途 `kill -9`，重启后所有回复过 OK 的 key 都在。再用 `strace` 确认回复是在 fsync 完成之后才发出的。
5. **共享栈：** 多个连接同时写内容不同的大 value，逐字节比较。
6. **SAVE 的内存：** 写入几百 MB 数据后执行 SAVE，进程的内存峰值（`VmHWM`）基本不变。aof 模式下一边并发写一边执行 SYNC，AOF 和复制都正确。
7. **性能：** 1 / 50 / 200 个连接，对比三个网络层，snapshot 和 aof 两种模式都测。snapshot 模式只比较网络层；aof 模式下，如果做了 2.3，NtyCo 的成绩包含合并落盘，结果里要注明。

**预期：** 不做 2.3 的话，AOF 写的速度和以前差不多；做了 2.3，并发写应该会明显变快。纯网络吞吐 NtyCo 可能比 reactor 慢，因为每次等待要多做两次 `epoll_ctl`，再加上协程切换。

**机器设置：** 这台机器的 `net.ipv4.tcp_wmem` 最大只有 2KB（Linux 默认 4MB），大 value 传得很慢。阶段 5 压测前最好改回默认值。

## 已确认的决定（2026-12-13）
1. **AOF 落盘失败时退出进程：** 可以。
2. **SAVE 先序列化到内存：** 不要，不能多占内存。改成固定缓冲区边遍历边写（第 5 节）。
3. **压测时 NtyCo 的 AOF 成绩包含合并落盘：** 可以。
4. **NtyCo 源码复制进仓库：** 可以。
5. **NtyCo 源码一行不改：** 是。绕不开的缺陷就接受。
6. **落盘时让协程停下来等：** 不要，用阻塞等待，代码更简单（第 4 节）。如果老师要求落盘时不能卡住服务，再加。
7. **等待落盘时被信号中断（`EINTR`）：** 先不处理。
8. **2.3 合并落盘：** 先跳过。第 1、3 条等做 2.3 时才生效。
