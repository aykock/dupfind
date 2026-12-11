#!/bin/bash
D=${1:-/tmp/g}
T=${2:-50}
OUT=results
mkdir -p $OUT

./c/dupfind -s "$T" -t 4 "$D" | awk 'NF==3 {print $2, $3}' > $OUT/pairs_dupfind.txt
ssdeep -r -d "$D" | awk '{print $1, $3}' > $OUT/pairs_ssdeep.txt

score() {
    awk -v tool="$2" '
    function fam(p,   a, n) { n = split(p, a, "/"); return substr(a[n], 1, 6) }
    function key(x, y) { return x < y ? x " " y : y " " x }
    NR == FNR {
        type = ($3 == "copy") ? "copy" : "edit" $4
        truth[key($1, $2)] = type
        total[type]++
        next
    }
    {
        reported++
        if (fam($1) == fam($2)) correct++
        k = key($1, $2)
        if (k in truth) found[truth[k]]++
    }
    END {
        split("copy edit1 edit5 edit20", types, " ")
        line = tool
        for (i = 1; i <= 4; i++)
            line = line sprintf(",%.1f", 100 * found[types[i]] / total[types[i]])
        line = line sprintf(",%.1f,%d", reported ? 100 * correct / reported : 0, reported)
        print line
    }' "$D.truth" "$1"
}

echo "tool,copy,edit1,edit5,edit20,precision,reported" > $OUT/accuracy.csv
score $OUT/pairs_dupfind.txt "dupfind" >> $OUT/accuracy.csv
score $OUT/pairs_ssdeep.txt "ssdeep" >> $OUT/accuracy.csv
awk -F, '{printf "%-9s %6s %6s %6s %7s %10s %9s\n", $1, $2, $3, $4, $5, $6, $7}' $OUT/accuracy.csv
