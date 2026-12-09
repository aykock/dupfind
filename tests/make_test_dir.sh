#!/bin/bash
# Creates a small folder with known duplicates for testing and demos.
# Usage: ./tests/make_test_dir.sh /tmp/dtest
T=${1:-/tmp/dtest}
rm -rf "$T"; mkdir -p "$T/a/b" "$T/c"

echo "hello world" > "$T/a/x.txt"
cp "$T/a/x.txt" "$T/c/x_copy.txt"                  # exact copy
cp "$T/a/x.txt" "$T/a/b/x2.txt"                    # another exact copy
echo "hello worle" > "$T/a/same_size_diff.txt"     # same size, different content
head -c 1000000 /dev/urandom > "$T/big.bin"
cp "$T/big.bin" "$T/c/big_copy.bin"                # 1 MB copy
ln "$T/big.bin" "$T/hardlink.bin"                  # hard link: NOT a copy
ln -s "$T/a" "$T/c/loop"                           # symlink: must not be followed
touch "$T/empty1" "$T/empty2"                      # empty files: ignored
echo unique > "$T/u.txt"

echo "Test folder created at $T"
echo "Expected: 2 groups (x.txt x3, big.bin x2), 3 extra copies, ~977 KB wasted"
