CC = gcc
CFLAGS = -Wall -Wextra -g -Isrc

# network layer: src/net/reactor.c (epoll, default) or src/net/proactor.c (io_uring, needs liburing)
#   make all NET_SRC=src/net/proactor.c
NET_SRC ?= src/net/reactor.c
NET_LIBS = $(if $(findstring proactor,$(NET_SRC)),-luring,)

SERVER_SRC = src/kvstore.c src/mem_pool/mem_pool.c $(NET_SRC) src/persistence/snapshot.c src/persistence/aof.c src/persistence/persist_util.c src/replication/replication.c src/config/config.c \
             src/protocol/resp.c src/common/kvs_buf.c
SERVER_HDR = src/net/net.h src/mem_pool/mem_pool.h src/persistence/persist.h src/replication/repl.h src/config/config.h \
             src/protocol/resp.h src/common/kvs_buf.h

# all four engines in one server; the command prefix picks one (A / H / RB / S)
ENGINE_SRC = src/kv_engine/engine.c src/kv_engine/kvs_array.c src/kv_engine/kvs_hash.c \
             src/kv_engine/kvs_rbtree.c src/kv_engine/kvs_skiplist.c
ENGINE_HDR = src/kv_engine/engine.h src/kv_engine/kvs_types.h src/kv_engine/kvs_array.h \
             src/kv_engine/kvs_hash.h src/kv_engine/kvs_rbtree.h src/kv_engine/kvs_skiplist.h

all: out/kvstore out/test_kv_store out/test_replication out/test_kvstore_write_read_perf out/test_kvstore_write_50k out/test_kvstore_read_50k

out/kvstore: $(SERVER_SRC) $(ENGINE_SRC) $(SERVER_HDR) $(ENGINE_HDR)
	@mkdir -p out
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ $(NET_LIBS)

out/test_kv_store: tests/test_kv_store.c tests/net_util.c tests/net_util.h src/time_util.h src/time_util.c
	@mkdir -p out
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@

out/test_kvstore_write_read_perf: tests/integration_test/test_kvstore_write_read_perf.c tests/net_util.c tests/net_util.h
	@mkdir -p out
	$(CC) $(CFLAGS) -O2 -Itests $(filter %.c,$^) -o $@

out/test_kvstore_write_50k: tests/integration_test/test_kvstore_write_50k.c tests/integration_test/kvstore_50k_cases.h tests/net_util.c tests/net_util.h
	@mkdir -p out
	$(CC) $(CFLAGS) -O2 -Itests $(filter %.c,$^) -o $@

out/test_kvstore_read_50k: tests/integration_test/test_kvstore_read_50k.c tests/integration_test/kvstore_50k_cases.h tests/net_util.c tests/net_util.h
	@mkdir -p out
	$(CC) $(CFLAGS) -O2 -Itests $(filter %.c,$^) -o $@

# needs hiredis (sudo apt install libhiredis-dev), so it is not part of `make all`: make out/test_resp
out/test_resp: tests/integration_test/test_resp.c tests/net_util.c tests/net_util.h
	@mkdir -p out
	$(CC) $(CFLAGS) -Itests $(filter %.c,$^) -o $@ -lhiredis

out/test_replication: tests/test_replication.c tests/net_util.c tests/net_util.h
	@mkdir -p out
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@

test: out/test_mem_pool out/test_hash out/test_array out/test_persist
	./out/test_mem_pool
	./out/test_hash
	./out/test_array
	./out/test_persist

out/test_mem_pool: tests/test_mem_pool.c src/mem_pool/mem_pool.h src/mem_pool/mem_pool.c
	@mkdir -p out
	$(CC) $(CFLAGS) -fsanitize=address $(filter %.c,$^) -o $@

out/test_hash: tests/test_hash.c src/kv_engine/kvs_hash.c src/kv_engine/kvs_hash.h src/kv_engine/kvs_types.h src/mem_pool/mem_pool.h src/mem_pool/mem_pool.c
	@mkdir -p out
	$(CC) $(CFLAGS) -fsanitize=address $(filter %.c,$^) -o $@

out/test_array: tests/test_array.c src/kv_engine/kvs_array.c src/kv_engine/kvs_array.h src/kv_engine/kvs_types.h src/mem_pool/mem_pool.h src/mem_pool/mem_pool.c
	@mkdir -p out
	$(CC) $(CFLAGS) -fsanitize=address $(filter %.c,$^) -o $@

out/test_persist: tests/test_persist.c src/persistence/snapshot.c src/persistence/aof.c $(ENGINE_SRC) \
                  $(ENGINE_HDR) src/config/config.h src/persistence/persist.h src/mem_pool/mem_pool.h src/mem_pool/mem_pool.c src/persistence/persist_util.c
	@mkdir -p out
	$(CC) $(CFLAGS) -fsanitize=address $(filter %.c,$^) -o $@

clean:
	rm -rf out

.PHONY: all test clean

