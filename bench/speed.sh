#!/bin/bash
D=${1:-$HOME/dupfind_bench}
OUT=results
mkdir -p $OUT
DROP="sync; echo 3 | sudo tee /proc/sys/vm/drop_caches > /dev/null"

if [ ! -d "$D" ]; then
    ./tests/gen "$D" 400 128 1
fi

echo "== 1. dupfind vs other tools (exact duplicates, warm cache)"
hyperfine -N --warmup 1 --runs 5 --export-csv $OUT/tools.csv \
    -n dupfind "./c/dupfind -t 4 $D" \
    -n fdupes  "fdupes -r -q $D" \
    -n rdfind  "rdfind -dryrun true -outputname /dev/null $D" \
    -n jdupes  "jdupes -r -q $D"

echo "== 2. read vs mmap, warm cache"
hyperfine -N --warmup 1 --runs 5 --export-csv $OUT/io_warm.csv \
    -L m read,mmap -n "{m}" "./c/dupfind -t 1 -m {m} $D"

echo "== 3. read vs mmap, cold cache"
sudo -v
hyperfine --runs 5 --prepare "$DROP" --export-csv $OUT/io_cold.csv \
    -L m read,mmap -n "{m}" "./c/dupfind -t 1 -m {m} $D"

echo "== 4. thread scaling"
hyperfine -N --warmup 1 --runs 5 --export-csv $OUT/threads_exact.csv \
    -L t 1,2,4,8 -n "{t}" "./c/dupfind -t {t} $D"
hyperfine -N --warmup 1 --runs 5 --export-csv $OUT/threads_sim.csv \
    -L t 1,2,4,8 -n "{t}" "./c/dupfind -s 50 -t {t} $D"

echo "== 5. LSH vs all pairs"
echo "files,lsh,all" > $OUT/lsh.csv
for f in 500 1000 2000 4000; do
    L=/tmp/lsh_$f
    [ -d $L ] || ./tests/gen $L $f 4 2 > /dev/null
    hyperfine -N --warmup 1 --runs 3 --export-csv $OUT/lsh_tmp.csv \
        -n lsh "./c/dupfind -s 50 -t 4 $L" \
        -n all "./c/dupfind -s 50 -a -t 4 $L"
    awk -F, -v n=$((f * 5)) 'NR==2{l=$2} NR==3{a=$2} END{print n "," l "," a}' $OUT/lsh_tmp.csv >> $OUT/lsh.csv
done
rm -f $OUT/lsh_tmp.csv
echo "Done. Results are in $OUT/"
