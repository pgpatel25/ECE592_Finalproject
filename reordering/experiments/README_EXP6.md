# EXP6 — DLB Reorder Buffer Workload Isolation

EXP6 tests whether a synthetic workload in one DLB 2.0 scheduling domain changes the latency, throughput, or backpressure of a constant-work probe in another domain on the same device. Variable completion times can leave gaps in an ordered queue's completed prefix. A shift in probe performance can establish an association with the tested workload and scheduling mode. It cannot identify a shared reorder-buffer entry, arbitration mechanism, or confidentiality channel. A null result applies to the tested configurations and load.

## Workloads

Each workload has its own producer, two pinned worker threads, and one sink. In hardware mode each thread owns its port. Each workload has its own scheduling domain, two load-balanced queues, four load-balanced ports, 512 load-balanced credits, 128 directed credits, an 8-entry CQ per port, 16 event-state entries per port, and one reserved 64-position sequence-number slot. The code uses an ordered or unordered input queue and an atomic result flow, following EXP0–EXP5. Workers forward their results and the sink releases received events. The probe always uses ordered scheduling and constant compute. The two-worker synthetic victim models parallel execution and ordered result delivery in a Tokio-inspired application.

| Condition | Victim input | Work units per event |
| --- | --- | --- |
| `idle` | Ordered queue provisioned, zero events | 0 |
| `normal` | Ordered | 16 |
| `variable` | Ordered | 121 for event IDs divisible by 8, 1 for all others |
| `unordered` | Unordered | Same deterministic pattern as `variable` |

Normal and variable workloads do equal total arithmetic iterations per eight-event block. The unordered victim reserves a slot in its domain to keep domain-level allocation comparable. Its input queue consumes zero sequence numbers. Both active workloads use the same event count, start gate, and nominal enqueue period. A rejected enqueue is retried before offering the next event, so actual arrivals can lag the nominal schedule. Conditions rotate across trials.

The separate-device control uses the same software and resource requests with each domain on a different DLB. The software-only control uses the same producer, compute, and sink threads with atomic publication and completion bookkeeping and an outstanding cap of 64 per workload. It requires no DLB access. Its ordered sink consumes in event-ID order, and its unordered sink follows completion tickets. Software retry counts describe that outstanding cap.

## Build and run

Run from `~/ECE592_Finalproject/reordering` with the existing libdlb build and GCC.

```bash
gcc -std=c11 -O2 -Wall -Wextra -Werror -pthread -I dlb/libdlb \
  experiments/exp6_rob_isolation.c dlb/libdlb/libdlb.a -lrt \
  -o /tmp/exp6_rob_isolation

cpus=0,1,2,3,4,5,6,7
out=$(mktemp -d /tmp/dlb-exp6.XXXXXX)
/tmp/exp6_rob_isolation sw sw "$cpus" 10 8192 64 5000 0 "$out/software"
```

Use CPUs assigned to this experiment. The list gives producer, worker 1, worker 2, and sink for the probe, then the same four roles for the victim. Check physical core, SMT, and NUMA placement and keep affinity fixed across corresponding controls. The following commands require explicit approval and access to the selected DLB devices and resources. Use device 0 for the separate-device control only if it is also allocated to the experiment.

```bash
/tmp/exp6_rob_isolation 1 1 "$cpus" 10 8192 64 5000 0 "$out/shared"
/tmp/exp6_rob_isolation 1 0 "$cpus" 10 8192 64 5000 0 "$out/separate"
```

Arguments after the device pair and CPU list are trials (1–100), events per active workload (8–65,536, multiple of 8), iterations per work unit (1–10,000), nominal period in ns (0–1,000,000, with 0 allowing immediate offers), sequence-number group (0 or 1), and output prefix. The nominal schedule is limited to five seconds. A trial has up to five additional seconds for progress and draining. Hardware setup requires the selected group to already be configured for 64 positions and have sufficient free slots. Setup failure aborts the run. The benchmark detaches its handles and destroys only domains it created via `dlb_reset_sched_domain`. It never resets the device or changes driver configuration.

Plot a run with Python 3 and Matplotlib.

```bash
python3 analysis/plot_exp6_isolation.py "$out/software"
```

## Expected output and limitations

Each run writes `PREFIX_raw.csv` with one row per requested event of each active workload and `PREFIX_summary.csv` with a row per trial, condition, and workload. Paths must be new. A clean complete trial reports PASS, full sample counts, zero missing or duplicate events, and zero ordering errors on ordered inputs. The idle lane has no latency samples. A datapath failure stops the suite and records the partial trial with FAIL status. Setup errors are reported to stderr. The plot shows probe latency ECDFs and per-trial p99 points for both latency metrics.

All timestamps use `CLOCK_MONOTONIC_RAW` in nanoseconds, following EXP5. Enqueue time is sampled immediately before the successful enqueue call, so a concurrent dequeue cannot precede that timestamp. Worker and sink timestamps are sampled after receive. Queue latency measures enqueue to worker dequeue, and end-to-end latency measures enqueue to sink dequeue. Neither includes waiting before the successful enqueue attempt. Raw nominal offer timestamps expose that delay. Throughput is completed samples divided by elapsed time from the first successful enqueue to the last sink dequeue. Per-trial p95 and p99 use nearest rank. Timestamps are neither TSC ticks nor CPU cycles.

The summary records retry and empty-poll counts, CPU assignments and observed CPUs at startup, DLB resource settings, and overlap between each workload's first enqueue and last delivery. Inspect overlap alongside percentiles because differing completion rates can leave a trial tail with only one workload active. Polling, thread placement, NUMA, shared memory, and downstream atomic scheduling can affect results. The software control has a different queueing implementation. Evaluate trial-to-trial variation and compare the ordered-variable and unordered-variable conditions across controls before attributing a difference to DLB scheduling. The hardware path requires on-device validation.
