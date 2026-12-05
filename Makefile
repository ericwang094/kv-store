CC = gcc
CFLAGS = -Wall -Wextra -g -Isrc

# network layer: src/reactor.c (epoll, default) or src/proactor.c (io_uring, needs liburing)
#   make all NET_SRC=src/proactor.c
NET_SRC ?= src/reactor.c
NET_LIBS = $(if $(findstring proactor,$(NET_SRC)),-luring,)

SERVER_SRC = src/kvstore.c src/mem_pool/mem_pool.c $(NET_SRC) src/persistence/snapshot.c src/persistence/aof.c src/persistence/persist_util.c src/replication/replication.c src/config/config.c
SERVER_HDR = src/kvstore.h src/mem_pool/mem_pool.h src/persistence/persist.h src/replication/repl.h src/config/config.h

all: out/kvstore_array out/kvstore_hash out/kvstore_rb_tree out/kvstore_skiptable out/test_kv_store out/test_replication

# each engine only adds its own files
out/kvstore_array: src/kv_engine/engine_array.c src/kvs_array.c
out/kvstore_hash: src/kv_engine/engine_hash.c src/kvs_hash.c
out/kvstore_rb_tree: src/kv_engine/engine_rb_tree.c src/kvs_rb_tree.c
out/kvstore_skiptable: src/kv_engine/engine_skiptable.c src/kvs_skip_table.c

# one recipe for all servers: out/kvstore_<engine>, this will combine with the above command
out/kvstore_%: $(SERVER_SRC) $(SERVER_HDR)
	@mkdir -p out
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ $(NET_LIBS)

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

