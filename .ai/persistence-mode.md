# Persistence mode: snapshot OR aof, chosen in kvstore.conf

## Context
Today persistence is hybrid: every write is appended to `append.aof`, `SAVE` writes `dump.kvs`
and then truncates the AOF, and startup loads the snapshot and then replays the AOF on top.
The goal is two fully independent modes, selected by a config line:

```
persistence snapshot   # or: aof
```

| | snapshot | aof |
|---|---|---|
| Write commands (SET/MOD/DEL) | memory only, nothing logged | appended + fsync to `append.aof` (same as now) |
| `SAVE` | writes `dump.kvs` → `OK` | rejected → `ERROR` |
| Startup (master) | load `dump.kvs` only | replay `append.aof` only |
| The other mode's file | never read, never written | never read, never written |
| Crash loses | everything since the last SAVE | nothing (fsync per write) |

User decisions:
- Default when the line is missing (or there is no config file): **snapshot**.
- A leftover file from the other mode is **ignored silently**.
- In aof mode a **replica does not persist** anything (it re-syncs from the master on restart anyway).

Step 1 of execution: save this plan as `.ai/persistence-mode.md`.

## 1. Config: `src/config/config.h`, `src/config/config.c`
- New enum, START/END pattern:
  ```c
  enum { KVS_PERSIST_START = 0, KVS_PERSIST_SNAPSHOT = KVS_PERSIST_START, KVS_PERSIST_AOF, KVS_PERSIST_END };
  #define KVS_DEFAULT_PERSISTENCE KVS_PERSIST_SNAPSHOT
  struct kvs_config { int persistence; struct kvs_pool_config pool[KVS_ENGINE_END]; };
  const char *kvs_persist_name(int mode); // "snapshot" / "aof", for messages and startup print
  ```
- `config.c`: `persistence` is a global (non-engine, non-size) setting, handled in `apply_line`
  **before** the `<engine>.` prefix / size parsing:
  - plain `persistence <value>`: value must be `snapshot` or `aof`, else
    `config: <path>:<n>: bad persistence 'x' (want snapshot or aof)`.
  - `hash.persistence ...` → `config: ...: persistence is not per-engine`.
  - `set_defaults()` sets `g_cfg.persistence = KVS_DEFAULT_PERSISTENCE`, so the no-file path gets it too.
- `kvstore.conf`: add a commented `persistence snapshot` line explaining both modes.

## 2. Protocol: `src/kvstore.c`
- `KVS_OP_SAVE`: if `g_cfg.persistence != KVS_PERSIST_SNAPSHOT` → reply `ERROR`. Otherwise
  `kvs_snapshot_save(KVS_SNAPSHOT_PATH)` → `OK`/`ERROR`; **drop** the `kvs_aof_reset()` call
  (no AOF exists in snapshot mode).
- SET/MOD/DEL keep calling `kvs_aof_append` unchanged: it is already a no-op when the AOF is not
  open (`aof.c`: `g_aof_fd < 0` → return 0). In snapshot mode the AOF is simply never opened.
- Replica read-only check unchanged (SAVE on a replica is still `ERROR READONLY`).

## 3. Startup / shutdown: `main()` in `src/kvstore.c`
- Print `config: persistence <mode>` next to the pool lines.
- Master:
  - snapshot: `kvs_snapshot_load(KVS_SNAPSHOT_PATH)` (same error handling as now); no AOF load/open.
  - aof: `kvs_aof_load(KVS_AOF_PATH)` then `kvs_aof_open(KVS_AOF_PATH)`; no snapshot load.
- Replica: still skips local files; **never opens the AOF** in either mode (so streamed writes
  from the master are not logged). After `kvs_repl_replicaof` succeeds:
  - snapshot: `kvs_snapshot_save(KVS_SNAPSHOT_PATH)` (what replication.c does today);
  - aof: nothing.
- `kvs_shutdown` unchanged (`kvs_aof_close` is a no-op when not open).

## 4. Replication: `src/replication/replication.c`, `repl.h`
- `kvs_repl_replicaof`: remove the local `kvs_snapshot_save + kvs_aof_reset` step; it moves to
  `main()` (step 3) so replication does not need to know the persistence mode. Update the
  `repl.h` comment.
- Master `SYNC` is unchanged: it still writes the snapshot *format* to `repl.kvs` as the transfer
  format, in both modes. That file is not persistence and is never loaded at startup.

## 5. Docs
- `README.md`: config paragraph mentions `persistence snapshot|aof`; the persistence feature bullet
  describes the two independent modes and that `SAVE` exists only in snapshot mode.
- `src/persistence/persist.h`: comment on `kvs_aof_reset` → only used by tests / no server caller
  (keep the function; test_persist covers it).

## Not in scope
- AOF rewrite/compaction: in aof mode `append.aof` grows forever (there is no SAVE to shrink it).
- Automatic snapshots (save every N seconds / on shutdown).

## Files
- Modify: `src/config/config.{h,c}`, `src/kvstore.c`, `src/replication/{replication.c,repl.h}`,
  `src/persistence/persist.h` (comment), `kvstore.conf`, `README.md`
- Reuse as-is: `kvs_snapshot_save/load` (`snapshot.c`), `kvs_aof_open/load/append/close` (`aof.c`)

## Verification (all servers run in scratchpad dirs, never in the repo root)
1. `make clean && make all` warning-free; `make test` passes (unit tests call snapshot/AOF functions directly, unchanged).
2. Config: no file → `persistence snapshot`; `persistence aof` accepted; `persistence foo` and
   `hash.persistence aof` → refuse to start with the messages above.
3. snapshot mode: `HSET a 1`, `SAVE` → OK, `HSET b 2`, kill -9, restart → `a` present, `b` gone;
   no `append.aof` created. A pre-placed `append.aof` with other data is not loaded.
4. aof mode: `HSET a 1`, `RBSET b 2`, `SAVE` → `ERROR`, kill -9, restart → both present;
   no `dump.kvs` created. A pre-placed `dump.kvs` with other data is not loaded.
5. `test_kv_store` passes in both modes; `test_replication` fill/syncstream/check/stream/readonly
   pass with master+replica in both modes; replica in aof mode creates no `append.aof`, replica in
   snapshot mode writes `dump.kvs` after sync.
