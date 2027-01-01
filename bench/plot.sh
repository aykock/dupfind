#!/bin/bash
OUT=results
cd $OUT

gnuplot <<'GP'
set terminal pngcairo size 800,500 font "Sans,11"
set datafile separator ","
set key autotitle columnhead
set grid ytics
set style fill solid 0.8 border -1
set boxwidth 0.6

set output "tools.png"
set title "Exact duplicates: dupfind vs other tools (warm cache)"
set ylabel "time (s)"
set yrange [0:*]
set xrange [-0.6:3.6]
plot "tools.csv" using 0:2:3:xtic(1) with boxerrorbars lc rgb "#4878d0" notitle

set output "io.png"
set title "read, mmap and io_uring, 1 thread" noenhanced
set key outside bottom center horizontal
set xrange [-0.6:2.6]
set style data histogram
set style histogram errorbars gap 2 lw 1
plot "< paste -d, io_cold.csv io_warm.csv" using 2:3:xtic(1) title "cold cache" lc rgb "#4878d0", \
     ""                                    using 11:12      title "warm cache" lc rgb "#ee854a"

set output "threads.png"
set style data linespoints
set title "Thread scaling"
set xlabel "threads"
set ylabel "speedup over 1 thread"
set xrange [0.8:8.5]
set yrange [0:*]
set xtics (1, 2, 4, 8)
set key inside top left vertical
stats "threads_exact.csv" using 2 nooutput name "E"
stats "threads_sim.csv" using 2 nooutput name "S"
e1 = system("awk -F, 'NR==2{print $2}' threads_exact.csv")
s1 = system("awk -F, 'NR==2{print $2}' threads_sim.csv")
plot "threads_exact.csv" using 1:(e1/$2) lw 2 pt 7 lc rgb "#4878d0" title "exact duplicates", \
     "threads_sim.csv"   using 1:(s1/$2) lw 2 pt 7 lc rgb "#ee854a" title "similarity (-s)", \
     x lc rgb "#999999" dt 2 title "ideal"

set output "lsh.png"
set title "Similarity search: LSH vs comparing all pairs"
set xlabel "number of files"
set ylabel "time (s)"
set autoscale x
set xtics auto
set yrange [0:*]
plot "lsh.csv" using 1:2 lw 2 pt 7 lc rgb "#4878d0" title "LSH", \
     ""        using 1:3 lw 2 pt 7 lc rgb "#ee854a" title "all pairs (-a)"

set output "accuracy.png"
set key noautotitle
set title "Recall by edit type (pairs found / known pairs)"
set xlabel ""
set ylabel "recall (%)"
set yrange [0:105]
set style data histogram
set style histogram clustered gap 2
set key top right
set xrange [-0.6:3.6]
set xtics ("exact copy" 0, "1 edit" 1, "5 edits" 2, "20 edits" 3)
plot "< awk -F, 'NR>1{for(i=2;i<=5;i++) v[i,NR]=$i} END{for(i=2;i<=5;i++) print v[i,2] \",\" v[i,3]}' accuracy.csv" \
         using 1 title "dupfind" lc rgb "#4878d0", \
     "" using 2 title "ssdeep" lc rgb "#ee854a"
GP
ls *.png
