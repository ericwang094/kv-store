CC = gcc
CFLAGS = -Wall -Wextra -g -Isrc

# network layer: src/net/ntyco.c (NtyCo coroutines, default), src/net/reactor.c (epoll) or
# src/net/proactor.c (io_uring). Run make clean before switching:
#   make clean && make all NET_SRC=src/net/reactor.c
NET_SRC ?= src/net/reactor.c

# liburing: persistence/uring_file.c writes files with it, and proactor.c uses it for sockets
LIBS = -luring

# the coroutine library, only for ntyco.c: upstream's code as a git submodule, never change it.
# If deps/ntyco is empty: git submodule update --init
ifneq ($(findstring ntyco,$(NET_SRC)),)
NTYCO_OBJ = $(patsubst deps/ntyco/core/%.c,out/ntyco/%.o,$(wildcard deps/ntyco/core/*.c))
NET_FLAGS = -isystem deps/ntyco/core
LIBS     += -lpthread -ldl
endif

SERVER_SRC = src/kvstore.c src/mem_pool/mem_pool.c $(NET_SRC) src/persistence/snapshot.c src/persistence/aof.c src/persistence/persist_util.c src/persistence/uring_file.c src/replication/replication.c src/config/config.c \
             src/protocol/resp.c src/common/kvs_buf.c src/command/command.c
SERVER_HDR = src/net/net.h src/mem_pool/mem_pool.h src/persistence/persist.h src/persistence/uring_file.h src/replication/repl.h src/config/config.h \
             src/protocol/resp.h src/common/kvs_buf.h src/command/command.h

# all four engines in one server; the command prefix picks one (A / H / RB / S)
ENGINE_SRC = src/kv_engine/engine.c src/kv_engine/kvs_array.c src/kv_engine/kvs_hash.c \
             src/kv_engine/kvs_rbtree.c src/kv_engine/kvs_skiplist.c
ENGINE_HDR = src/kv_engine/engine.h src/kv_engine/kvs_types.h src/kv_engine/kvs_array.h \
             src/kv_engine/kvs_hash.h src/kv_engine/kvs_rbtree.h src/kv_engine/kvs_skiplist.h

all: out/kvstore out/test_kv_store out/test_replication out/test_kvstore_write_read_perf out/test_kvstore_write_50k out/test_kvstore_read_50k out/test_resp out/test_ntyco

out/kvstore: $(SERVER_SRC) $(ENGINE_SRC) $(SERVER_HDR) $(ENGINE_HDR) $(NTYCO_OBJ)
	@mkdir -p out
	$(CC) $(CFLAGS) $(NET_FLAGS) $(filter %.c %.o,$^) -o $@ $(LIBS)

# -w: no warnings for code that is not ours. Keep -O0 and never add -DNDEBUG: with optimization
# NtyCo may save a coroutine's stack incompletely, and some of its asserts do necessary work
out/ntyco/%.o: deps/ntyco/core/%.c $(wildcard deps/ntyco/core/*.h)
	@mkdir -p out/ntyco
	$(CC) -g -O0 -w -c $< -o $@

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

out/test_resp: tests/integration_test/test_resp.c tests/net_util.c tests/net_util.h
	@mkdir -p out
	$(CC) $(CFLAGS) -Itests $(filter %.c,$^) -o $@ -lhiredis

out/test_replication: tests/test_replication.c tests/net_util.c tests/net_util.h
	@mkdir -p out
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@

# needs a running server: ./out/test_ntyco <ip> <port>
out/test_ntyco: tests/test_ntyco.c tests/net_util.c tests/net_util.h
	@mkdir -p out
	$(CC) $(CFLAGS) $(filter %.c,$^) -o $@ -lpthread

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

out/test_persist: tests/test_persist.c src/persistence/snapshot.c src/persistence/aof.c $(ENGINE_SRC) src/protocol/resp.c src/common/kvs_buf.c src/command/command.c \
                  $(ENGINE_HDR) src/config/config.h src/persistence/persist.h src/mem_pool/mem_pool.h src/mem_pool/mem_pool.c src/persistence/persist_util.c src/persistence/uring_file.c src/persistence/uring_file.h
	@mkdir -p out
	$(CC) $(CFLAGS) -fsanitize=address $(filter %.c,$^) -o $@ -luring

clean:
	rm -rf out

.PHONY: all test clean

