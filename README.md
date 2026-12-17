# kv-store

一个用 C 写的内存 KV 存储服务器，使用 Redis 的 RESP 协议

## 编译

### submodule

```bash
git clone --recurse-submodules git@gitlab.0voice.com:yongqiwang/kv-store.git
git submodule update --init
```


### 依赖

| 依赖 | 用途 | 是否必需 |
|---|---|---|
| `gcc`、`make` | 编译 | 必需 |
| `liburing-dev` | io_uring 版网络层（`NET_SRC=src/net/proactor.c`） | 只有用 io_uring 时需要；默认的 epoll 版不需要 |
| `libhiredis-dev` | RESP 测试 `out/test_resp`（Redis 官方 C 客户端） | 只有跑这个测试时需要 |
| `redis-tools` | `redis-cli`，手动操作和压测 | 可选 |

Ubuntu / Debian 上安装：

```bash
sudo apt install build-essential liburing-dev libhiredis-dev redis-tools
```

```bash
make all                          # 网络层默认用 epoll (src/net/reactor.c)
make all NET_SRC=src/net/proactor.c   # 或者用 io_uring，需要 liburing
make test                         # 单元测试：内存池、哈希表、数组、持久化
```

服务器产物是 `out/kvstore`，四种存储引擎都编译在里面。

## 运行

```bash
./out/kvstore [--config <file>]                  # 不带参数时读取当前目录下的 kvstore.conf

./out/kvstore                                   # 主节点：kvstore.conf，端口 9000
mkdir -p replica-data                           # 从节点的 dir，只需要建一次
./out/kvstore --config kvstore-replica.conf     # 从节点：端口 9001，跟随 127.0.0.1:9000
```

所有设置都在配置文件里，命令行只能用 `--config` 指定文件。程序里没有内置默认值，除了 `role`（以及只给从节点用的 `master-ip` / `master-port`），每一项都必须写在配置文件里。配置文件按用途分成几组：
- **server**：`host-ip` 是监听地址（`0.0.0.0` 表示所有网卡）；`port` 是监听端口。
- **role**: 取 `master` 或 `replica`，不写时为 `master`。从节点还必须填 `master-ip` 和 `master-port`，主节点不能填这两项。
- **persistence**：`persistence` 选择持久化方式：`snapshot`、`aof` 或 `none`（不做任何持久化，每次启动都是空库，`dir` 里已有的文件不读也不删）。持久化文件的位置和名字和 Redis 用同样的配置项：
  - `dir`：持久化文件所在的目录，相对路径从启动服务器的目录算起。服务器启动时会切换到这个目录，目录不存在就拒绝启动，不会自动创建。主从全量同步用的临时文件 `repl.kvs` 也放在这里。
  - `dbfilename`：snapshot 的文件名，例如 `dump.kvs`。
  - `appendfilename`：AOF 的文件名，例如 `append.aof`。
  - `snapshot-checksum`：`yes` 或 `no`，对应 Redis 的 `rdbchecksum`，所有模式下都必填（主节点给从节点做全量同步时，不管哪种模式都会写快照）。`yes`：快照末尾写入整个文件的 CRC，加载时校验，不一致就拒绝启动；如果文件里的 CRC 是 0（用 `no` 保存的），只打印警告、不校验。`no`：CRC 写成 0，加载时不校验，保存更快，但发现不了文件损坏。
  - `aof-load-truncated`：`yes` 或 `no`，和 Redis 的同名配置一样，只在 `persistence aof` 时必填。AOF 的最后一条命令不完整（追加到一半时崩溃）时：`yes`：丢掉这条命令（把文件截断到最后一条完整命令的末尾），加载其余的命令后正常启动；`no`：拒绝启动，文件保持原样，由你检查后手动处理。其他任何损坏，不管哪个值都拒绝启动。
  - `snapshot` 和 `aof` 模式下两个文件名都必须填写（不管用哪一种，方便切换），`none` 模式下可以不填；`dir` 在所有模式下都必填。文件名不能带 `/`。同一台机器上的主从节点要用不同的 `dir`，`kvstore-replica.conf` 用的是 `./replica-data`，第一次启动前要先 `mkdir replica-data`。
- **memory pool**：每个引擎有自己的内存池，四个池都使用同样的总大小 `mempool-size` 和块大小 `mempool-block-size`。
- **limits**：`max-key-size` / `max-value-size` 是客户端能写入的最大 key / value（字节，支持 k / m / g）。只检查客户端的新写入；从文件加载的数据、从节点收到的主节点写命令都不检查。

命令前缀决定使用哪个存储引擎，每个引擎的 key 互相独立。命令名不区分大小写：

| 引擎 | 命令 |
|---|---|
| 数组 | `ASET` `AGET` `ADEL` `AMOD` `AEXIST` |
| 哈希表 | `HSET` `HGET` `HDEL` `HMOD` `HEXIST` |
| 红黑树 | `RBSET` `RBGET` `RBDEL` `RBMOD` `RBEXIST` |
| 跳表 | `SSET` `SGET` `SDEL` `SMOD` `SEXIST` |

`SAVE`（保存快照）作用于全部引擎，只在 `persistence snapshot` 模式下可用（aof / none 下会被拒绝）。

## 客户端链接


```
# redis-cli
redis-cli -h 192.168.131.128 -p 9000

192.168.131.128:9000> HSET name eric
192.168.131.128:9000> HGET name
"eric"

# special chars
192.168.131.128:9000> HSET "line\r\nbreak" "a b\r\nc\x00d\xff"
192.168.131.128:9000> HGET "line\r\nbreak"
"a b\r\nc\x00d\xff"

# bigfile 

redis-cli -p 9000 -x HSET bigfile < tests/fixtures/big_file.md
redis-cli -p 9000 HGET bigfile > out.md

diff tests/fixtures/big_file.md out.md
```


## 实现的功能

- **存储引擎**：数组、红黑树、哈希表、跳表四种实现，同时运行在一个服务里，通过统一的 ops 表分发，用命令前缀（`A` / `H` / `RB` / `S`）选择。
- **内存池**：定长内存池，每个引擎一个独立的池，key、value 和引擎节点都从所属引擎的池里分配，超过块大小的分配回退到 `malloc`。
- **持久化**：三种互相独立的方式，在配置文件里用 `persistence` 三选一。`snapshot`：`SAVE` 把全部数据写成快照 `dbfilename`，启动时加载它；`aof`：每条写命令追加并 fsync 到 `appendfilename`，启动时重放它，此模式下没有 `SAVE`。AOF 和 Redis 一样是纯 RESP 文本：每条写命令按发给从节点的 RESP 数组原样写入，没有文件头和校验和，可以直接 `cat` 查看；重放时按命令表执行，最后一条不完整的命令（写到一半时崩溃）按 `aof-load-truncated` 截掉或拒绝启动，旧的二进制格式（`KAOF` 开头）不再支持。两种文件都放在 `dir` 里，都记录每条数据所属的引擎。快照（格式第 3 版）按引擎分段：每个引擎写一次引擎号，后面是它的全部记录和一个段结束标记，文件以 EOF 标记和覆盖整个文件的 CRC32 结尾；旧版本的快照文件不再支持，启动时会拒绝加载；`none`：不读也不写任何文件，适合压测或纯缓存。
- **多指令**：一次发送多条命令（pipeline），服务器逐条执行并按顺序返回结果。
- **主从同步**：从节点启动后先全量同步主节点快照，之后实时接收主节点的写命令；从节点只读。从节点不管 `persistence` 是哪种模式，都不加载也不保存 `dbfilename` / `appendfilename`，每次启动的数据都来自主节点。
- **RESP 协议 / 特殊字符 / 大 key 大 value**：请求按 RESP 解析（兼容 inline），key 和 value 在引擎、持久化文件和主从同步里都按"指针 + 长度"处理，可以包含任意字节。每个连接的读写缓冲按需增长，空闲时释放，大小上限由 `max-key-size` / `max-value-size` 决定。

## 性能（QPS）


| 引擎 | SET qps | GET qps | 合计 qps |
|---|---|---|---|
| 数组 | 9,416 | 10,845 | 10,080 |
| 哈希表 | 30,900 | 33,212 | 32,014 |
| 红黑树 | 30,678 | 35,830 | 33,054 |
| 跳表 | 31,382 | 33,996 | 32,637 |
| **kvstore 整体** | **19,702** | **22,266** | **20,906** |


## Integration Test

### 性能测试

性能部分的数据是由性能测试得来的。 我们通过向程序输入5万条数据/每个测试引擎，总计20万数据

```
make all
./out/test_kvstore_write_read_perf.c
```

### RESP 测试

用 hiredis 测试特殊字符（空格、`\r\n`、`\0`、中文、空 value）、大 value（最大约 1MB）、各种回复类型和 pipeline，再用普通 socket 测试逐字节发送、inline 和 RESP 混合、格式错误后断开连接。需要先安装 hiredis，服务器监听 9000 端口：

```
sudo apt install libhiredis-dev
make out/test_resp
./out/test_resp
```

### 备份测试

通过备份测试，我们确保kvstore 能够正确的将数据保存在本地的文件中。重启kvstore后，也能正确的读取本地的文件

测试流程:
- 全量持久化
    - 更改 `kvstore.conf` 将 `persistenec` 设置成snapshot
    - 开启 kvstore
    - 写入5万条混有所有存储引擎的数据
    - 发送save 命令
    - 关闭 kvstore
    - 重启 kvstore
    - 测试用例读取健值对确保数据正确
    ```
    # 开启kvstore
    ./out/kvstore 

    # 写入特殊前缀 `a` 数据 五万条
    ./out/test_kvstore_write50k a

    # 发送 save 命令
    # <ctl>+c 关闭kvstore
    # 重启
    ./out/kvstore

    # 读取数据确保正确
    ./out/kvstore_read_50k a
    ```

- 增量持久化
    - 更改 `kvstore.conf` 将 `persistenec` 设置成aof
    - 开启 kvstore
    - 写入5万条混有所有存储引擎的数据
    - 关闭 kvstore
    - 重启 kvstore
    - 测试用例读取健值对确保数据正确
    ```
    # 开启kvstore
    ./out/kvstore 

    # 写入特殊前缀 `a` 数据 五万条
    ./out/test_kvstore_write50k a

    # <ctl>+c 关闭kvstore
    # 重启
    ./out/kvstore

    # 读取数据确保正确
    ./out/kvstore_read_50k a
    ```

### 主从测试

测试流程

- 开启kvstore
- 写入5万条混有所有存储引擎的数据
- 在另一台主机, 从主机上启动slave
- 在主 主机上写入新5万条数据
- 在从主机 上读取数据, 验证数据一致

