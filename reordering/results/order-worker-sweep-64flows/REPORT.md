# Eventdev worker sweep results

Ordering correctness: all 6 recorded order_queue tests passed.

5 paired repetitions per case; 64 flows, burst 1, two stages, NUMA node 0.
Throughput and energy below come from uninstrumented throughput runs; latency comes from separate instrumented runs.

| Scheduling | Workers | Backend | Throughput (M events/s) | Forward latency (µs) | Package W | Energy/event (µJ) |
|---|---:|---|---:|---:|---:|---:|
| Parallel | 1 | software | 0.659 | 0.864 | 221.78 | 337.36 |
| Parallel | 1 | dlb | 0.821 | 1.766 | 220.80 | 273.71 |
| Parallel | 2 | software | 1.000 | 1.071 | 223.16 | 223.62 |
| Parallel | 2 | dlb | 1.600 | 37.504 | 222.90 | 142.41 |
| Parallel | 4 | software | 1.496 | 1.411 | 225.78 | 151.32 |
| Parallel | 4 | dlb | 3.200 | 600.122 | 225.57 | 72.05 |
| Ordered | 1 | software | 0.621 | 0.891 | 221.49 | 357.66 |
| Ordered | 1 | dlb | 0.821 | 1.770 | 220.33 | 273.07 |
| Ordered | 2 | software | 1.013 | 1.154 | 223.33 | 220.95 |
| Ordered | 2 | dlb | 1.600 | 24.750 | 222.80 | 142.33 |
| Ordered | 4 | software | 1.417 | 1.593 | 226.10 | 159.98 |
| Ordered | 4 | dlb | 3.200 | 149.957 | 225.90 | 72.16 |

## Paired comparisons

Ratios are DLB/software with approximate paired-bootstrap 95% intervals. Below 1 favors DLB for latency and energy; above 1 favors DLB for throughput.

| Case | Metric | Ratio | 95% interval | Result |
|---|---|---:|---|---|
| p-w1-throughput | reported_mpps | 1.246 | 1.231–1.276 | DLB higher |
| p-w1-throughput | job_package_nj_per_event | 0.812 | 0.789–0.826 | DLB lower |
| p-w1-latency | forward_latency_us | 2.048 | 1.923–2.157 | DLB higher |
| p-w2-throughput | reported_mpps | 1.600 | 1.600–1.600 | DLB higher |
| p-w2-throughput | job_package_nj_per_event | 0.637 | 0.636–0.638 | DLB lower |
| p-w2-latency | forward_latency_us | 30.473 | 20.691–48.528 | DLB higher |
| p-w4-throughput | reported_mpps | 2.139 | 2.100–2.179 | DLB higher |
| p-w4-throughput | job_package_nj_per_event | 0.476 | 0.466–0.487 | DLB lower |
| p-w4-latency | forward_latency_us | 166.698 | 45.615–609.196 | DLB higher |
| o-w1-throughput | reported_mpps | 1.322 | 1.307–1.353 | DLB higher |
| o-w1-throughput | job_package_nj_per_event | 0.764 | 0.749–0.773 | DLB lower |
| o-w1-latency | forward_latency_us | 1.990 | 1.879–2.090 | DLB higher |
| o-w2-throughput | reported_mpps | 1.579 | 1.539–1.600 | DLB higher |
| o-w2-throughput | job_package_nj_per_event | 0.644 | 0.636–0.659 | DLB lower |
| o-w2-latency | forward_latency_us | 19.961 | 14.810–28.520 | DLB higher |
| o-w4-throughput | reported_mpps | 2.259 | 2.219–2.301 | DLB higher |
| o-w4-throughput | job_package_nj_per_event | 0.451 | 0.443–0.459 | DLB lower |
| o-w4-latency | forward_latency_us | 79.478 | 50.483–138.286 | DLB higher |

## Scope

RAPL energy includes both CPU packages and the entire subprocess lifetime, including startup/cleanup and unrelated host activity. It is not isolated DLB or wall-plug energy.
Latency excludes the initial producer queue wait. Backends run at their own maximum achieved throughput, not a matched arrival rate. No p99 or application processing is measured.
Error bars in worker-sweep.svg are sample standard deviations. The exploratory comparisons have no multiple-testing correction.
DPDK reports throughput at roughly one-second intervals and rounds to three decimals. Repeated identical rates can produce a zero-width bootstrap interval; that does not mean zero measurement uncertainty. Quantization and systematic errors are not represented by these intervals.
The initial 1,024-flow DLB ordering attempt failed during queue setup because sequence-number groups were configured for 64 entries. The matched 64-flow sweep is reported here; no global driver settings were changed.
