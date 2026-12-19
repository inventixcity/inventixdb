CC = gcc
CFLAGS = -Wall -Wextra
override CPPFLAGS += -Iinclude
LDFLAGS =

# Winsock and the IOCP extensions only exist on Windows; POSIX builds use
# the BSD socket API from libc.
ifeq ($(OS),Windows_NT)
    PLATFORM_LIBS = -lws2_32 -ladvapi32 -lmswsock
else
    PLATFORM_LIBS =
endif
LDLIBS = -lpthread -lm $(PLATFORM_LIBS)

# ============================================================================
# MODULES
# ============================================================================
# Safe Memory Module (leak detection, overflow protection)
SRC_SAFE_MEM = src/safe_mem.c
# Error Handling Module (structured errors, chaining)
SRC_ERROR = src/error.c
# Timeout Configuration Module (configurable timeouts)
SRC_TIMEOUT = src/timeout_config.c
# Test Framework Module
SRC_TEST_FRAMEWORK = src/test_framework.c

# ============================================================================
# CORE MODULES
# ============================================================================
# Common components (Old Engine + Config + Logger + Transaction)
SRC_COMMON = src/lexer.c src/parser.c src/storage.c src/executor.c src/row.c src/auth.c src/system.c src/config.c src/logger.c src/transaction.c
# Storage Engine (New B+ Tree + Advanced Storage Engine)
SRC_STORAGE_BTREE = src/btree.c src/buffer_pool.c src/pager.c src/storage_engine.c
# Cluster Management (Distributed System)
SRC_CLUSTER = src/cluster.c
# Security Module
SRC_SECURITY = src/security.c
# Memory Management Module
SRC_MEMORY = src/memory.c
# Network Protocol Module (Binary protocol, IOCP, connection pooling)
SRC_NETWORK = src/network.c
# Prepared Statements Module
SRC_PREPARED = src/prepared.c
# Secondary Index Module
SRC_INDEX = src/index.c
# Query Optimizer Module
SRC_OPTIMIZER = src/optimizer.c
# JOIN Operations Module
SRC_JOIN = src/join.c
# MVCC (Multi-Version Concurrency Control) Module
SRC_MVCC = src/mvcc.c
# Query Result Processing Module (ORDER BY, LIMIT, Caching)
SRC_QUERY_RESULT = src/query_result.c
# Backup/Restore Module
SRC_BACKUP = src/backup.c
# NoSQL Document Store Module
SRC_NOSQL = src/nosql.c

SRC_CLI = src/main.c src/batch.c
SRC_SERVER = src/server.c src/distributed.c
SRC_CLIENT = src/client.c
SRC_TEST_BTREE = tests/test_btree.c
SRC_TEST_STORAGE = tests/test_storage.c
SRC_TEST_BUFFER_POOL = tests/test_buffer_pool.c

# Module objects
OBJ_SAFE_MEM = $(SRC_SAFE_MEM:.c=.o)
OBJ_ERROR = $(SRC_ERROR:.c=.o)
OBJ_TIMEOUT = $(SRC_TIMEOUT:.c=.o)
OBJ_TEST_FRAMEWORK = $(SRC_TEST_FRAMEWORK:.c=.o)

OBJ_COMMON = $(SRC_COMMON:.c=.o)
OBJ_STORAGE_BTREE = $(SRC_STORAGE_BTREE:.c=.o)
OBJ_CLUSTER = $(SRC_CLUSTER:.c=.o)
OBJ_SECURITY = $(SRC_SECURITY:.c=.o)
OBJ_MEMORY = $(SRC_MEMORY:.c=.o)
OBJ_NETWORK = $(SRC_NETWORK:.c=.o)
OBJ_PREPARED = $(SRC_PREPARED:.c=.o)
OBJ_INDEX = $(SRC_INDEX:.c=.o)
OBJ_OPTIMIZER = $(SRC_OPTIMIZER:.c=.o)
OBJ_JOIN = $(SRC_JOIN:.c=.o)
OBJ_MVCC = $(SRC_MVCC:.c=.o)
OBJ_QUERY_RESULT = $(SRC_QUERY_RESULT:.c=.o)
OBJ_BACKUP = $(SRC_BACKUP:.c=.o)
OBJ_NOSQL = $(SRC_NOSQL:.c=.o)
OBJ_CLI = $(SRC_CLI:.c=.o)
OBJ_SERVER = $(SRC_SERVER:.c=.o)
OBJ_CLIENT = $(SRC_CLIENT:.c=.o)
OBJ_TEST_BTREE = $(SRC_TEST_BTREE:.c=.o)
OBJ_TEST_STORAGE = $(SRC_TEST_STORAGE:.c=.o)
OBJ_TEST_BUFFER_POOL = $(SRC_TEST_BUFFER_POOL:.c=.o)

TARGET_CLI = inventixdb
TARGET_SERVER = inventix-server
TARGET_CLIENT = inventix-client
TARGET_TEST_BTREE = test_btree
TARGET_TEST_STORAGE = test_storage
TARGET_TEST_BUFFER_POOL = test_buffer_pool
# The same tests against a B+ tree whose internal nodes hold only 3 keys, so
# splits reach several levels with a few dozen rows.
TARGET_TEST_BTREE_NARROW = test_btree_narrow
NARROW_FANOUT = -DINTERNAL_NODE_MAX_CELLS=3
OBJ_TEST_BTREE_NARROW = tests/test_btree_narrow.o tests/btree_narrow.o

# ============================================================================
# BUILD TARGETS
# ============================================================================

all: $(TARGET_CLI) $(TARGET_SERVER) $(TARGET_CLIENT) $(TARGET_TEST_BTREE) $(TARGET_TEST_BTREE_NARROW) $(TARGET_TEST_STORAGE) $(TARGET_TEST_BUFFER_POOL)

$(TARGET_CLI): $(OBJ_COMMON) $(OBJ_CLI) $(OBJ_STORAGE_BTREE) $(OBJ_SECURITY) $(OBJ_PREPARED) $(OBJ_INDEX) $(OBJ_OPTIMIZER) $(OBJ_JOIN) $(OBJ_MVCC) $(OBJ_QUERY_RESULT) $(OBJ_BACKUP) $(OBJ_NOSQL) $(OBJ_SAFE_MEM) $(OBJ_ERROR) $(OBJ_TIMEOUT)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TARGET_SERVER): $(OBJ_COMMON) $(OBJ_SERVER) $(OBJ_STORAGE_BTREE) $(OBJ_CLUSTER) $(OBJ_SECURITY) $(OBJ_MEMORY) $(OBJ_NETWORK) $(OBJ_PREPARED) $(OBJ_INDEX) $(OBJ_OPTIMIZER) $(OBJ_JOIN) $(OBJ_MVCC) $(OBJ_QUERY_RESULT) $(OBJ_BACKUP) $(OBJ_NOSQL) $(OBJ_SAFE_MEM) $(OBJ_ERROR) $(OBJ_TIMEOUT)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TARGET_CLIENT): $(OBJ_CLIENT) $(OBJ_NETWORK) src/logger.o src/config.o $(OBJ_SAFE_MEM) $(OBJ_ERROR) $(OBJ_TIMEOUT)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TARGET_TEST_BTREE): $(OBJ_TEST_BTREE) src/btree.o src/buffer_pool.o src/pager.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# The storage tests link the same engine as the CLI, without its REPL.
$(TARGET_TEST_STORAGE): $(OBJ_TEST_STORAGE) $(OBJ_COMMON) $(OBJ_STORAGE_BTREE) $(OBJ_SECURITY) $(OBJ_PREPARED) $(OBJ_INDEX) $(OBJ_OPTIMIZER) $(OBJ_JOIN) $(OBJ_MVCC) $(OBJ_QUERY_RESULT) $(OBJ_BACKUP) $(OBJ_NOSQL) $(OBJ_SAFE_MEM) $(OBJ_ERROR) $(OBJ_TIMEOUT)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TARGET_TEST_BUFFER_POOL): $(OBJ_TEST_BUFFER_POOL) src/buffer_pool.o src/pager.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TARGET_TEST_BTREE_NARROW): $(OBJ_TEST_BTREE_NARROW) src/buffer_pool.o src/pager.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

tests/test_btree_narrow.o: tests/test_btree.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(NARROW_FANOUT) -c -o $@ $<

tests/btree_narrow.o: src/btree.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(NARROW_FANOUT) -c -o $@ $<

ifeq ($(OS),Windows_NT)
    RM = del /q /f
    RMOBJ = if exist src\*.o del /q /f src\*.o
    RMTESTOBJ = if exist tests\*.o del /q /f tests\*.o
    RMEXE = if exist *.exe del /q /f *.exe
else
    RM = rm -f
    RMOBJ = rm -f src/*.o
    RMTESTOBJ = rm -f tests/*.o
    RMEXE = rm -f *.exe $(TARGET_CLI) $(TARGET_SERVER) $(TARGET_CLIENT) $(TARGET_TEST_BTREE) $(TARGET_TEST_BTREE_NARROW) $(TARGET_TEST_STORAGE) $(TARGET_TEST_BUFFER_POOL) test_btree.db test_buffer_pool.db
endif

.PHONY: all clean test test-cluster

clean:
	$(RMOBJ)
	$(RMTESTOBJ)
	$(RMEXE)

# ============================================================================
# TEST TARGETS
# ============================================================================
ifeq ($(OS),Windows_NT)
    EXE_EXT = .exe
else
    EXE_EXT =
endif
RUN_PREFIX = ./

test: $(TARGET_TEST_BTREE) $(TARGET_TEST_BTREE_NARROW) $(TARGET_TEST_STORAGE) $(TARGET_TEST_BUFFER_POOL) $(TARGET_CLI)
	@echo "--- Testing B+ Tree Storage Engine ---"
	$(RUN_PREFIX)$(TARGET_TEST_BTREE)$(EXE_EXT)
	$(RUN_PREFIX)$(TARGET_TEST_BTREE_NARROW)$(EXE_EXT)
	@echo "--- Buffer pool write failures ---"
	$(RUN_PREFIX)$(TARGET_TEST_BUFFER_POOL)$(EXE_EXT)
	@echo "--- Testing the key-value store ---"
	$(RUN_PREFIX)$(TARGET_TEST_STORAGE)$(EXE_EXT)
	@echo "--- Table rows across a close, a reopen and a crash ---"
	$(RUN_PREFIX)$(TARGET_TEST_STORAGE)$(EXE_EXT) --write
	$(RUN_PREFIX)$(TARGET_TEST_STORAGE)$(EXE_EXT) --reopen
	$(RUN_PREFIX)$(TARGET_TEST_STORAGE)$(EXE_EXT) --recover
	@echo "--- Opening a database that ends in a partial page ---"
	sh tests/open_partial_page.sh $(TARGET_CLI)$(EXE_EXT)
	@echo "--- Exiting when data.db cannot be written ---"
	sh tests/exit_on_failed_flush.sh $(TARGET_CLI)$(EXE_EXT)
	@echo "--- Batch mode ---"
	sh tests/batch_mode.sh $(TARGET_CLI)$(EXE_EXT)

# Cluster testing
test-cluster: $(TARGET_SERVER) $(TARGET_CLIENT)
	@echo "--- Starting cluster nodes ---"
	@echo "Run: $(RUN_PREFIX)$(TARGET_SERVER)$(EXE_EXT) --master --port 9876"
	@echo "Run: $(RUN_PREFIX)$(TARGET_SERVER)$(EXE_EXT) --worker --port 9877"
	@echo "Run: $(RUN_PREFIX)$(TARGET_CLIENT)$(EXE_EXT) -h 127.0.0.1 -p 9876"
