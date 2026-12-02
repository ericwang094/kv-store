CC = gcc
CFLAGS = -Wall -Wextra -g -Isrc

SERVER_SRC = src/kvstore.c src/mem_pool/mem_pool.c src/proactor.c src/persistence/snapshot.c src/persistence/aof.c src/persistence/persist_util.c src/replication/replication.c
SERVER_HDR = src/kvstore.h src/mem_pool/mem_pool.h src/persistence/persist.h src/replication/repl.h

all: out/kvstore_array out/kvstore_hash out/kvstore_rb_tree out/kvstore_skiptable out/test_kv_store out/test_replication

# each engine only adds its own files
out/kvstore_array: src/kv_engine/engine_array.c src/kvs_array.c
out/kvstore_hash: src/kv_engine/engine_hash.c src/kvs_hash.c
out/kvstore_rb_tree: src/kv_engine/engine_rb_tree.c src/kvs_rb_tree.c
out/kvstore_skiptable: src/kv_engine/engine_skiptable.c src/kvs_skip_table.c

# one recipe for all servers: out/kvstore_<engine>, this will combine with the above command
out/kvstore_%: $(SERVER_SRC) $(SERVER_HDR)
	@mkdir -p out
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -luring

out/test_kv_store: tests/test_kv_store.c tests/net_util.c tests/net_util.h src/time_util.h src/time_util.c
	@mkdir -p out
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@

out/test_replication: tests/test_replication.c tests/net_util.c tests/net_util.h
	@mkdir -p out
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@

test: out/test_mem_pool out/test_hash out/test_persist
	./out/test_mem_pool
	./out/test_hash
	./out/test_persist

out/test_mem_pool: tests/test_mem_pool.c src/mem_pool/mem_pool.h src/mem_pool/mem_pool.c
	@mkdir -p out
	$(CC) $(CFLAGS) -fsanitize=address $(filter %.c,$^) -o $@

out/test_hash: tests/test_hash.c src/kvs_hash.c src/kvstore.h src/mem_pool/mem_pool.h src/mem_pool/mem_pool.c
	@mkdir -p out
	$(CC) $(CFLAGS) -fsanitize=address $(filter %.c,$^) -o $@

out/test_persist: tests/test_persist.c src/persistence/snapshot.c src/kv_engine/engine_hash.c src/kvs_hash.c \
                  src/kvstore.h src/persistence/persist.h src/mem_pool/mem_pool.h src/mem_pool/mem_pool.c src/persistence/persist_util.c
	@mkdir -p out
	$(CC) $(CFLAGS) -fsanitize=address $(filter %.c,$^) -o $@

clean:
	rm -rf out

.PHONY: all test clean

