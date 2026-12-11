#!/bin/bash
D=${1:-/tmp/chunkdemo}
P=./c/dupfind
rm -rf "$D"; mkdir -p "$D"
seq 1 20000 > "$D/a.txt"
sed '10000i HELLO CS350, this line was added' "$D/a.txt" > "$D/b.txt"

changed() {
    comm -3 <($P $1 -C "$D/a.txt" | awk 'NF==3{print $3}' | sort) \
            <($P $1 -C "$D/b.txt" | awk 'NF==3{print $3}' | sort) | wc -l
}

echo "a.txt: $(stat -c %s "$D/a.txt") bytes, b.txt: one line inserted in the middle"
echo
echo "Content-defined chunks:"
echo "  a.txt -> $($P -C "$D/a.txt" | tail -1)"
echo "  chunks that differ between a and b: $(changed)"
echo
echo "Fixed 1 KB blocks:"
echo "  a.txt -> $($P -f -C "$D/a.txt" | tail -1)"
echo "  chunks that differ between a and b: $(changed -f)"
