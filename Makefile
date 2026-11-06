CC = gcc
CFLAGS = -O2 -Wall -Wextra

c/walk: c/walk.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f c/walk
