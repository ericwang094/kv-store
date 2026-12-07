# Network + replication settings move into kvstore.conf

## Context
Today the listen port and the master address come from the command line
(`kvstore <port> [--config f] [--replicaof ip port]`), while everything else is in
`kvstore.conf`. The goal: one place to configure a server. The command line keeps only
`--config <file>`; the file gains the listen address, the port and the replication role.

User decisions:
- CLI: **only** `kvstore [--config <file>]`. `<port>` and `--replicaof` are removed (a master and a
  replica each use their own config file).
- Replication syntax: `role master|replica` + `master-ip` + `master-port`. No `role` line = master.
- Names use dashes like the existing ones: `host-ip`, `port`, `role`, `master-ip`, `master-port`.
- `port` is **required**: no port (or no config file) → refuse to start.

Step 1 of execution: save this plan as `.ai/config-network-replication.md`.

## Recommended layout of kvstore.conf
Keep the current flat `name value` format (no INI `[sections]`: it would mean a new parser and
two ways to scope a setting, `[hash]` vs the existing `hash.` prefix). Organise it by **comment
section headers**, ordered from "who am I" to tuning:

```
# kvstore configuration ... (how the file is read, size suffixes)

# ===== server =====
host-ip      0.0.0.0     # address to listen on; 0.0.0.0 = every interface
port         9000        # required

# ===== replication =====
role         master      # master (default) or replica
# master-ip    127.0.0.1 # replica only: the master to full-sync from and follow
# master-port  9000

# ===== persistence =====
persistence  snapshot    # snapshot | aof (existing comments kept)

# ===== memory pool =====  (existing per-engine comments + settings unchanged)
mempool-size        10m
mempool-block-size  32
```
Plus a ready-to-use example `kvstore-replica.conf` in the repo root: same file with
`port 9001`, `role replica`, `master-ip 127.0.0.1`, `master-port 9000`.

## 1. Config: `src/config/config.h`, `src/config/config.c`
- New types in `config.h` (START/END enum pattern):
  ```c
  enum { KVS_ROLE_START = 0, KVS_ROLE_MASTER = KVS_ROLE_START, KVS_ROLE_REPLICA, KVS_ROLE_END };
  #define KVS_DEFAULT_HOST_IP "0.0.0.0"
  struct kvs_server_config { char host_ip[INET_ADDRSTRLEN]; unsigned short port; };   // port 0 = not set
  struct kvs_repl_config   { int role; char master_ip[INET_ADDRSTRLEN]; unsigned short master_port; };
  struct kvs_config { struct kvs_server_config server; struct kvs_repl_config repl;
                      int persistence; struct kvs_pool_config pool[KVS_ENGINE_END]; };
  const char *kvs_role_name(int role); // "master" / "replica"
  ```
- `config.c`: replace the `persistence` special case with a small **table of server-wide
  settings**, each with its own parser (the per-engine size settings keep their existing table):
  ```c
  struct kvs_global_setting { const char *name; int (*apply)(const char *value); };
  // persistence, host-ip, port, role, master-ip, master-port
  ```
  - `host-ip`, `master-ip`: must parse with `inet_pton(AF_INET, ...)`, else `bad host-ip 'x' (want an IPv4 address)`.
  - `port`, `master-port`: integer 1..65535, else `bad port 'x' (want 1..65535)`.
  - `role`: `master` | `replica`. `persistence`: unchanged behaviour.
  - Any of these with an engine prefix (`hash.port`) → `'port' is not per-engine` (generalises
    today's persistence check).
- `set_defaults()`: `host_ip = "0.0.0.0"`, `port = 0`, `role = master`, master fields empty/0.
- `check()` (cross-setting rules, run after the file and also when there is no file):
  - `port` not set → `config: port is not set (add "port <n>" to <path>)`.
  - `role replica` without `master-ip` or `master-port` → `role replica needs master-ip and master-port`.
  - `master-ip`/`master-port` set while role is master → `master-ip/master-port are only for role replica`
    (catches a forgotten `role replica`).
  - existing per-engine block ≤ pool rule unchanged.

## 2. Network layer: `src/net/net.h`, `src/net/reactor.c`, `src/net/proactor.c`
- `net_start`, `reactor_start`, `proactor_start` gain `const char *host_ip` before `port`.
- `r_init_server` / `p_init_server`: `inet_pton(AF_INET, host_ip, &addr.sin_addr)` instead of
  `INADDR_ANY`; the bind error message prints `host_ip:port`.

## 3. `main()` in `src/kvstore.c`
- Arguments: none, or exactly `--config <file>`; anything else → `usage: kvstore [--config <file>]`.
  Default file stays `kvstore.conf` in the working directory; with `port` required, a missing
  file now fails at `check()` with the "port is not set" message.
- Startup print: `config: listen <host-ip>:<port>`, `config: role master` or
  `config: role replica of <master-ip>:<master-port>`, then the existing persistence/pool lines.
- `is_replica`, `master_host`, `master_port`, `port` all come from `g_cfg`; the rest of the
  startup logic (persistence branches, `kvs_repl_replicaof`) is unchanged.

## 4. Docs and test comments
- `kvstore.conf`: reorganised as above; new `kvstore-replica.conf` example.
- `README.md` 运行 section: `./out/kvstore` (reads `kvstore.conf`) and
  `./out/kvstore --config kvstore-replica.conf`; config paragraph lists the new settings.
- `tests/test_replication.c` header (how to start master/replica) and
  `tests/test_kvstore_write_read.c` header + "cannot connect" hint (server needs `port 9999`
  in its config) updated. No test logic changes: the test clients still take ip/port arguments.

## Files
- Modify: `src/config/config.{h,c}`, `src/net/{net.h,reactor.c,proactor.c}`, `src/kvstore.c`,
  `kvstore.conf`, `README.md`, `tests/test_replication.c` (comment), `tests/test_kvstore_write_read.c` (comment/message)
- New: `kvstore-replica.conf`, `.ai/config-network-replication.md`
- Reuse: `kvs_repl_replicaof(host, port)` (`replication.c`, already resolves the address),
  `kvs_config_load` / `apply_line` / `check` structure in `config.c`

## Verification (servers in scratchpad dirs, each with its own config file)
1. `make clean && make all` warning-free (also `NET_SRC=src/net/proactor.c` compiles); `make test` passes.
2. Startup errors, each refuses to start with its message: no config file; config without `port`;
   `port 70000`; `host-ip 1.2.3`; `role replica` without `master-port`; `master-ip` with role master;
   `hash.port 1`; old CLI `./out/kvstore 9000` → usage.
3. `host-ip 127.0.0.1` → `ss -ltn` shows the listener on 127.0.0.1:<port>; default shows 0.0.0.0.
4. Master from `kvstore.conf`-style file + replica from a `role replica` file: `test_kv_store`
   passes on the master; `test_replication` fill / syncstream / check / stream / readonly pass.
5. `test_kvstore_write_read` against a server whose config has `port 9999` passes.
