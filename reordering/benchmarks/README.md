# CPU software Eventdev versus DLB

Run from `reordering/`. This uses the existing Intel-patched DPDK 25.11.2
`dpdk-test-eventdev` executable for **both** backends. No installs, driver
rebinding, or global machine configuration changes are performed.

```sh
# Inspect the exact commands without using the device.
python3 benchmarks/compare_eventdev.py --output results/plan --dry-run

# Short functional check (deliberately insufficient for a conclusion).
python3 benchmarks/compare_eventdev.py --output results/smoke-new \
  --events 10000000 --warmup-events 1000000 --repetitions 1

# Main experiment; use a fresh output directory for every invocation.
python3 benchmarks/compare_eventdev.py --output results/atomic-b1 \
  --events 200000000 --repetitions 7

# Repeat to test whether batching or scheduling semantics change the outcome.
python3 benchmarks/compare_eventdev.py --output results/atomic-b32 --burst 32 --repetitions 7
python3 benchmarks/compare_eventdev.py --output results/parallel-b1 --schedule p --repetitions 7
python3 benchmarks/compare_eventdev.py --output results/ordered-b1 --schedule o --repetitions 7
```

Defaults use NUMA node 0, main CPU 0, producer CPU 1, workers 2 and 3,
and software service CPU 4. These are distinct physical cores on this host.
DLB uses `/dev/dlb0` through `dlb2_event`; software uses `event_sw0`.
Both reserve the same five-CPU budget; CPU 4 only runs a scheduler in the
software case. This measures the benefit of removing software scheduling
work. It is not an equal-number-of-busy-threads comparison. DLB still needs
CPU producer and worker threads; it offloads scheduling, not arbitrary code.
Use `--workers 2,3,5,6` to explore scaling, keeping other choices fixed.
Check topology/locality before changing CPU/socket options; the DLB device
remains device 0. Do not use SMT siblings as separate physical cores.

Both tests use two scheduling stages, 1,024 flows, a 16,384-object pool,
and explicitly equal enqueue/dequeue burst sizes. Latency instrumentation
is enabled only for latency runs. DPDK automatically enables queue priorities
for those runs; compare backends within a mode. The workload is a synthetic,
maximum-offered-load event pipeline without application payload processing.
It does not test matched arrival rates or p50/p95/p99 latency.

## Measurements and conclusions

- `forward_latency_us`: cumulative mean from the first stage's dequeue to
  processing at the final stage. Initial producer queue residence is excluded.
  It includes software forwarding and scheduling, not only hardware latency.
- `reported_mpps`: DPDK's average millions of completed events per reporting
  interval (approximately one second). Completion is detected on a periodic
  check, so short tests have substantial quantization error. Runs need at least
  five intervals to enter comparisons; preferably use 20–30 or more. Increase
  `--events` if the faster backend finishes too quickly.
- `job_package_watts`: summed RAPL package energy divided by full subprocess
  wall time. Includes initialization, measurement, drain, and cleanup, with
  roughly 100 ms polling granularity. It is **whole-job average power**, not
  steady-state power or isolated accelerator power.
- `job_package_nj_per_event`: full-job package energy divided by the verified
  completed count. Lower power alone does not imply better efficiency; examine
  energy per event and throughput together.

Only top-level CPU package energy counters are summed, across both sockets;
DRAM/core subdomains are excluded to avoid double counting. Per-package joules
are also retained in JSON. Counters are sampled every 100 ms with wrap handling
(assumes less than one full wrap between samples). Unreadable counters yield
missing values, never zero power. RAPL is not a wall-plug measurement and does
not isolate DLB consumption. Other users' work contributes to measured energy.
No idle-power subtraction is performed.

Each mode gets a discarded warmup per backend, then paired runs alternating
software-first and DLB-first. Warmup is a separate process, so each measured
process still includes startup and its early behavior. Logs must show the
expected driver, Success, exact completed event count, and actual latency
when requested. Failed runs stop the experiment; their logs remain available.
A timeout terminates the child instead of leaving it consuming CPU indefinitely.

Outputs: `metadata.json`, individual `.log` files, `runs.json`, `runs.csv`,
and `summary.json`. Output directories cannot be reused accidentally.
The summary bootstraps paired log ratios (DLB/software) across repetitions,
reporting a geometric mean ratio and approximate 95% percentile interval.
At least five eligible pairs are required. An interval below 1 means DLB
is lower; above 1 means higher; overlapping 1 means inconclusive. Lower is
better for latency/energy, **higher is better for throughput**. This interval
measures run variability, not systematic bias. Seven or more repetitions
are recommended; rerun on different occasions to check reproducibility.
Exploratory sweeps have no multiple-comparison correction; choose a primary
configuration before drawing a formal hypothesis-test conclusion.

The hypothesis "DLB lowers mean forward latency for this configuration"
is supported only if its latency interval lies below 1; an interval above 1
is evidence against it; overlap is insufficient evidence either way. No
result proves DLB is faster for every workload. Saturated backends can operate
at different achieved rates and queue occupancies. A fixed-arrival-rate custom
benchmark would be needed for a matched-load or end-to-end tail-latency claim.

For final measurements, use a quiet machine, consistent CPU frequency and
memory setup, and record background activity. Defaults use `--no-huge` to
match the current environment. Use `--hugepages` only after hugepages have
been provisioned consistently; the script does not change them. The metadata
captures CPU topology, allowed CPUs, memory configuration, initial system
load, command options, and the executable SHA-256. Raw logs capture EAL/PMD
messages. Archive the source/build and kernel-driver version with final results.

References: [DPDK test-eventdev guide](https://doc.dpdk.org/guides/tools/testeventdev.html).
The checked local implementation is in
`dlb/dpdk/dpdk-stable-25.11.2/app/test-eventdev/test_perf_common.c` and
`test_perf_queue.c`; use those for this patched version's exact behavior.

## Ordering correctness and worker sweep

```sh
python3 benchmarks/sweep_eventdev.py --output results/new-order-worker-sweep
```

This runs `order_queue` on software and DLB at 1, 2, and 4 workers before
starting any performance tests. `order_queue` checks per-flow sequence numbers
through an ordered queue followed by an atomic queue. Its Success requires
completion without sequence mismatch; a setup error or failed check stops
the sweep. Its completed count is inferred from that application check,
not parsed from per-worker counters (which this test does not print).

The current DLB kernel driver has both sequence-number groups configured for
64 entries per queue. The sweep uses **64 flows on both backends** to match
that configuration; the generic comparison script still defaults to 1,024.
An initial 1,024-flow ordering attempt failed during DLB setup with
`DLB2_ST_SEQUENCE_NUMBERS_UNAVAILABLE`. That attempt is retained separately;
it is not an observed ordering violation. No sysfs resource settings are changed.

After correctness passes, the sweep runs `perf_queue` with `p,p` and `o,o`,
each at the same worker counts, with separate throughput and latency runs.
It uses the same core pool, burst 1, two stages, and 16,384-object pool as
above. CPUs 2, 3, 5, 6 are the four workers; CPU 4 is the software scheduler.
The larger configurations extend that CPU pool, staying on node 0.

Each case has discarded pilot/calibration runs to choose a common event count
for both backends. Calibration requires at least eight approximately-one-second
reporting intervals on the faster backend. Five measured paired repetitions
follow, alternating backend order. The event count may differ across worker
counts and between latency/throughput modes; compare raw joules only within
a case, and use joules/event for comparisons across cases.
`--worker-counts 1,2,4,8`, `--repetitions 7`, and `--target-seconds 15` customize
the sweep. All benchmark processes run sequentially to avoid interference.

The root output includes `correctness.json`, `runs.json`, `runs.csv`, and
`summary.json`; subdirectories contain raw logs and calibration measurements.
Partial JSON results are saved after each run. A failed sweep remains partial
and cannot be mistaken for a completed CSV result.

Generate a figure and compact table after completion (plotting requires
Matplotlib; the benchmark itself uses only Python's standard library):

```sh
python3 benchmarks/report_sweep.py results/new-order-worker-sweep
```

`worker-sweep.svg` shows means with sample standard-deviation bars, not
confidence intervals. `summary.json` provides the paired bootstrap intervals.
`means.csv` includes total joules and average watts as well as normalized energy.
