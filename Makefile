CC = gcc
CFLAGS = -O2 -Wall -Wextra -pthread

all: c/walk c/dupfind tests/gen

c/walk: c/walk.c
	$(CC) $(CFLAGS) -o $@ $<

c/dupfind: c/dupfind.c
	$(CC) $(CFLAGS) -o $@ $<

tests/gen: tests/gen.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f c/walk c/dupfind tests/gen
