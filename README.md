# kv-store

一个用 C 写的内存 KV 存储服务器，通过 TCP 文本协议提供 SET / GET / DEL / MOD / EXIST 等命令，四种存储引擎同时可用，并支持内存池、持久化和主从同步。

## 编译

```bash
make all                          # 网络层默认用 epoll (src/net/reactor.c)
make all NET_SRC=src/net/proactor.c   # 或者用 io_uring，需要 liburing
make test                         # 单元测试：内存池、哈希表、数组、持久化
```

服务器产物是 `out/kvstore`，四种存储引擎都编译在里面。

## 运行

```bash
./out/kvstore <port> [--config <file>] [--replicaof <master_host> <master_port>]

./out/kvstore 9000                                  # 主节点
./out/kvstore 9001 --replicaof 127.0.0.1 9000       # 从节点
```

启动时读取当前目录下的 `kvstore.conf`（可用 `--config` 指定其他文件）。每个引擎有自己的内存池，可配置池的总大小 `mempool-size` 和块大小 `mempool-block-size`：不带前缀的设置作用于所有引擎，`hash.mempool-size 64m` 这样带引擎名的设置只覆盖该引擎。

客户端用任意 TCP 工具连接即可，每行一条命令。命令前缀决定使用哪个存储引擎，每个引擎的 key 互相独立：

| 引擎 | 命令 |
|---|---|
| 数组 | `ASET` `AGET` `ADEL` `AMOD` `AEXIST` |
| 哈希表 | `HSET` `HGET` `HDEL` `HMOD` `HEXIST` |
| 红黑树 | `RBSET` `RBGET` `RBDEL` `RBMOD` `RBEXIST` |
| 跳表 | `SSET` `SGET` `SDEL` `SMOD` `SEXIST` |

`SAVE`（保存快照）作用于全部引擎。

```
$ nc 127.0.0.1 9000
HSET name eric
OK
RBSET name king
OK
HGET name
eric
RBGET name
king
```

## 实现的功能

- **存储引擎**：数组、红黑树、哈希表、跳表四种实现，同时运行在一个服务里，通过统一的 ops 表分发，用命令前缀（`A` / `H` / `RB` / `S`）选择。
- **内存池**：定长内存池，每个引擎一个独立的池，key、value 和引擎节点都从所属引擎的池里分配，超过块大小的分配回退到 `malloc`。
- **持久化**：全量持久化（`SAVE` 生成快照 `dump.kvs`）和增量持久化（每条写命令追加到 `append.aof`），启动时先加载快照再重放 AOF。两个文件都记录每条数据所属的引擎。
- **多指令**：一次发送多条命令（pipeline），服务器逐条执行并按顺序返回结果。
- **主从同步**：从节点启动后先全量同步主节点快照，之后实时接收主节点的写命令；从节点只读。
- **大 key / 大 value**（WIP）：在 [`blob-value`](http://gitlab.0voice.com/yongqiwang/kv-store/-/tree/blob-value) 分支上开发中。
