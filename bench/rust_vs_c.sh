#!/bin/bash
# C vs Rust comparison: speed, peak memory, lines of code and unsafe blocks.
# Run from the repository root after `make` and `cargo build --release` in rust/.
# Needs hyperfine and GNU time (/usr/bin/time).
D=${1:-/tmp/bench}
OUT=results
C=./c/dupfind
R=./rust/target/release/dupfind
mkdir -p $OUT

if [ ! -d "$D" ]; then
    ./tests/gen "$D" 400 128 1
fi

echo "== 1. Speed, warm cache"
hyperfine -N --warmup 1 --runs 10 --export-csv $OUT/rust_vs_c_speed.csv \
    -n "C exact"         "$C -t 4 $D" \
    -n "Rust exact"      "$R -t 4 $D" \
    -n "C exact mmap"    "$C -t 4 -m mmap $D" \
    -n "Rust exact mmap" "$R -t 4 -m mmap $D" \
    -n "C similar"       "$C -s 50 -t 4 $D" \
    -n "Rust similar"    "$R -s 50 -t 4 $D"

echo "== 2. Thread scaling"
hyperfine -N --warmup 1 --runs 5 --export-csv $OUT/rust_vs_c_threads.csv \
    -L t 1,2,4,8 -L v $C,$R -n "{v} {t}" "{v} -s 50 -t {t} $D"

echo "== 3. Peak memory (maximum resident set size)"
echo "version,mode,peak_rss_kb" > $OUT/rust_vs_c_memory.csv
for v in C Rust; do
    [ $v = C ] && P=$C || P=$R
    for mode in exact similar; do
        [ $mode = exact ] && A="-t 4" || A="-s 50 -t 4"
        kb=$( { /usr/bin/time -f "%M" $P $A $D > /dev/null; } 2>&1 | tail -1 )
        echo "$v,$mode,$kb" >> $OUT/rust_vs_c_memory.csv
    done
done
cat $OUT/rust_vs_c_memory.csv

echo "== 4. Lines of code (without blank lines and comments) and unsafe blocks"
c_loc=$(grep -v -E '^\s*$|^\s*//|^\s*/?\*' c/dupfind.c | wc -l)
r_loc=$(grep -v -E '^\s*$|^\s*//' rust/src/main.rs | wc -l)
r_unsafe=$(grep -c -E '\bunsafe\b' rust/src/main.rs)
echo "version,lines_of_code,unsafe_blocks" > $OUT/rust_vs_c_code.csv
echo "C,$c_loc,all code" >> $OUT/rust_vs_c_code.csv
echo "Rust,$r_loc,$r_unsafe" >> $OUT/rust_vs_c_code.csv
cat $OUT/rust_vs_c_code.csv
echo "Done. Results are in $OUT/"
