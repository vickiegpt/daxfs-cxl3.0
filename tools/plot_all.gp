# DaxFS CXL 3.0 Benchmark Plots - Gnuplot Script
# Usage: gnuplot tools/plot_all.gp

set terminal pngcairo size 1400,900 enhanced font "sans,13" linewidth 2
set grid lc rgb "#dddddd"
set style data linespoints
set key box opaque

# ===== Figure 1: CXL Atomic Throughput Scaling =====
set output 'graphs/fig1_cxl_atomic_scaling.png'
set multiplot layout 1,2 title "DaxFS Lock-Free Operations on CXL 3.0 Shared Memory" font ",16"

# -- Left: Throughput --
set title "CXL Atomic Throughput"
set xlabel "Concurrent Threads"
set ylabel "Throughput (Mops/s)"
set xtics (1,2,4,8)
set yrange [0:*]
set key top left

$CXL_CAS_TPUT << EOD
1 0.0398
2 0.0702
4 0.0915
8 0.0944
EOD

$CXL_FA_TPUT << EOD
1 0.0881
2 0.1393
4 0.1779
8 0.1852
EOD

plot $CXL_CAS_TPUT using 1:2 with linespoints pt 7 ps 1.5 lc rgb "#e74c3c" title "CAS (lock cmpxchg)", \
     $CXL_FA_TPUT  using 1:2 with linespoints pt 5 ps 1.5 lc rgb "#3498db" title "fetch\\_add (lock xadd)"

# -- Right: Latency --
set title "CXL Atomic Latency"
set ylabel "Avg Latency (us)"
set key top left

$CXL_CAS_LAT << EOD
1 25.1
2 28.5
4 43.7
8 84.8
EOD

$CXL_FA_LAT << EOD
1 11.3
2 14.4
4 22.5
8 43.2
EOD

plot $CXL_CAS_LAT using 1:2 with linespoints pt 7 ps 1.5 lc rgb "#e74c3c" title "CAS", \
     $CXL_FA_LAT  using 1:2 with linespoints pt 5 ps 1.5 lc rgb "#3498db" title "fetch\\_add"

unset multiplot

# ===== Figure 2: CXL vs DRAM Throughput (log scale) =====
set output 'graphs/fig2_cxl_vs_dram_throughput.png'
set multiplot layout 1,2 title "CXL 3.0 vs Local DRAM: Atomic Performance" font ",16"

set title "Throughput Comparison (log scale)"
set xlabel "Threads"
set ylabel "Throughput (Mops/s)"
set logscale y
set yrange [0.01:2000]
set key top left
set format y "%.2f"

$DRAM_CAS_TPUT << EOD
1 137.1659
2 266.6827
4 145.4214
8 360.9009
EOD

$DRAM_FA_TPUT << EOD
1 72.7456
2 552.9414
4 1069.0556
8 147.9330
EOD

plot $DRAM_CAS_TPUT using 1:2 with linespoints pt 7 ps 1.5 lc rgb "#e74c3c" dt 2 title "DRAM CAS", \
     $CXL_CAS_TPUT  using 1:2 with linespoints pt 7 ps 1.5 lc rgb "#e74c3c" title "CXL CAS", \
     $DRAM_FA_TPUT  using 1:2 with linespoints pt 5 ps 1.5 lc rgb "#3498db" dt 2 title "DRAM fetch\\_add", \
     $CXL_FA_TPUT   using 1:2 with linespoints pt 5 ps 1.5 lc rgb "#3498db" title "CXL fetch\\_add"

# -- Latency comparison (log) --
set title "Latency Comparison (log scale)"
set ylabel "Avg Latency (ns)"
set yrange [1:200000]
set format y "%.0f"

$DRAM_CAS_LAT << EOD
1 7.3
2 7.5
4 27.5
8 22.2
EOD

$DRAM_FA_LAT << EOD
1 13.7
2 3.6
4 3.7
8 54.1
EOD

$CXL_CAS_LAT_NS << EOD
1 25123.1
2 28477.9
4 43700.7
8 84763.2
EOD

$CXL_FA_LAT_NS << EOD
1 11344.6
2 14356.3
4 22489.1
8 43194.6
EOD

plot $DRAM_CAS_LAT   using 1:2 with linespoints pt 7 ps 1.5 lc rgb "#e74c3c" dt 2 title "DRAM CAS", \
     $CXL_CAS_LAT_NS using 1:2 with linespoints pt 7 ps 1.5 lc rgb "#e74c3c" title "CXL CAS", \
     $DRAM_FA_LAT    using 1:2 with linespoints pt 5 ps 1.5 lc rgb "#3498db" dt 2 title "DRAM fetch\\_add", \
     $CXL_FA_LAT_NS  using 1:2 with linespoints pt 5 ps 1.5 lc rgb "#3498db" title "CXL fetch\\_add"

unset multiplot
unset logscale y
set format y "%g"

# ===== Figure 3: CXL/DRAM Slowdown Ratio =====
set output 'graphs/fig3_slowdown_ratio.png'
set title "CXL 3.0 Latency Overhead vs Local DRAM" font ",16"
set xlabel "Concurrent Threads"
set ylabel "Slowdown Ratio (CXL / DRAM)"
set xtics (1,2,4,8)
set yrange [0:*]
set key top left

$RATIO_CAS << EOD
1 3441.5
2 3797.1
4 1589.1
8 3818.2
EOD

$RATIO_FA << EOD
1 828.1
2 3987.9
4 6078.1
8 798.4
EOD

plot $RATIO_CAS using 1:2 with linespoints pt 7 ps 1.8 lc rgb "#e74c3c" lw 2.5 title "CAS (lock cmpxchg)", \
     $RATIO_FA  using 1:2 with linespoints pt 5 ps 1.8 lc rgb "#3498db" lw 2.5 title "fetch\\_add (lock xadd)"

# ===== Figure 3b: CXL Memory Latency Profile =====
set output 'graphs/fig3b_latency_profile.png'
set terminal pngcairo size 1400,900 enhanced font "sans,13" linewidth 2
set multiplot layout 1,2 title "DaxFS CXL 3.0 Memory Access Profile" font ",16"

set title "Access Latency vs Size"
set xlabel "Access Size (bytes)"
set ylabel "Latency (ns)"
set logscale x 2
set logscale y
set format x "%.0s%cB"
set yrange [1000:*]
set key top left

$READ_LAT << EOD
8 8525.6
64 8867.5
256 35531.0
1024 178856.4
4096 712853.1
65536 10781395.7
262144 45804848.8
1048576 179500993.4
EOD

$WRITE_LAT << EOD
8 104985.6
64 799447.5
256 3219749.1
1024 17248559.1
4096 72768283.1
65536 1159541293.5
262144 4631057735.8
1048576 18521168487.4
EOD

plot $READ_LAT  using 1:2 with linespoints pt 7 ps 1.5 lc rgb "#3498db" title "Read", \
     $WRITE_LAT using 1:2 with linespoints pt 5 ps 1.5 lc rgb "#e74c3c" title "Write"

set title "Read Bandwidth vs Size"
set ylabel "Bandwidth (MB/s)"
unset logscale y
set yrange [0:*]

$READ_BW << EOD
8 0.9
64 7.2
256 7.2
1024 5.7
4096 5.7
65536 6.1
262144 5.7
1048576 5.8
EOD

set label 1 "CAS uncontended: 34.0 us" at graph 0.02,0.95 font ",11" tc rgb "#888"
set label 2 "fetch\\_add uncontended: 16.7 us" at graph 0.02,0.88 font ",11" tc rgb "#888"

plot $READ_BW using 1:2 with linespoints pt 7 ps 1.5 lc rgb "#3498db" lw 2.5 title "Read BW"

unset label 1; unset label 2
unset logscale x
set format x "%g"
unset multiplot

# ===== Figure 4: Overlay Hash Insert =====
set output 'graphs/fig4_overlay_insert.png'
set multiplot layout 1,2 title "DaxFS Hash Overlay: Lock-Free Insert on CXL 3.0" font ",16"

set style fill solid 0.75 border -1
set boxwidth 0.6

set title "Insert Throughput"
set xlabel "Threads"
set ylabel "Kops/s"
set xtics ("1" 0, "2" 1, "4" 2)
set yrange [0:*]
unset key

$OVL_TPUT << EOD
0 33.3
1 0.1
2 0.1
EOD

plot $OVL_TPUT using 1:2 with boxes lc rgb "#2ecc71" title "Insert Kops/s"

set title "CAS Collisions (log scale)"
set ylabel "CAS Retries"
set logscale y
set yrange [1:*]
set format y "%.0e"

$OVL_COLL << EOD
0 1
1 3945412
2 23761708
EOD

plot $OVL_COLL using 1:2 with boxes lc rgb "#e74c3c" title "Retries"

unset multiplot
unset logscale y
set format y "%g"

# ===== Figure 5: CAS Accuracy =====
set output 'graphs/fig5_accuracy.png'
set title "Atomic Accuracy on CXL 3.0 (QEMU Simulation)" font ",16"
set xlabel "Concurrent Threads"
set ylabel "Accuracy (%)"
set xtics (1,2,4,8)
set yrange [99.9:100.05]
set key bottom left
set style fill transparent solid 0.1

$ACC_CAS << EOD
1 100.0000
2 100.0000
4 100.0000
8 99.9831
EOD

$ACC_FA << EOD
1 100.0000
2 100.0000
4 99.9675
8 99.9644
EOD

set arrow from 1,100 to 8,100 nohead lc rgb "green" dt 3 lw 1
set label "100% (ideal)" at 1.1,100.015 tc rgb "green" font ",10"

plot $ACC_CAS using 1:2 with linespoints pt 7 ps 1.8 lc rgb "#e74c3c" lw 2.5 title "CAS (lock cmpxchg)", \
     $ACC_FA  using 1:2 with linespoints pt 5 ps 1.8 lc rgb "#3498db" lw 2.5 title "fetch\\_add (lock xadd)"

unset arrow
unset label

# ===== Figure 6: Summary Dashboard =====
set output 'graphs/fig6_dashboard.png'
set terminal pngcairo size 1800,1200 enhanced font "sans,12" linewidth 2
set multiplot layout 2,3 title "DaxFS CXL 3.0 Benchmark Dashboard" font ",18"

# 1) CXL Throughput
set title "CXL Atomic Throughput"
set xlabel "Threads"; set ylabel "Mops/s"
set xtics (1,2,4,8); set yrange [0:*]; set key top left
plot $CXL_CAS_TPUT using 1:2 with linespoints pt 7 ps 1.2 lc rgb "#e74c3c" title "CAS", \
     $CXL_FA_TPUT  using 1:2 with linespoints pt 5 ps 1.2 lc rgb "#3498db" title "fetch\\_add"

# 2) CXL Latency
set title "CXL Atomic Latency"
set ylabel "Latency (us)"
plot $CXL_CAS_LAT using 1:2 with linespoints pt 7 ps 1.2 lc rgb "#e74c3c" title "CAS", \
     $CXL_FA_LAT  using 1:2 with linespoints pt 5 ps 1.2 lc rgb "#3498db" title "fetch\\_add"

# 3) Slowdown ratio
set title "CXL/DRAM Slowdown"
set ylabel "Ratio (x)"
plot $RATIO_CAS using 1:2 with linespoints pt 7 ps 1.2 lc rgb "#e74c3c" title "CAS", \
     $RATIO_FA  using 1:2 with linespoints pt 5 ps 1.2 lc rgb "#3498db" title "fetch\\_add"

# 4) CXL vs DRAM throughput
set title "1T Throughput (log)"
set xlabel ""; set ylabel "Mops/s"
set xtics ("DRAM\nCAS" 0, "CXL\nCAS" 1, "DRAM\nFA" 2, "CXL\nFA" 3)
set logscale y; set yrange [0.01:*]
set boxwidth 0.6; set style fill solid 0.8; unset key

$BAR_1T << EOD
0 137.1659
1 0.0398
2 72.7456
3 0.0881
EOD

plot $BAR_1T using 1:2 with boxes lc rgb "#2ecc71"

unset logscale y; set format y "%g"

# 5) Accuracy
set title "CAS Accuracy"
set xlabel "Threads"; set ylabel "%"
set xtics (1,2,4,8); set yrange [99.9:100.05]; set key bottom left
plot $ACC_CAS using 1:2 with linespoints pt 7 ps 1.2 lc rgb "#e74c3c" title "CAS", \
     $ACC_FA  using 1:2 with linespoints pt 5 ps 1.2 lc rgb "#3498db" title "fetch\\_add"

# 6) Overlay throughput
set title "Overlay Insert"
set ylabel "Kops/s"
set xtics ("1" 0, "2" 1, "4" 2)
set yrange [0:*]; unset key
set style fill solid 0.75
plot $OVL_TPUT using 1:2 with boxes lc rgb "#2ecc71"

unset multiplot
