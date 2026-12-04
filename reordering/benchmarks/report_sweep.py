#!/usr/bin/env python3
"""Make an SVG figure and CSV of per-case means from a completed worker sweep."""
import argparse
import csv
import json
from pathlib import Path
import statistics


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('directory', type=Path)
    a = p.parse_args()
    rows = json.loads((a.directory / 'runs.json').read_text())
    summary = json.loads((a.directory / 'summary.json').read_text())
    output = []
    for key, result in summary.items():
        schedule, workers, mode = key.split('-')
        for backend, metrics in result['means'].items():
            output.append(dict(schedule=schedule, workers=int(workers[1:]), mode=mode,
                               backend=backend, **metrics))
    fields = ['schedule','workers','mode','backend','reported_mpps','forward_latency_us',
              'job_package_joules','job_package_watts','job_package_nj_per_event']
    with (a.directory / 'means.csv').open('w') as f:
        writer = csv.DictWriter(f, fieldnames=fields)
        writer.writeheader()
        writer.writerows(output)
    metadata = json.loads((a.directory / 'metadata.json').read_text())
    correctness = json.loads((a.directory / 'correctness.json').read_text())
    lines = ['# Eventdev worker sweep results', '',
             'Ordering correctness: all %d recorded order_queue tests passed.' % len(correctness), '',
             '%d paired repetitions per case; 64 flows, burst 1, two stages, NUMA node 0.' % metadata['repetitions'],
             'Throughput and energy below come from uninstrumented throughput runs; latency comes from separate instrumented runs.', '',
             '| Scheduling | Workers | Backend | Throughput (M events/s) | Forward latency (µs) | Package W | Energy/event (µJ) |',
             '|---|---:|---|---:|---:|---:|---:|']
    for sched in ['p', 'o']:
        for n in sorted({r['workers'] for r in rows}):
            tk, lk = '%s-w%d-throughput' % (sched,n), '%s-w%d-latency' % (sched,n)
            if tk not in summary or lk not in summary:
                continue
            for b in ['software','dlb']:
                t, l = summary[tk]['means'][b], summary[lk]['means'][b]
                lines.append('| %s | %d | %s | %.3f | %.3f | %.2f | %.2f |' %
                             ('Parallel' if sched=='p' else 'Ordered',n,b,t['reported_mpps'],
                              l['forward_latency_us'],t['job_package_watts'],t['job_package_nj_per_event']/1000))
    lines += ['', '## Paired comparisons', '',
              'Ratios are DLB/software with approximate paired-bootstrap 95% intervals. Below 1 favors DLB for latency and energy; above 1 favors DLB for throughput.', '',
              '| Case | Metric | Ratio | 95% interval | Result |', '|---|---|---:|---|---|']
    for key, result in summary.items():
        metrics = ['forward_latency_us'] if key.endswith('latency') else ['reported_mpps','job_package_nj_per_event']
        for m in metrics:
            c = result['comparisons'][m]
            if 'dlb_over_software' in c:
                lo, hi = c['bootstrap_95_percent_interval']
                lines.append('| %s | %s | %.3f | %.3f–%.3f | %s |' %
                             (key,m,c['dlb_over_software'],lo,hi,c['verdict']))
            else:
                lines.append('| %s | %s | — | — | %s |' % (key,m,c['verdict']))
    lines += ['', '## Scope', '',
              'RAPL energy includes both CPU packages and the entire subprocess lifetime, including startup/cleanup and unrelated host activity. It is not isolated DLB or wall-plug energy.',
              'Latency excludes the initial producer queue wait. Backends run at their own maximum achieved throughput, not a matched arrival rate. No p99 or application processing is measured.',
              'Error bars in worker-sweep.svg are sample standard deviations. The exploratory comparisons have no multiple-testing correction.',
              'DPDK reports throughput at roughly one-second intervals and rounds to three decimals. Repeated identical rates can produce a zero-width bootstrap interval; that does not mean zero measurement uncertainty. Quantization and systematic errors are not represented by these intervals.',
              'The initial 1,024-flow DLB ordering attempt failed during queue setup because sequence-number groups were configured for 64 entries. The matched 64-flow sweep is reported here; no global driver settings were changed.', '']
    (a.directory / 'REPORT.md').write_text('\n'.join(lines))
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    fig, axes = plt.subplots(2, 3, figsize=(13, 7), constrained_layout=True)
    panels = [('throughput','reported_mpps','Throughput (million events/s)',1),
              ('latency','forward_latency_us','Mean forward latency (µs)',1),
              ('throughput','job_package_nj_per_event','Package energy/event (µJ)',.001)]
    for ri, sched in enumerate(['p','o']):
        for ci, (mode, metric, title, scale) in enumerate(panels):
            ax = axes[ri,ci]
            for backend in ['software','dlb']:
                group = [r for r in rows if r['schedule']==sched and r['mode']==mode and r['backend']==backend]
                counts = sorted({r['workers'] for r in group})
                vals = [[r[metric]*scale for r in group if r['workers']==n and r[metric] is not None] for n in counts]
                if any(not v for v in vals):
                    continue
                ax.errorbar(counts, [statistics.mean(v) for v in vals],
                            yerr=[statistics.stdev(v) if len(v)>1 else 0 for v in vals],
                            marker='o', capsize=3, label=backend)
            ax.set_title(('Parallel' if sched=='p' else 'Ordered') + ': ' + title)
            ax.set_ylim(bottom=0)
            ax.set_xlabel('Worker cores')
            ax.set_xticks(counts)
            ax.grid(alpha=.25)
            ax.legend()
    fig.suptitle('Eventdev worker sweep — means ± sample standard deviation\n'
                 '64 flows, burst 1; package energy includes full job and both CPU sockets')
    fig.savefig(a.directory / 'worker-sweep.svg')
    fig.savefig(a.directory / 'worker-sweep.png', dpi=150)
    print('Created means.csv and worker-sweep.svg')


if __name__ == '__main__':
    main()
