#!/usr/bin/env python3
"""Gate parallel/ordered worker sweeps on order_queue correctness."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import statistics
import subprocess
from types import SimpleNamespace
from compare_eventdev import ROOT, run, compare


def save(path, obj):
    path.write_text(json.dumps(obj, indent=2))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--worker-counts', default='1,2,4')
    p.add_argument('--repetitions', type=int, default=5)
    p.add_argument('--target-seconds', type=int, default=8)
    args = p.parse_args()
    counts = [int(x) for x in args.worker_counts.split(',')]
    pool = [2, 3] + list(range(5, 28))
    if not counts or min(counts) < 1 or max(counts) > len(pool) or args.repetitions < 1 or args.target_seconds < 5:
        p.error('Invalid worker counts, repetitions, or target duration (minimum 5 seconds)')
    cpus = [0, 1, 4] + pool[:max(counts)]
    if not set(cpus) <= os.sched_getaffinity(0):
        p.error('Required NUMA-0 CPUs are outside process affinity')
    args.output.mkdir(parents=True, exist_ok=False)
    a = SimpleNamespace(binary=ROOT / 'dlb/dpdk/dpdk-stable-25.11.2/build/app/dpdk-test-eventdev',
                        main=0, producer=1, service=4, socket=0, hugepages=False,
                        flows=64, pool=16384, burst=1, timeout=300,
                        events=1000000, warmup_events=2000000, schedule='o')
    save(args.output / 'metadata.json', dict(binary=str(a.binary),
         sha256=hashlib.sha256(a.binary.read_bytes()).hexdigest(), uname=list(os.uname()),
         lscpu=subprocess.check_output(['lscpu'], text=True),
         meminfo=Path('/proc/meminfo').read_text(), loadavg=Path('/proc/loadavg').read_text(),
         dlb_driver_version=Path('/sys/class/dlb2/dlb0/device/driver_ver').read_text().strip(),
         dlb_sequence_groups={p.name:p.read_text().strip() for p in Path('/sys/class/dlb2/dlb0/device/sequence_numbers').iterdir()},
         worker_counts=counts, repetitions=args.repetitions, target_seconds=args.target_seconds,
         configuration={k: str(v) if isinstance(v, Path) else v for k,v in vars(a).items()}))
    correctness = []
    for n in counts:
        a.workers = pool[:n]
        a.output = args.output / ('correctness-w%d' % n)
        a.output.mkdir()
        for backend in ['software', 'dlb']:
            row = run(a, backend, 'correctness', 0)
            row.update(workers=n, passed=True, count_basis='order_queue Success after outstanding count reaches zero')
            correctness.append(row)
            save(args.output / 'correctness.json', correctness)
    rows = []
    summary = {}
    for schedule in ['p', 'o']:
        a.schedule = schedule
        for n in counts:
            a.workers = pool[:n]
            a.output = args.output / ('%s-w%d' % (schedule, n))
            a.output.mkdir()
            for mode in ['throughput', 'latency']:
                print('CONFIG schedule=%s workers=%d mode=%s' % (schedule, n, mode), flush=True)
                pilots = [run(a, b, mode, -1, warmup=True) for b in ['software', 'dlb']]
                # Reporting interval quantization underestimates fast pilot rate.
                # Double this estimate, then verify with full discarded trials.
                a.events = max(10000000, int(max(r['reported_mpps'] for r in pilots) * 1e6 * args.target_seconds * 2))
                for attempt in range(5):
                    checks = [run(a, b, mode, 'calibration%d' % attempt) for b in ['software', 'dlb']]
                    save(a.output / ('%s-calibration%d.json' % (mode, attempt)), checks)
                    if min(r['samples'] for r in checks) >= args.target_seconds:
                        break
                    a.events *= 2
                else:
                    raise RuntimeError('Could not calibrate sufficient duration')
                for rep in range(args.repetitions):
                    for backend in (['software', 'dlb'] if rep % 2 == 0 else ['dlb', 'software']):
                        row = run(a, backend, mode, rep)
                        row.update(schedule=schedule, workers=n, worker_cpus=a.workers[:],
                                   loadavg=Path('/proc/loadavg').read_text())
                        rows.append(row)
                        save(args.output / 'runs.json', rows)
                group = [r for r in rows if r['schedule'] == schedule and r['workers'] == n and r['mode'] == mode]
                metrics = ['reported_mpps', 'job_package_joules', 'job_package_watts', 'job_package_nj_per_event']
                if mode == 'latency':
                    metrics.append('forward_latency_us')
                summary['%s-w%d-%s' % (schedule,n,mode)] = {
                    'comparisons': {m: compare(group, mode, m) for m in metrics},
                    'means': {b: {m: statistics.mean(r[m] for r in group if r['backend']==b and r[m] is not None)
                                      if any(r[m] is not None for r in group if r['backend']==b) else None
                                 for m in metrics} for b in ['software','dlb']}}
                save(args.output / 'summary.json', summary)
    with (args.output / 'runs.csv').open('w') as f:
        fields = [k for k in rows[0] if k not in ['command','package_joules','worker_cpus']]
        writer = csv.DictWriter(f, fieldnames=fields, extrasaction='ignore')
        writer.writeheader()
        writer.writerows(rows)
    print('COMPLETE: ' + str(args.output), flush=True)


if __name__ == '__main__':
    main()
