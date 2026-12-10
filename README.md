# kv-store

一个用 C 写的内存 KV 存储服务器，使用 Redis 的 RESP 协议（同时兼容一行一条的文本命令）提供 SET / GET / DEL / MOD / EXIST 等命令。四种存储引擎同时可用，key 和 value 可以包含任意字节（空格、`\r\n`、`\0`），也可以很大。还支持内存池、持久化和主从同步，可以直接用 `redis-cli`、`hiredis`、`redis-benchmark` 操作。

## 编译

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
./out/kvstore --config kvstore-replica.conf     # 从节点：端口 9001，跟随 127.0.0.1:9000
```

所有设置都在配置文件里，命令行只能用 `--config` 指定文件。程序里没有内置默认值，除了 `role`（以及只给从节点用的 `master-ip` / `master-port`），每一项都必须写在配置文件里。配置文件按用途分成几组：
- **server**：`host-ip` 是监听地址（`0.0.0.0` 表示所有网卡）；`port` 是监听端口。
- **replication**：`role` 取 `master` 或 `replica`，不写时为 `master`。从节点还必须填 `master-ip` 和 `master-port`，主节点不能填这两项。
- **persistence**：`persistence` 选择持久化方式：`snapshot` 或 `aof`。
- **memory pool**：每个引擎有自己的内存池，四个池都使用同样的总大小 `mempool-size` 和块大小 `mempool-block-size`。
- **limits**：`max-key-size` / `max-value-size` 是客户端能写入的最大 key / value（字节，支持 k / m / g）。只检查客户端的新写入；从文件加载的数据、从节点收到的主节点写命令都不检查。

命令前缀决定使用哪个存储引擎，每个引擎的 key 互相独立。命令名不区分大小写：

| 引擎 | 命令 |
|---|---|
| 数组 | `ASET` `AGET` `ADEL` `AMOD` `AEXIST` |
| 哈希表 | `HSET` `HGET` `HDEL` `HMOD` `HEXIST` |
| 红黑树 | `RBSET` `RBGET` `RBDEL` `RBMOD` `RBEXIST` |
| 跳表 | `SSET` `SGET` `SDEL` `SMOD` `SEXIST` |

`SAVE`（保存快照）作用于全部引擎，只在 `persistence snapshot` 模式下可用。

### 协议：RESP

请求有两种格式，按每条命令的第一个字节区分：
- **RESP**（第一个字节是 `*`）：Redis 客户端用的格式。每个参数都带长度，所以可以包含任意字节，例如 `HSET name "hello world"` 发出去是 `*3\r\n$4\r\nHSET\r\n$4\r\nname\r\n$11\r\nhello world\r\n`。
- **inline**（其他情况）：一行一条命令，参数用空格分开，方便用 `nc` 手动调试。参数里不能有空格和换行。

不管请求用哪种格式，回复都是 RESP：

| 情况 | 回复 |
|---|---|
| SET / MOD / DEL / SAVE 成功 | `+OK` |
| GET 找到 / 不存在 | `$<长度>\r\n<value>` / `$-1`（nil） |
| EXIST | `:1` / `:0` |
| SET 时 key 已存在 | `-ERR key exists` |
| MOD / DEL 时 key 不存在 | `-ERR no such key` |
| key / value 超过上限 | `-ERR key too large` / `-ERR value too large` |
| 在从节点上写 | `-READONLY You can't write against a read only replica.` |
| 不认识的命令、参数个数不对 | `-ERR unknown command ...` / `-ERR wrong number of arguments ...` |
| 请求格式错误 | `-ERR Protocol error: ...`，然后服务器关闭连接 |

单个参数超过 `max-key-size` 和 `max-value-size` 中较大的那个，也算格式错误（和 Redis 的 `proto-max-bulk-len` 一样）。

```
$ redis-cli -p 9000
127.0.0.1:9000> HSET name "hello world"
OK
127.0.0.1:9000> HGET name
"hello world"
127.0.0.1:9000> HEXIST nokey
(integer) 0
127.0.0.1:9000> HGET nokey
(nil)

$ nc 127.0.0.1 9000
RBSET name king
+OK
RBGET name
$4
king
```

`redis-benchmark` 只能用自定义命令测试（它的 `-t set,get` 发送的是不带前缀的 `SET` / `GET`），例如 `redis-benchmark -p 9000 -n 100000 -r 100000 HGET key:__rand_int__`。用 `HSET` 等写命令压测时，随机 key 重复会得到 `-ERR key exists`，这些请求会被算作错误。

## 实现的功能

- **存储引擎**：数组、红黑树、哈希表、跳表四种实现，同时运行在一个服务里，通过统一的 ops 表分发，用命令前缀（`A` / `H` / `RB` / `S`）选择。
- **内存池**：定长内存池，每个引擎一个独立的池，key、value 和引擎节点都从所属引擎的池里分配，超过块大小的分配回退到 `malloc`。
- **持久化**：两种互相独立的方式，在配置文件里用 `persistence` 二选一。`snapshot`：`SAVE` 把全部数据写成快照 `dump.kvs`，启动时加载它；`aof`：每条写命令追加并 fsync 到 `append.aof`，启动时重放它，此模式下没有 `SAVE`。两种文件都记录每条数据所属的引擎。
- **多指令**：一次发送多条命令（pipeline），服务器逐条执行并按顺序返回结果。
- **主从同步**：从节点启动后先全量同步主节点快照，之后实时接收主节点的写命令；从节点只读。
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

- 增量j持久化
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

