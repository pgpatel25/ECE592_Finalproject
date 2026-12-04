#!/usr/bin/env python3
"""Paired DPDK software/DLB experiments; standard library only."""
import argparse
import csv
import hashlib
import json
import math
import os
from pathlib import Path
import random
import re
import statistics
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
ANSI = re.compile(r'\x1b\[[0-9;]*[a-zA-Z]')


def parse_log(text, backend, mode, count):
    text = ANSI.sub('', text)
    expected = 'event_sw' if backend == 'software' else 'dlb2_event'
    driver = re.search(r'driver\s*:\s*(\S+)', text)
    if not driver or driver[1] != expected:
        raise ValueError('Unexpected/missing driver')
    if not re.search(r'Result:\s*Success', text):
        raise ValueError('Application did not report Success')
    if mode == 'correctness':
        # The patched application's main ignores test_result's return value.
        # Success alone is insufficient: reject the ordering test's error paths.
        if re.search(r'seqn mismatch|invalid queue|deadlock|error:', text, re.IGNORECASE):
            raise ValueError('Ordering error despite application Success banner')
        return dict(completed=count, samples=0, reported_mpps=None, forward_latency_us=None)
    completed = sum(int(x, 16) for x in re.findall(r'Worker \d+ packets:\s*([0-9a-fA-F]+)', text))
    if completed != count:
        raise ValueError('Completed count differs from requested count: %d' % completed)
    rates = re.findall(r'([\d.]+) mpps avg ([\d.]+) mpps', text)
    latency = re.findall(r'avg fwd latency ([\d.]+) us', text)
    if not rates or (mode == 'latency' and not latency):
        raise ValueError('Missing throughput/latency measurement')
    return dict(completed=completed, samples=len(rates),
                reported_mpps=float(rates[-1][1]),
                forward_latency_us=float(latency[-1]) if latency else None)


class Energy:
    """Only package domains: never add nested DRAM/core counters to packages."""
    def __init__(self):
        self.zones = []
        self.error = None
        for p in sorted(Path('/sys/class/powercap').glob('intel-rapl:*')):
            if p.name.count(':') != 1:
                continue
            try:
                name = (p / 'name').read_text().strip()
                if name.startswith('package-'):
                    self.zones.append((p, name, int((p / 'max_energy_range_uj').read_text())))
            except OSError as e:
                self.error = str(e)
        self.total = {name: 0 for _, name, _ in self.zones}
        self.prev = None
        self.sample()

    def sample(self):
        try:
            current = [int((p / 'energy_uj').read_text()) for p, _, _ in self.zones]
            if self.prev is not None:
                for (_, name, limit), old, new in zip(self.zones, self.prev, current):
                    self.total[name] += (new - old) % limit
            self.prev = current
        except OSError as e:
            self.error = str(e)

    def joules(self):
        return None if self.error or not self.zones else {k: v / 1e6 for k, v in self.total.items()}


def command(a, backend, mode, count):
    cores = [a.main, a.producer] + a.workers + [a.service]
    cmd = [str(a.binary), '-l', ','.join(map(str, cores)), '--main-lcore', str(a.main),
           '--no-pci', '--file-prefix=eventbench_%d' % os.getpid(),
           '--vdev=' + ('event_sw0' if backend == 'software' else 'dlb2_event')]
    # The service CPU is reserved in both configurations, but only SW needs to poll it.
    if backend == 'software':
        cmd += ['-S', str(a.service)]
    if not a.hugepages:
        cmd += ['--no-huge']
    cmd += ['--', '--test=' + ('order_queue' if mode == 'correctness' else 'perf_queue'), '--dev=0', '--socket_id=' + str(a.socket),
            '--plcores=' + str(a.producer), '--wlcores=' + ','.join(map(str, a.workers)),
            '--stlist=' + ','.join([a.schedule] * 2), '--nb_pkts=' + str(count),
            '--nb_flows=' + str(a.flows), '--pool_sz=' + str(a.pool),
            '--prod_enq_burst_sz=' + str(a.burst), '--worker_deq_depth=' + str(a.burst)]
    if mode == 'latency':
        cmd += ['--fwd_latency']
    return cmd


def run(a, backend, mode, rep, warmup=False):
    count = a.warmup_events if warmup else a.events
    cmd = command(a, backend, mode, count)
    tag = '%s-%s-%s' % (mode, backend, 'warmup' if warmup else rep)
    log = a.output / (tag + '.log')
    energy = Energy()
    start = time.monotonic()
    with log.open('w') as f:
        proc = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT)
        try:
            while proc.poll() is None:
                time.sleep(0.1)
                energy.sample()
                if time.monotonic() - start > a.timeout:
                    raise TimeoutError('Run exceeded timeout')
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
    energy.sample()
    elapsed = time.monotonic() - start
    row = dict(backend=backend, mode=mode, repetition=rep, command=cmd, log=str(log),
               wall_seconds=elapsed, returncode=proc.returncode)
    if proc.returncode:
        raise RuntimeError('Benchmark failed; inspect ' + str(log))
    row.update(parse_log(log.read_text(), backend, mode, count))
    packages = energy.joules()
    row['package_joules'] = packages
    row['job_package_joules'] = sum(packages.values()) if packages else None
    row['power_error'] = energy.error
    row['job_package_watts'] = sum(packages.values()) / elapsed if packages else None
    row['job_package_nj_per_event'] = sum(packages.values()) * 1e9 / count if packages else None
    row['job_events_per_second'] = count / elapsed
    print('%s: latency=%s us, throughput=%s M events/s, package W=%s' %
          (tag, row['forward_latency_us'], row['reported_mpps'], row['job_package_watts']), flush=True)
    return row


def compare(rows, mode, metric, seed=42):
    pairs = {}
    for r in rows:
        if r['mode'] == mode:
            pairs.setdefault(r['repetition'], {})[r['backend']] = r
    ratios = []
    for pair in pairs.values():
        if set(pair) != {'software', 'dlb'}:
            continue
        sw, hw = pair['software'], pair['dlb']
        if min(sw['samples'], hw['samples']) < 5:
            continue
        if sw[metric] and hw[metric] is not None:
            ratios.append(hw[metric] / sw[metric])
    if len(ratios) < 5:
        return dict(verdict='inconclusive: need at least 5 pairs with >=5 reporting intervals each', pairs=len(ratios))
    rng = random.Random(seed)
    logs = [math.log(x) for x in ratios]
    boot = sorted(math.exp(statistics.mean(rng.choices(logs, k=len(logs)))) for _ in range(10000))
    lo, hi = boot[250], boot[9749]
    return dict(pairs=len(ratios), dlb_over_software=math.exp(statistics.mean(logs)),
                bootstrap_95_percent_interval=[lo, hi],
                verdict='DLB lower' if hi < 1 else 'DLB higher' if lo > 1 else 'inconclusive')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--binary', type=Path, default=ROOT / 'dlb/dpdk/dpdk-stable-25.11.2/build/app/dpdk-test-eventdev')
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--events', type=int, default=200000000)
    p.add_argument('--warmup-events', type=int, default=10000000)
    p.add_argument('--repetitions', type=int, default=5)
    p.add_argument('--main', type=int, default=0)
    p.add_argument('--producer', type=int, default=1)
    p.add_argument('--workers', type=lambda s: list(map(int, s.split(','))), default=[2, 3])
    p.add_argument('--service', type=int, default=4)
    p.add_argument('--socket', type=int, default=0)
    p.add_argument('--schedule', choices=['a', 'p', 'o'], default='a')
    p.add_argument('--flows', type=int, default=1024)
    p.add_argument('--pool', type=int, default=16384)
    p.add_argument('--burst', type=int, choices=[1, 4, 8, 16, 32], default=1)
    p.add_argument('--timeout', type=float, default=300)
    p.add_argument('--hugepages', action='store_true')
    p.add_argument('--dry-run', action='store_true')
    a = p.parse_args()
    cores = [a.main, a.producer, a.service] + a.workers
    if len(set(cores)) != len(cores) or not set(cores) <= os.sched_getaffinity(0):
        p.error('Cores must be distinct and within process CPU affinity')
    if min(a.events, a.warmup_events, a.repetitions, a.flows, a.pool, a.timeout) <= 0:
        p.error('Counts and timeout must be positive')
    if a.dry_run:
        for mode in ['latency', 'throughput']:
            for backend in ['software', 'dlb']:
                print(json.dumps(command(a, backend, mode, a.events)))
        return
    a.output.mkdir(parents=True, exist_ok=False)
    metadata = dict(options={k: str(v) if isinstance(v, Path) else v for k, v in vars(a).items()},
                    binary_sha256=hashlib.sha256(a.binary.read_bytes()).hexdigest(),
                    uname=list(os.uname()), affinity=sorted(os.sched_getaffinity(0)),
                    lscpu=subprocess.check_output(['lscpu'], text=True),
                    meminfo=Path('/proc/meminfo').read_text(),
                    loadavg=Path('/proc/loadavg').read_text())
    (a.output / 'metadata.json').write_text(json.dumps(metadata, indent=2))
    rows = []
    for mode in ['latency', 'throughput']:
        for backend in ['software', 'dlb']:
            run(a, backend, mode, -1, warmup=True)
        for rep in range(a.repetitions):
            for backend in (['software', 'dlb'] if rep % 2 == 0 else ['dlb', 'software']):
                rows.append(run(a, backend, mode, rep))
                (a.output / 'runs.json').write_text(json.dumps(rows, indent=2))
    metrics = ['forward_latency_us', 'reported_mpps', 'job_package_watts', 'job_package_nj_per_event']
    summary = {mode: {m: compare(rows, mode, m) for m in metrics
                     if m != 'forward_latency_us' or mode == 'latency'}
               for mode in ['latency', 'throughput']}
    (a.output / 'summary.json').write_text(json.dumps(summary, indent=2))
    with (a.output / 'runs.csv').open('w') as f:
        fields = [k for k in rows[0] if k not in ['command', 'package_joules']]
        writer = csv.DictWriter(f, fieldnames=fields, extrasaction='ignore')
        writer.writeheader()
        writer.writerows(rows)
    print(json.dumps(summary, indent=2))


if __name__ == '__main__':
    main()
