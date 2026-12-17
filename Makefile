CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Iinclude
LDFLAGS ?=

all: lsmtree test_lsm

lsmtree: src/store.c src/main.c include/lsmtree.h
	$(CC) $(CFLAGS) src/store.c src/main.c -o lsmtree $(LDFLAGS)

test_lsm: src/store.c tests/test_basic.c include/lsmtree.h
	$(CC) $(CFLAGS) src/store.c tests/test_basic.c -o test_lsm $(LDFLAGS)
	./test_lsm

clean:
	rm -f lsmtree test_lsm