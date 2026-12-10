# Tokio ordered benchmark

Software counterpart of `../reordering/dlb_bench/dlb_ordered_bench.c`.

```bash
# From the repository root; uses the existing local Rust toolchain:
/home/pgpatel/.cargo/bin/cargo build --release --manifest-path tokio_bench/Cargo.toml
./tokio_bench/target/release/tokio_bench -w 4
./tokio_bench/target/release/tokio_bench --help
```

To collect results for both benchmarks at every worker count from 1 through 16,
then graph them, run:

```bash
python3 tokio_bench/collect_benchmarks.py
python3 tokio_bench/plot_benchmarks.py tokio_bench/benchmark_results.csv
```

The collector builds both release executables, runs each once per worker count,
and updates `tokio_bench/benchmark_results.csv` with average, p95, and p99
latency and throughput. It replaces existing rows for those benchmark/worker
pairs, so rerunning does not add duplicates. DLB runs require a configured and
accessible DLB device; the machine must also allow at least 18 CPUs for the
16-worker case. Use `--skip-build` if both executables are already built, or
`--csv`, `--tokio-bin`, and `--dlb-bin` to override their paths.

The plotter writes `benchmark_comparison.png` and graphs p99 latency by default;
use `--latency average` or `--latency p95` to select another latency statistic,
or `-o path.png` to choose the output path. The CSV has these columns:
`benchmark,workers,average_latency_ns,p95_latency_ns,p99_latency_ns,throughput_events_sec`.
Use `Tokio/software` or `DLB ordered` in the `benchmark` column. For example:

```csv
benchmark,workers,average_latency_ns,p95_latency_ns,p99_latency_ns,throughput_events_sec
Tokio/software,1,12000,18000,25000,42000
DLB ordered,1,9000,14000,20000,56000
```

Include one row per benchmark and worker count; the plot displays worker counts
1 through 16.

Only release builds are used. `Cargo.lock` pins the resolved dependencies.
`libc` supplies Linux affinity and the same `CLOCK_MONOTONIC_RAW` clock as C.

| Parameter | Default | Flag |
| --- | ---: | --- |
| Events | 100000 | `-n`, `--events` |
| Worker threads | 4 | `-w`, `--workers` |
| In-flight admission window | 256 | `--window` |
| Outstanding ordered contexts | 64 | `--sequence-numbers` |
| Directed consumer queue depth | 128 | `--queue-depth` |
| Event envelope size | 16 bytes | `--payload-size 16` |
| Delivery order | Strict sequence order | `--ordering ordered` |

The C benchmark exposes only `-w`; its other parameters are constants. The
64-context default matches the device allocation reported by the baseline run;
the C program queries this value dynamically. Change `--sequence-numbers` if a
subsequent hardware run reports a different allocation. Other payload sizes and
unordered delivery are intentionally rejected to preserve the baseline contract.

The first `workers + 2` CPUs in the process's Linux affinity mask are used, just
as in C: producer first, workers next, consumer last. These are logical CPU IDs,
not necessarily distinct physical cores. Each thread runs a current-thread Tokio
runtime. There are exactly `workers` persistent worker tasks, each processing one
event at a time; no per-event task spawning or blocking thread pool is used.

A bounded Tokio channel supplies the shared FIFO input queue. A Tokio mutex
serializes only the dequeue operation, not the hash loop. Each worker reserves
an ordered context before receiving. The hash loop exactly matches C: every
eighth event takes 2048 units, others take `1 + (sequence * 17 % 16)` units, each
unit being 64 iterations of the same wrapping xorshift/multiply operations.

Workers forward their 16-byte envelopes to a bounded completion channel. A
software reorder task holds completed events in a bounded ring until the next
sequence is available, then forwards them to a separate directed consumer
channel. It returns ordered contexts after forwarding. The consumer independently
checks every sequence and workload field and returns admission credits only on
receipt. Reordering and consumption run as two async futures on the same consumer
OS thread, so software ordering does not get an extra CPU.

This mirrors the logical ordered pipeline, not DLB's internal scheduler, credit
caches, or per-worker CQ prefetching. Tokio waits suspend tasks instead of the C
benchmark's busy polling. Software queue, locking, wakeup, and reorder costs are
included in the measurements. The 16-byte size applies to event envelopes;
Tokio channel bookkeeping and separate timing arrays use additional memory.
See the [Tokio channel documentation](https://docs.rs/tokio/latest/tokio/sync/mpsc/)
for its bounded-channel and cross-runtime semantics.

Timing begins after runtime/thread setup and readiness synchronization, before
releasing the start gate. Runtime ends at receipt of the final ordered event,
excluding joins and percentile calculation. Throughput is events / runtime.
Latency starts after admission, immediately before the first input send attempt,
and ends at the ordered consumer receive; it includes channel waits, hash work,
and software reordering, but excludes waiting for admission. Average, p95, and
p99 are reported in nanoseconds, with the same nearest-rank percentile convention
as C. The out-of-order completion count uses the same timestamp inversion rule
as C; the XOR checksum permits checking workload equivalence.

There is a 60-second run timeout and a 10-second per-thread startup timeout.
Failure, ordering violations, or missing events produce a nonzero exit status.
No DLB device, driver changes, or DPDK are needed.
