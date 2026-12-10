# Investigating Timing Side Channels in Intel’s Dynamic Load Balancer Reorder Buffer

ECE 592 final project · Ian Ongwacho and Preet Patel · December 2026

[Final report (PDF)](ECE_592_Final_Project.pdf) · [Architecture diagrams (PDF)](reordering/architecture/DLB_microarchitecture_reconstruction.pdf)

Intel’s Dynamic Load Balancer (DLB) can distribute events to CPU workers and restore submission order when those workers finish out of order. This project asks what happens when the oldest event is slow. How much later work can proceed? When do ordering slots become available again? Can one workload affect the timing another workload observes?

The authors studied these questions with C microbenchmarks on Artemisia, a dual-socket Intel Xeon Gold 5420+ system running RHEL 9.8 with two DLB 2.0 devices. The reconstruction describes behavior observable through Intel’s `libdlb` interface. The physical layout and timing of the internal reorder circuitry remain unknown. [Experimental environment](reordering/documentation/experimental_environment.txt)

## Experiments and findings

| Experiment | What the measurements showed | Evidence |
| --- | --- | --- |
| EXP0 · Order recovery | Workers completed event 2 before event 1. The consumer received 1, then 2. | [Two-event trace](reordering/results/reorder_hello_world.txt) |
| EXP1–2 · Capacity and partitioning | With 64 sequence positions configured per queue, submission of a 65th event succeeded, but workers could receive only 64 while the oldest event was held. A second ordered queue completed all 65 of its events while the first remained blocked. | [Capacity](reordering/figures_polished/exp1_capacity.png) · [Independent progress](reordering/figures_polished/exp2_independent_progress.png) |
| EXP3–4 · Reclamation and reuse | At saturation, completing the oldest 8 consecutive events made room for exactly 8 new worker receptions. The same relationship held for prefixes of 1, 16, and 32. Slots became reusable before the downstream consumer received or released results. All 2,400 measured sliding-window advances matched their expected size. | [Prefix reclamation](reordering/figures_polished/exp3_prefix_reclamation.png) · [Sliding window](reordering/figures_polished/exp4_sliding_window.png) |
| EXP5 · Recovery and delivery | After the forwarding call returned, the median time to receive a previously blocked event was **0.768–0.790 µs**. Receiving the last result of a 64-event prefix took about **10.2 µs** with single-event reads. Both intervals include software overhead. | [Scheduling recovery](reordering/figures_polished/exp5_scheduling_recovery.png) · [Delivery latency](reordering/figures_polished/exp5_delivery_latency.png) |
| EXP6 · Domain isolation | Across 1,720,320 delivered events, the rate-controlled software, shared-device, and separate-device runs yielded no reliable evidence of a cross-domain timing channel. On the shared device, the monitored pipeline’s median latency ranged from 3.205 to 3.215 µs across peer workloads. | [Measurements and plots](reordering/results/exp6/) |
| EXP7 · Fixed-work mitigation | Over 655,360 events, variable synthetic work produced a similar timing gap between two public input classes in software, unordered DLB, and ordered DLB. Giving each class equal work in ordered mode reduced the absolute median end-to-end class gap from **2,920 ns to 3.5 ns (99.88%)** at an offered load of about 200,000 events/s. | [Class differences by trial](reordering/results/exp7/all_modes_mitigation.png) · [Trial summaries](reordering/results/exp7/all_modes_summary.csv) |
| EXP8 · Two-process timing | In a separate two-process experiment on a shared device, timing distinguished four selected synthetic workload classes with 99.70% accuracy on held-out trials. Attribution to a specific hardware component and recovery of private data remain unproven. | [Report, §11](ECE_592_Final_Project.pdf#page=13) · [Recorded results](reordering/dlb_security/results/) |

## Reproduce the figures from saved data

From the repository root, use Python 3 with NumPy, pandas, and Matplotlib to regenerate the EXP1–5 figures. This reads the checked-in DLB measurements and requires no device access.

```bash
python3 reordering/analysis/generate_figures_polished.py --output /tmp/ece592-figures
```

The output includes PNG and PDF plots, a CSV of the statistics behind each series, and notes on how to read the error bars. The same artifacts are available in [the figure directory](reordering/figures_polished/).

## Run the software benchmark

The companion Rust benchmark uses Tokio workers and a software reorder queue to run the same ordered workload as the C DLB benchmark. It runs on Linux with a Rust toolchain supporting edition 2024. The four-worker example needs six logical CPUs available to the process (one producer, four workers, and one consumer).

```bash
cargo run --release --locked --manifest-path tokio_bench/Cargo.toml -- -w 4
```

The benchmark checks delivery order and reports throughput and latency. The repository includes measurements for 1–16 workers and instructions for running the paired hardware comparison. [Tokio benchmark guide](tokio_bench/README.md) · [Worker-sweep data](tokio_bench/benchmark_results.csv) · [Comparison plot](tokio_bench/figures/benchmark_comparison.png)

## Hardware experiments and supporting code

- **Report experiments.** The [EXP0 example](reordering/reorder_hello_world.c) demonstrates ordered delivery. The [EXP1–7 C sources](reordering/experiments/) implement the capacity, reuse, timing, and isolation measurements. Native hardware runs use GCC, pthreads, Intel’s [libdlb](reordering/dlb/libdlb/), and access to a configured DLB device through the `dlb2` driver. EXP0–5 used device 1 with 64 sequence numbers per ordered queue.
- **Timing studies.** The [EXP6 guide](reordering/experiments/README_EXP6.md) and [EXP7 guide](reordering/experiments/README_EXP7.md) document build commands, CPU placement, software-only modes, hardware requirements, and CSV fields. The [analysis scripts](reordering/analysis/) generate plots from the recorded runs.
- **Performance comparisons.** The [native ordered benchmark](reordering/dlb_bench/) pairs with Tokio. The [DPDK Eventdev suite](reordering/benchmarks/README.md) compares software scheduling with DLB and includes [extended performance experiments](reordering/benchmarks/research/README.md). These are companion benchmarks. EXP6 and EXP7 use their own C software controls.
