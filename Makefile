CC ?= gcc
ASAN ?= 0
LDFLAGS ?=

ifeq ($(ASAN),1)
  BUILD := build-asan
  CFLAGS := -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
            -Wall -Wextra -Wpedantic -std=c11 -Iinclude
  LDFLAGS += -fsanitize=address,undefined
else
  BUILD := build
  CFLAGS ?= -O2 -g -Wall -Wextra -Wpedantic -std=c11 -Iinclude
endif

SRC := src/util.c src/bloom.c src/wal.c src/sst.c src/memtable.c src/store.c
OBJ := $(patsubst src/%.c,$(BUILD)/%.o,$(SRC))
LIB := $(BUILD)/liblsmtree.a

all: lsmtree

lsmtree: $(OBJ) $(BUILD)/main.o
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(LIB): $(OBJ)
	ar rcs $@ $^

$(BUILD)/%.o: src/%.c include/lsmtree.h src/lsm_internal.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD):
	mkdir -p $(BUILD)

test_lsmtree: tests/test_lsmtree.c $(LIB) include/lsmtree.h
	$(CC) $(CFLAGS) tests/test_lsmtree.c $(LIB) -o $(BUILD)/test_lsmtree $(LDFLAGS)

test_fuzz: tests/test_fuzz.c $(LIB) include/lsmtree.h
	$(CC) $(CFLAGS) tests/test_fuzz.c $(LIB) -o $(BUILD)/test_fuzz $(LDFLAGS)

test: lsmtree test_lsmtree test_fuzz
	./$(BUILD)/test_lsmtree
	sh tests/integration.sh ./lsmtree

fuzz: test_fuzz
	./$(BUILD)/test_fuzz

bench: lsmtree
	./lsmtree /tmp/lsmtree-bench bench 50000 --nosync

clean:
	rm -rf build build-asan lsmtree test_lsmtree test_fuzz /tmp/lsmtree-bench

.PHONY: all test fuzz bench clean
