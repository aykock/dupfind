#!/bin/bash
D=${1:-$HOME/dupfind_bench}
OUT=results
mkdir -p $OUT
DROP="sync; echo 3 | sudo tee /proc/sys/vm/drop_caches > /dev/null"

if [ ! -d "$D" ]; then
    ./tests/gen "$D" 400 128 1
fi
sudo -v

echo "== 1. Hashing the first 4 KB first (-p), warm cache"
hyperfine -N --warmup 1 --runs 10 --export-csv $OUT/prefix.csv \
    -n "1 thread" "./c/dupfind -t 1 $D" \
    -n "1 thread -p" "./c/dupfind -p -t 1 $D" \
    -n "4 threads" "./c/dupfind -t 4 $D" \
    -n "4 threads -p" "./c/dupfind -p -t 4 $D" \
    -n "jdupes" "jdupes -r -q $D"

echo "== 2. read, mmap and io_uring, warm cache"
hyperfine -N --warmup 1 --runs 10 --export-csv $OUT/io_warm.csv \
    -L m read,mmap,uring -n "{m}" "./c/dupfind -t 1 -m {m} $D"

echo "== 3. read, mmap and io_uring, cold cache"
hyperfine --runs 10 --prepare "$DROP" --export-csv $OUT/io_cold.csv \
    -L m read,mmap,uring -n "{m}" "./c/dupfind -t 1 -m {m} $D"

echo "== 4. System calls"
echo "method,calls" > $OUT/io_calls.csv
for m in read mmap uring; do
    c=$m
    [ $m = uring ] && c=io_uring_enter
    n=$(strace -f -c -e trace=$c ./c/dupfind -m $m "$D" 2>&1 > /dev/null | awk -v c=$c '$NF == c {print $4}')
    echo "$m,$n" >> $OUT/io_calls.csv
done

echo "== Summary"
for f in prefix io_warm io_cold; do
    echo "$f:"
    awk -F, 'NR > 1 {printf "  %-14s %6.1f ms  +- %.1f\n", $1, $2 * 1000, $3 * 1000}' $OUT/$f.csv
done
echo "system calls:"
awk -F, 'NR > 1 {printf "  %-14s %s\n", $1, $2}' $OUT/io_calls.csv
./c/dupfind "$D" | grep Scanned
./c/dupfind -p "$D" | grep Scanned
echo "Done. Results are in $OUT/"
