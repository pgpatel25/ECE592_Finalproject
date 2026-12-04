# Extended Eventdev experiments

The previous `results/order-worker-sweep-64flows` baseline is retained byte for
byte. Each new suite requires a new output directory. Raw logs from failures,
short calibration runs, and high-latency runs are preserved. No driver settings,
CPU frequency settings, PCI bindings, hugepage reservations, or other global
machine settings are changed.

## Run order

From `reordering/`:

```sh
python3 benchmarks/research/build.py
python3 benchmarks/research/build_diagnostic.py
benchmarks/research/build/arrival --selftest
python3 benchmarks/research/extended_sweep.py --output results/new-sweep
python3 benchmarks/research/supplement.py --sweep results/new-sweep --output results/new-diagnostics
python3 benchmarks/research/controlled_suite.py --after results/new-diagnostics/completion.json --output results/new-controlled
```

Histogram self-test command: `benchmarks/research/build/arrival --selftest`.
Only one suite executes hardware workloads at a time. `--after` and the
supplement's `--sweep` gate allow them to be queued. Do not start another
hardware suite concurrently. These experiments take several hours; the
fixed-event-count sweep makes the slower backend run longer than 30 seconds.

`extended_sweep.py` tests worker counts 1/2/4/8/16 at burst 1, and burst sizes
1/4/8/16/32 at four workers, with parallel and ordered two-stage pipelines.
It is a one-factor-at-a-time design, not the full workers × bursts Cartesian
product. Four workers/burst 1 under each schedule are primary configurations
with seven paired repetitions in each measurement mode. Other cells are
exploratory single pairs by default; use `--exploratory-repetitions 7` for
seven pairs everywhere. No confidence claim is made from a single pair.

The runner verifies distinct `(socket, core)` identities against the allowed
CPU set, selects CPUs local to `/dev/dlb0`, records available resources and
keeps the producer and service core separate from workers. The chosen CPUs on
this machine are main 0, producer 1, service 4, workers 2/3/5–18, observer 19.
All are on NUMA node 0. SMT siblings are not counted as physical workers.
`--no-huge`, socket 0, 64 flow IDs, 16,384 pool objects, and two stages remain
constant throughout the one-factor sweeps. The software service core's cost
is included; DLB's reserved service CPU is idle.

A short pilot selects a common event count for both backends. Every measured
pair must have at least 30 DPDK reporting intervals on **both** backends.
Short attempts are saved, marked ineligible, and rerun with more events.
Backend order alternates within primary repetitions. The `primary` and
`eligible` fields distinguish these roles; eligibility never depends on
latency magnitude. Failed attempts are retained and the supplement separately
retries missing cells. The new `perf` counters include all child threads.
Resource exhaustion at setup is reported separately from unsupported bursts.

## Measurements

- `wall_mpps`: verified completed events / external monotonic subprocess wall
  seconds / 1e6. Includes startup and cleanup, unlike an isolated steady phase.
- `reported_mpps`: unchanged DPDK output, for comparison. Approximately-one-second
  sampling and three-decimal printing limit its resolution.
- `package0_joules`, `package1_joules`, `package_combined_joules`: independent
  top-level RAPL package domains; nested domains are not added. Energy includes
  the entire subprocess, both active and background machine work, and is not
  isolated DLB energy. No idle subtraction is performed.
- `perf.csv`: cycles, instructions, cache misses, context switches and migrations,
  with raw runtime/multiplexing fields retained. The initial permission probe
  is recorded; unavailable counters are missing rather than zero.
- `telemetry.jsonl`: five-second snapshots of supported device/queue/port xstats
  in the primary and diagnostic cases. Sampling is not an exact instantaneous
  coherent snapshot. Invalid/sentinel values must not be interpreted as occupancy.

Python/perf's observer runs on a spare physical CPU. DPDK pins its threads
explicitly. Telemetry collection has overhead; it is applied symmetrically
within compared primary configurations and documented rather than assumed free.
The primary tests are saturated synthetic pipelines, not an application workload.

## Controlled arrivals

`arrival.c` links against the same patched 25.11.2 build, not the system's
25.07 `pkg-config` installation. The build records compiler/linker arguments.
The diagnostic binary is built from a **copy** of the bundled app, with a patch
and per-source compile logs under `build/diagnostic/`.

The controlled application has two stages with explicitly equal global and
link priorities, a common 4,096-event admission limit, and common 32-entry
port enqueue/configuration limits. Per-call burst remains 1. It uses four workers and burst 1. It measures its own
instrumented saturation capacity first (three 30-second trials per backend),
then uses common offered rates of 50% of the slower observed capacity, 90% of
the slower capacity, and 90% of the faster capacity. Both backends receive the
same periodic arrival schedule, rate, and event total for a comparison.
The last rate deliberately can overload the slower backend; loss and lateness
must be inspected before comparing successful-event latency. Seven paired
repetitions at each rate/schedule are primary measurements. Two additional
pairs change link/global priorities to favor the final stage, labeled exploratory.

The per-event planned arrival is `start + floor(index * timer_hz / rate)`.
A slow producer never resets this timestamp to the eventual enqueue time.
Bounded buffering is explicit: events not admitted by the offered-window end
or when allocation fails are counted as drops. Accepted events get up to ten
seconds to drain. Conservation checks require offered = accepted + drops,
accepted = completed, no undrained events, initialized timestamps, and no
backwards time deltas. Histogram statistics are conditional on completion;
dropped events have no latency and are never silently counted as fast events.

Three latency intervals are recorded:

1. Planned arrival → final processing: includes generator lateness, producer
   enqueue waiting, first queue waiting, forwarding, and second-stage waiting.
2. First-attempt preparation → final processing: the `first_attempt` timestamp
   is the producer loop time used while preparing a new object, before the
   actual enqueue call. It includes allocation/preparation overhead and initial
   enqueue/queue waiting, but excludes earlier generator lateness. It is retained
   on retries and is not a timestamp taken after successful admission.
3. First-stage dequeue → final processing: comparable in definition to bundled
   forwarding latency, though the application and port setup differ.

All events contribute to histograms; there is no tail sampling. Histograms
use 256 subdivisions per power-of-two cycle interval, providing upper-bound
percentiles with bin error below 0.4%; means and maxima use actual cycle deltas.
Raw nonempty bins are printed as `HIST index upper_cycles e2e first_attempt forward`.
P50/P95/P99 are run-level quantiles, not averages of worker percentiles.
Timestamp initialization is checked with a magic value and explicit nonzero
fields. Invalid/backwards events cause the run to fail instead of disappearing.

The app records completed-in-window / configured seconds, all completed /
external wall time, and measurement-plus-drain wall time separately. The
30-second offered window begins after configuration and clock checks; there
is a separate discarded warmup process, but each measured process still begins
with fresh queues. These are not claimed to be steady-state-only latency stats.

## Source audit and hypotheses

See `SOURCE_AUDIT.md` for the exact local code path, priority asymmetry,
sequence allocation explanation, and ordering-result handling issue.
Cross-core timestamp checks bracket 1,000 remote `rte_rdtsc_precise()` reads
per producer/worker between main-core reads. The best round-trip offset interval
and all out-of-bracket counts are retained. This bounds offset during the check;
it is not a proof of perfect synchronization throughout all subsequent runs.
A separate ~100 ms monotonic-raw interval checks timer frequency against elapsed
wall time. Hardware nominal CPU frequency is not substituted for timer frequency.

The high-latency observations are not removed. Queue occupancy and priority
interventions can support a scheduling/backpressure explanation; they do not
identify hardware reordering as the cause of a throughput or energy gain.

After suites complete, generate a new aggregate report (never overwrite an
existing report directory):

```sh
python3 benchmarks/research/report.py --sweep results/new-sweep \
  --diagnostics results/new-diagnostics --controlled results/new-controlled \
  --output results/new-report
```

The report includes independent versus DPDK throughput, per-package joules,
paired primary confidence intervals, worker and burst plots, rate-latency
plots, and selected telemetry fields. Exploratory retry records remain separate
from the main sweep; consult `diagnostics.csv` and their raw logs for any cell
that failed the initial sweep. Failure does not become an implicit zero.

Measurement batches remain separate. The Nov 28 supplementary anchors were
collected during substantial contention and are not substituted into sweep
plots. The primary sweep cells used telemetry and exploratory cells did not;
this is a limitation of direct scaling comparisons.

The bundled perf_queue burst worker always requests 16 events per dequeue;
--worker_deq_depth changes port configuration, not this call argument. Original
burst results are retained as producer-burst/port-depth experiments. The isolated
`build_diagnostic.py --timed` build explicitly requests the selected dequeue
size (1/4/8/16/32), enlarges its local array to 33 events, and supports
`EVENTBENCH_SECONDS` for bounded runs. It stops producers/workers at the deadline;
only completed events enter throughput and forward-latency statistics. Queued
unfinished events are not latency samples. It reports deadline wall time and
wall time through worker join separately. This executable is never pooled with
the original fixed-event-count executable.

## Nov 29 isolated continuation

After observing contention on the earlier cores, the following placement is
recorded explicitly. Use a new directory name for every rerun:

```sh
export EVENTBENCH_CORES=8,9,11,14,16,18,26,27
python3 benchmarks/research/controlled_suite.py --output results/new-controlled
python3 benchmarks/research/timed_suite.py \
  --after results/new-controlled/completion.json --output results/new-timed
```

The override lists main, producer, service, workers, then observer. It validates
physical-core uniqueness and NUMA locality; it does not reserve cores against
other users. The timed suite builds its isolated binary only after the controlled
suite completes, runs short smoke checks at bursts 1 and 32, then 30-second
matched-burst trials and priority interventions. All timed cells use telemetry.
The timed sweep has one pair per burst/mode/schedule and the priority study has
two pairs per variant/schedule; these are exploratory.

`finalize.py` can wait for both suites, validate seven-pair primary/controlled
counts and baseline hashes, run a separate 16-worker clock/flow probe, and
create the report. It requires a 16-worker placement (20 CPU IDs including
main/producer/service/observer), for example 8 through 27 on this host. This
short probe is a functional clock/flow check, not a comparable performance run.
Pass `--timed results/new-timed` to include the corrected burst study.
