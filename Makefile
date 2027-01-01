CC = gcc

.PHONY: all rust clean
CFLAGS = -O2 -Wall -Wextra -pthread

ifneq ($(wildcard /usr/include/liburing.h),)
URING_CFLAGS = -DUSE_URING
URING_LIBS = -luring
endif

all: c/walk c/dupfind tests/gen

rust:
	cd rust && cargo build --release

c/walk: c/walk.c
	$(CC) $(CFLAGS) -o $@ $<

c/dupfind: c/dupfind.c
	$(CC) $(CFLAGS) $(URING_CFLAGS) -o $@ $< $(URING_LIBS)

tests/gen: tests/gen.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f c/walk c/dupfind tests/gen
	rm -rf rust/target
