#!/bin/bash
D=${1:-/tmp/simdemo}
rm -rf "$D"; mkdir -p "$D"
seq 1 20000 > "$D/a.txt"
cp "$D/a.txt" "$D/copy.txt"
sed '10000i HELLO CS350, this line was added' "$D/a.txt" > "$D/one_line_added.txt"
awk 'NR%1000==0{print "changed " NR; next}{print}' "$D/a.txt" > "$D/20_lines_changed.txt"
awk 'NR>15000{print "rewritten " NR; next}{print}' "$D/a.txt" > "$D/last_quarter_rewritten.txt"
awk 'NR%10==0{print "changed " NR; next}{print}' "$D/a.txt" > "$D/every_10th_line_changed.txt"
seq 30000 50000 > "$D/unrelated.txt"
echo "Test files created in $D"
