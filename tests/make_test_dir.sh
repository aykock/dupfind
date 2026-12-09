#!/bin/bash
T=${1:-/tmp/dtest}
rm -rf "$T"; mkdir -p "$T/a/b" "$T/c"

echo "hello world" > "$T/a/x.txt"
cp "$T/a/x.txt" "$T/c/x_copy.txt"
cp "$T/a/x.txt" "$T/a/b/x2.txt"
echo "hello worle" > "$T/a/same_size_diff.txt"
head -c 1000000 /dev/urandom > "$T/big.bin"
cp "$T/big.bin" "$T/c/big_copy.bin"
ln "$T/big.bin" "$T/hardlink.bin"
ln -s "$T/a" "$T/c/loop"
touch "$T/empty1" "$T/empty2"
echo unique > "$T/u.txt"

echo "Test folder created at $T"
echo "Expected: 2 groups (x.txt x3, big.bin x2), 3 extra copies, ~977 KB wasted"
