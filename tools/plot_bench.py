#!/usr/bin/env python3
"""
DaxFS CXL Benchmark Plotter
Usage: python3 plot_bench.py bench_results.csv [output_dir]
"""

import sys
import os
# avoid numpy - QEMU lacks SSE4.2

import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import matplotlib.ticker as mticker

plt.rcParams.update({
    'font.size': 12,
    'axes.titlesize': 14,
    'axes.labelsize': 13,
    'xtick.labelsize': 11,
    'ytick.labelsize': 11,
    'legend.fontsize': 10,
    'figure.dpi': 150,
    'savefig.bbox': 'tight',
    'axes.grid': True,
    'grid.alpha': 0.3,
    'axes.facecolor': '#fafafa',
})


def parse_bench_file(path):
    sections = {}
    current_bench = None
    current_rows = []
    current_header = None

    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            if line.startswith('# bench='):
                if current_bench and current_rows:
                    sections[current_bench] = (current_header, current_rows)
                current_bench = line.split('=', 1)[1]
                current_rows = []
                current_header = None
            elif current_bench and not current_header:
                current_header = line.split(',')
            elif current_bench and current_header:
                current_rows.append(line.split(','))

    if current_bench and current_rows:
        sections[current_bench] = (current_header, current_rows)
    return sections


def fig1_throughput_scaling(sections, outdir):
    """CXL atomic throughput scaling with thread count."""
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(13, 5))

    # CXL-only throughput (DRAM is orders of magnitude different)
    for bench, label, color, marker in [
        ('cas', 'CAS (lock cmpxchg)', '#e74c3c', 'o'),
        ('fetchadd', 'fetch_add (lock xadd)', '#3498db', 's'),
    ]:
        if bench not in sections:
            continue
        _, rows = sections[bench]
        threads = [int(r[0]) for r in rows]
        tput = [float(r[2]) for r in rows]
        ax1.plot(threads, tput, f'{marker}-', color=color, linewidth=2.5,
                 markersize=9, label=label, markeredgecolor='white', markeredgewidth=1)

    ax1.set_xlabel('Concurrent Threads')
    ax1.set_ylabel('Throughput (Mops/s)')
    ax1.set_title('CXL 3.0 Atomic Throughput')
    ax1.set_xticks([1, 2, 4, 8])
    ax1.legend()
    ax1.set_ylim(bottom=0)

    # CXL latency scaling
    for bench, label, color, marker in [
        ('cas', 'CAS', '#e74c3c', 'o'),
        ('fetchadd', 'fetch_add', '#3498db', 's'),
    ]:
        if bench not in sections:
            continue
        _, rows = sections[bench]
        threads = [int(r[0]) for r in rows]
        lat = [float(r[3]) / 1000 for r in rows]  # convert to us
        ax2.plot(threads, lat, f'{marker}-', color=color, linewidth=2.5,
                 markersize=9, label=label, markeredgecolor='white', markeredgewidth=1)

    ax2.set_xlabel('Concurrent Threads')
    ax2.set_ylabel('Avg Latency (us)')
    ax2.set_title('CXL 3.0 Atomic Latency')
    ax2.set_xticks([1, 2, 4, 8])
    ax2.legend()
    ax2.set_ylim(bottom=0)

    fig.suptitle('DaxFS Lock-Free Operations on CXL 3.0 Shared Memory',
                 fontsize=15, fontweight='bold')
    plt.tight_layout(rect=[0, 0, 1, 0.95])
    path = os.path.join(outdir, 'fig1_cxl_atomic_scaling.png')
    fig.savefig(path)
    print(f'  Saved {path}')
    plt.close(fig)


def fig2_cxl_vs_dram(sections, outdir):
    """CXL vs DRAM comparison - log scale bar chart."""
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(14, 5.5))

    # Throughput comparison (log scale due to ~1000x gap)
    thread_counts = []
    data = {}

    for bench in ['cas', 'dram_cas', 'fetchadd', 'dram_fetchadd']:
        if bench in sections:
            _, rows = sections[bench]
            if not thread_counts:
                thread_counts = [int(r[0]) for r in rows]
            data[bench] = [float(r[2]) for r in rows]

    if not thread_counts or not data:
        return

    x = list(range(len(thread_counts)))
    w = 0.2

    colors_bars = {
        'dram_cas': ('#e74c3c', 0.45),
        'cas': ('#e74c3c', 1.0),
        'dram_fetchadd': ('#3498db', 0.45),
        'fetchadd': ('#3498db', 1.0),
    }
    labels = {
        'dram_cas': 'DRAM CAS',
        'cas': 'CXL CAS',
        'dram_fetchadd': 'DRAM fetch_add',
        'fetchadd': 'CXL fetch_add',
    }
    offsets = {'dram_cas': -1.5, 'cas': -0.5, 'dram_fetchadd': 0.5, 'fetchadd': 1.5}

    for bench, offset in offsets.items():
        if bench in data:
            c, a = colors_bars[bench]
            ax1.bar(x + offset * w, data[bench], w, label=labels[bench],
                    color=c, alpha=a, edgecolor='black', linewidth=0.5)

    ax1.set_yscale('log')
    ax1.set_xlabel('Threads')
    ax1.set_ylabel('Throughput (Mops/s, log scale)')
    ax1.set_title('Throughput: CXL vs DRAM')
    ax1.set_xticks(x)
    ax1.set_xticklabels([str(t) for t in thread_counts])
    ax1.legend(fontsize=9, ncol=2, loc='upper left')

    # Latency comparison (log scale)
    lat_data = {}
    for bench in ['cas', 'dram_cas', 'fetchadd', 'dram_fetchadd']:
        if bench in sections:
            _, rows = sections[bench]
            lat_data[bench] = [float(r[3]) for r in rows]

    for bench, offset in offsets.items():
        if bench in lat_data:
            c, a = colors_bars[bench]
            ax2.bar(x + offset * w, lat_data[bench], w, label=labels[bench],
                    color=c, alpha=a, edgecolor='black', linewidth=0.5)

    ax2.set_yscale('log')
    ax2.set_xlabel('Threads')
    ax2.set_ylabel('Avg Latency (ns, log scale)')
    ax2.set_title('Latency: CXL vs DRAM')
    ax2.set_xticks(x)
    ax2.set_xticklabels([str(t) for t in thread_counts])
    ax2.legend(fontsize=9, ncol=2, loc='upper left')

    fig.suptitle('CXL 3.0 vs Local DRAM: Atomic Operation Performance',
                 fontsize=15, fontweight='bold')
    plt.tight_layout(rect=[0, 0, 1, 0.95])
    path = os.path.join(outdir, 'fig2_cxl_vs_dram.png')
    fig.savefig(path)
    print(f'  Saved {path}')
    plt.close(fig)


def fig3_slowdown_ratio(sections, outdir):
    """CXL/DRAM slowdown ratio across thread counts."""
    fig, ax = plt.subplots(figsize=(10, 5.5))

    pairs = [
        ('cas', 'dram_cas', 'CAS (lock cmpxchg)', '#e74c3c', 'o'),
        ('fetchadd', 'dram_fetchadd', 'fetch_add (lock xadd)', '#3498db', 's'),
    ]

    for cxl_bench, dram_bench, label, color, marker in pairs:
        if cxl_bench not in sections or dram_bench not in sections:
            continue
        _, cxl_rows = sections[cxl_bench]
        _, dram_rows = sections[dram_bench]

        threads = [int(r[0]) for r in cxl_rows]
        # Latency ratio: CXL latency / DRAM latency
        ratios = []
        for cr, dr in zip(cxl_rows, dram_rows):
            cxl_lat = float(cr[3])
            dram_lat = float(dr[3])
            ratios.append(cxl_lat / dram_lat if dram_lat > 0 else 0)

        ax.plot(threads, ratios, f'{marker}-', color=color, linewidth=2.5,
                markersize=10, label=label, markeredgecolor='white', markeredgewidth=1)

        # Add value labels
        for t, r in zip(threads, ratios):
            ax.annotate(f'{r:.0f}x', xy=(t, r), fontsize=10, fontweight='bold',
                       ha='center', va='bottom', color=color,
                       xytext=(0, 8), textcoords='offset points')

    ax.set_xlabel('Concurrent Threads')
    ax.set_ylabel('Slowdown Ratio (CXL / DRAM)')
    ax.set_title('CXL 3.0 Latency Overhead vs Local DRAM')
    ax.set_xticks([1, 2, 4, 8])
    ax.legend()
    ax.set_ylim(bottom=0)
    ax.axhline(y=1, color='gray', linestyle=':', alpha=0.5, label='_nolegend_')

    plt.tight_layout()
    path = os.path.join(outdir, 'fig3_slowdown_ratio.png')
    fig.savefig(path)
    print(f'  Saved {path}')
    plt.close(fig)


def fig4_overlay_hash(sections, outdir):
    """Overlay hash table insert performance."""
    if 'overlay' not in sections:
        return

    _, rows = sections['overlay']
    threads = [int(r[0]) for r in rows]
    tput_kops = [float(r[3]) * 1000 for r in rows]  # Mops -> Kops
    lat_ms = [float(r[4]) / 1e6 for r in rows]  # ns -> ms
    collisions = [int(r[5]) for r in rows]
    load = [float(r[6]) for r in rows]

    fig, ((ax1, ax2), (ax3, ax4)) = plt.subplots(2, 2, figsize=(12, 8.5))

    # Throughput
    bars = ax1.bar(range(len(threads)), tput_kops, color='#2ecc71',
                   edgecolor='#27ae60', linewidth=1.5, alpha=0.85)
    ax1.set_xlabel('Threads')
    ax1.set_ylabel('Throughput (Kops/s)')
    ax1.set_title('Insert Throughput')
    ax1.set_xticks(range(len(threads)))
    ax1.set_xticklabels([str(t) for t in threads])
    for bar, val in zip(bars, tput_kops):
        ax1.text(bar.get_x() + bar.get_width()/2., bar.get_height(),
                f'{val:.1f}', ha='center', va='bottom', fontsize=10, fontweight='bold')

    # Latency
    bars = ax2.bar(range(len(threads)), lat_ms, color='#e67e22',
                   edgecolor='#d35400', linewidth=1.5, alpha=0.85)
    ax2.set_xlabel('Threads')
    ax2.set_ylabel('Avg Latency (ms)')
    ax2.set_title('Insert Latency')
    ax2.set_xticks(range(len(threads)))
    ax2.set_xticklabels([str(t) for t in threads])

    # Collisions (log scale)
    bars = ax3.bar(range(len(threads)), [max(c, 1) for c in collisions],
                   color='#e74c3c', edgecolor='#c0392b', linewidth=1.5, alpha=0.85)
    ax3.set_xlabel('Threads')
    ax3.set_ylabel('CAS Retries')
    ax3.set_title('Hash Collision CAS Retries')
    ax3.set_xticks(range(len(threads)))
    ax3.set_xticklabels([str(t) for t in threads])
    ax3.set_yscale('log')
    for bar, val in zip(bars, collisions):
        ax3.text(bar.get_x() + bar.get_width()/2., bar.get_height(),
                f'{val:,}', ha='center', va='bottom', fontsize=9)

    # Load factor
    bars = ax4.bar(range(len(threads)), load, color='#9b59b6',
                   edgecolor='#8e44ad', linewidth=1.5, alpha=0.85)
    ax4.set_xlabel('Threads')
    ax4.set_ylabel('Load Factor (%)')
    ax4.set_title('Hash Table Utilization')
    ax4.set_xticks(range(len(threads)))
    ax4.set_xticklabels([str(t) for t in threads])
    ax4.set_ylim(0, max(load) * 1.3)

    fig.suptitle('DaxFS Hash Overlay: Lock-Free Insert on CXL 3.0',
                 fontsize=14, fontweight='bold')
    plt.tight_layout(rect=[0, 0, 1, 0.96])
    path = os.path.join(outdir, 'fig4_overlay_performance.png')
    fig.savefig(path)
    print(f'  Saved {path}')
    plt.close(fig)


def fig5_accuracy(sections, outdir):
    """CAS accuracy under contention on CXL memory."""
    fig, ax = plt.subplots(figsize=(10, 5.5))

    for bench, label, color, marker in [
        ('cas', 'CAS (lock cmpxchg)', '#e74c3c', 'o'),
        ('fetchadd', 'fetch_add (lock xadd)', '#3498db', 's'),
    ]:
        if bench not in sections:
            continue
        _, rows = sections[bench]
        threads = [int(r[0]) for r in rows]
        # accuracy_pct is the last column for both
        acc = [float(r[-1]) for r in rows]
        ax.plot(threads, acc, f'{marker}-', color=color, linewidth=2.5,
                markersize=10, label=label, markeredgecolor='white', markeredgewidth=1)

        for t, a in zip(threads, acc):
            ax.annotate(f'{a:.2f}%', xy=(t, a), fontsize=9,
                       ha='center', va='top', color=color,
                       xytext=(0, -12), textcoords='offset points')

    ax.set_xlabel('Concurrent Threads')
    ax.set_ylabel('Accuracy (%)')
    ax.set_title('Atomic Operation Accuracy on CXL 3.0 (QEMU Simulation)')
    ax.set_xticks([1, 2, 4, 8])
    ax.set_ylim(99.9, 100.05)
    ax.legend()

    ax.axhline(y=100, color='green', linestyle='--', alpha=0.5, linewidth=1)
    ax.annotate('100% (ideal)', xy=(1, 100.01), fontsize=9, color='green', alpha=0.7)

    plt.tight_layout()
    path = os.path.join(outdir, 'fig5_accuracy.png')
    fig.savefig(path)
    print(f'  Saved {path}')
    plt.close(fig)


def fig6_dashboard(sections, outdir):
    """Single comprehensive dashboard."""
    fig = plt.figure(figsize=(16, 10))

    # 1) CXL throughput scaling
    ax1 = fig.add_subplot(2, 3, 1)
    for bench, label, color in [('cas', 'CAS', '#e74c3c'), ('fetchadd', 'fetch_add', '#3498db')]:
        if bench in sections:
            _, rows = sections[bench]
            t = [int(r[0]) for r in rows]
            v = [float(r[2]) for r in rows]
            ax1.plot(t, v, 'o-', color=color, linewidth=2, markersize=7, label=label)
    ax1.set_xlabel('Threads'); ax1.set_ylabel('Mops/s')
    ax1.set_title('CXL Atomic Throughput'); ax1.legend(fontsize=9)
    ax1.set_ylim(bottom=0); ax1.set_xticks([1,2,4,8])

    # 2) CXL latency scaling
    ax2 = fig.add_subplot(2, 3, 2)
    for bench, label, color in [('cas', 'CAS', '#e74c3c'), ('fetchadd', 'fetch_add', '#3498db')]:
        if bench in sections:
            _, rows = sections[bench]
            t = [int(r[0]) for r in rows]
            v = [float(r[3])/1000 for r in rows]
            ax2.plot(t, v, 's-', color=color, linewidth=2, markersize=7, label=label)
    ax2.set_xlabel('Threads'); ax2.set_ylabel('Latency (us)')
    ax2.set_title('CXL Atomic Latency'); ax2.legend(fontsize=9)
    ax2.set_ylim(bottom=0); ax2.set_xticks([1,2,4,8])

    # 3) CXL vs DRAM ratio
    ax3 = fig.add_subplot(2, 3, 3)
    for cxl, dram, label, color in [
        ('cas', 'dram_cas', 'CAS', '#e74c3c'),
        ('fetchadd', 'dram_fetchadd', 'fetch_add', '#3498db'),
    ]:
        if cxl in sections and dram in sections:
            _, cr = sections[cxl]; _, dr = sections[dram]
            t = [int(r[0]) for r in cr]
            ratios = [float(c[3])/float(d[3]) for c, d in zip(cr, dr)]
            ax3.plot(t, ratios, 'o-', color=color, linewidth=2, markersize=7, label=label)
    ax3.set_xlabel('Threads'); ax3.set_ylabel('Slowdown (x)')
    ax3.set_title('CXL/DRAM Latency Ratio'); ax3.legend(fontsize=9)
    ax3.set_ylim(bottom=0); ax3.set_xticks([1,2,4,8])

    # 4) Overlay insert
    ax4 = fig.add_subplot(2, 3, 4)
    if 'overlay' in sections:
        _, rows = sections['overlay']
        t = [int(r[0]) for r in rows]
        v = [float(r[3])*1000 for r in rows]
        ax4.bar(range(len(t)), v, color='#2ecc71', edgecolor='#27ae60')
        ax4.set_xticks(range(len(t))); ax4.set_xticklabels([str(x) for x in t])
    ax4.set_xlabel('Threads'); ax4.set_ylabel('Kops/s')
    ax4.set_title('Overlay Insert Tput')

    # 5) Accuracy
    ax5 = fig.add_subplot(2, 3, 5)
    for bench, label, color in [('cas', 'CAS', '#e74c3c'), ('fetchadd', 'fetch_add', '#3498db')]:
        if bench in sections:
            _, rows = sections[bench]
            t = [int(r[0]) for r in rows]
            a = [float(r[-1]) for r in rows]
            ax5.plot(t, a, 'o-', color=color, linewidth=2, markersize=7, label=label)
    ax5.set_xlabel('Threads'); ax5.set_ylabel('Accuracy (%)')
    ax5.set_title('CAS Accuracy (QEMU)'); ax5.legend(fontsize=9)
    ax5.set_ylim(99.9, 100.05); ax5.set_xticks([1,2,4,8])

    # 6) CXL vs DRAM throughput comparison
    ax6 = fig.add_subplot(2, 3, 6)
    benchmarks = ['DRAM\nCAS', 'CXL\nCAS', 'DRAM\nfetch_add', 'CXL\nfetch_add']
    # Use 1-thread values
    vals = []
    colors_list = []
    for bench, color in [('dram_cas','#e74c3c'), ('cas','#e74c3c'),
                         ('dram_fetchadd','#3498db'), ('fetchadd','#3498db')]:
        if bench in sections:
            _, rows = sections[bench]
            vals.append(float(rows[0][2]))
        else:
            vals.append(0)
        colors_list.append(color)
    alphas = [0.4, 1.0, 0.4, 1.0]
    for i, (v, c, a) in enumerate(zip(vals, colors_list, alphas)):
        ax6.bar(i, v, color=c, alpha=a, edgecolor='black', linewidth=0.5)
    ax6.set_xticks(range(len(benchmarks))); ax6.set_xticklabels(benchmarks, fontsize=9)
    ax6.set_ylabel('Mops/s'); ax6.set_title('1-Thread Throughput')
    ax6.set_yscale('log')

    fig.suptitle('DaxFS CXL 3.0 Benchmark Dashboard',
                 fontsize=16, fontweight='bold')
    plt.tight_layout(rect=[0, 0, 1, 0.96])
    path = os.path.join(outdir, 'fig6_dashboard.png')
    fig.savefig(path)
    print(f'  Saved {path}')
    plt.close(fig)


def main():
    if len(sys.argv) < 2:
        print(f'Usage: {sys.argv[0]} <bench_results.csv> [output_dir]')
        sys.exit(1)

    csv_path = sys.argv[1]
    outdir = sys.argv[2] if len(sys.argv) > 2 else os.path.dirname(csv_path) or '.'
    os.makedirs(outdir, exist_ok=True)

    print(f'Parsing {csv_path}...')
    sections = parse_bench_file(csv_path)
    print(f'  Found benchmarks: {", ".join(sections.keys())}')

    print('Generating graphs...')
    fig1_throughput_scaling(sections, outdir)
    fig2_cxl_vs_dram(sections, outdir)
    fig3_slowdown_ratio(sections, outdir)
    fig4_overlay_hash(sections, outdir)
    fig5_accuracy(sections, outdir)
    fig6_dashboard(sections, outdir)
    print('Done!')


if __name__ == '__main__':
    main()
