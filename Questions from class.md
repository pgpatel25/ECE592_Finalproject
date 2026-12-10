# Class Q&A: Investigating Timing Side Channels in Intel's Dynamic Load Balancer Reorder Buffer

**Course:** ECE 592 — Microarchitecture Reverse Engineering & Security (North Carolina State University)  
**Authors:** Ian Ongwacho and Preet Patel  
**Date:** December 2026  
**References:** [Final project report](ECE_592_Final_Project.pdf), [December 1 progress slides](reordering/docs/main.tex), and the project records linked in each answer  

---

## 1. Reorder Buffer State, Partitioning, and Capacity

### 1. How does a per-queue ordering state work?
*Asked by: Rohith Sivakumar*

In our ordered pipeline, producers submit events to one input queue. DLB assigns a logical order and distributes eligible events to worker consumer queues. Workers can finish out of order. When they forward results, an earlier unresolved event holds up delivery of later results from that input queue. In EXP0, the workers completed event 2 first, and the consumer still received 1 followed by 2. [Two-event trace](reordering/results/reorder_hello_world.txt) · [Report, Fig. 5](ECE_592_Final_Project.pdf#page=4)

**Acceptance and scheduling have different limits.** With the oldest event held, EXP1 accepted a 65th submission, but worker reception stopped at 64. The unordered control received all 65 under the same resource profile. The DLB1 dataset contains 72 passing trials. The separate unsuffixed CSV records an attempt that failed during setup, before any event was submitted. [DLB1 trials](reordering/results/exp1_rob_capacity_dlb1.csv) · [Setup attempt](reordering/results/exp1_rob_capacity.csv)

In the report’s model, `H` is the oldest outstanding position, `T` is the next assignable position, and `W` is the window size. Occupancy is `T − H`. A worker can receive another ordered event when occupancy is below `W` and other resources are available. At saturation, advancing the head by `K` frees `K` logical positions. In EXP3, completed prefixes of 1, 8, 16, and 32 produced exactly that many new worker receptions. A separate control observed the 65th reception while downstream receives and releases were both zero. In EXP4, all 2,400 measured sliding advances matched their stride. In EXP5, the median interval from the forwarding call’s return to software receiving a previously blocked event ranged from **0.768 to 0.790 µs** across configurations. This includes polling and software overhead. The internal retirement cycle remains unknown. [EXP3 phases](reordering/results/exp3_rob_reclamation_dlb1.csv) · [EXP4 trials](reordering/results/exp4_rob_wraparound_dlb1.csv) · [EXP5 statistics](reordering/results/exp5_rob_retirement_summary.csv)

---

### 2. How did you recover the partitioning structure?
*Asked by: Classmate (Intel DLB — Ian)*

We obtained the group geometry from the driver and tested queue independence experimentally. On DLB1, sysfs showed two groups configured for 64 sequence numbers per queue, each with 16 available slots. The driver documents 1,024 logical positions per group. [Environment capture](reordering/documentation/experimental_environment.txt) · [Driver interface](reordering/dlb/driver/dlb2/sysfs-driver-dlb2)

In EXP2, two ordered inputs shared one scheduling domain and had separate worker and result paths. With A’s oldest event held, A received 64, forwarded 63, and delivered zero. B forwarded and delivered all 65. When both heads were held, the combined window reached 128 positions. This happened with slots reserved from the same group and with one slot reserved from each group. **The mixed-group records mark each queue’s actual group as unknown.** The measurements establish independent logical windows. Their physical storage layout remains unknown. [EXP2 records](reordering/results/exp2_rob_partitioning_dlb1.csv) · [Allocation and occupancy checks](reordering/experiments/exp2_rob_partitioning.c) · [Report, §5.1](ECE_592_Final_Project.pdf#page=5)

---

### 3. With two independent partitions, would a third process stall until a partition was available?
*Asked by: Manas Thumma*

**A third process can use another slot in either group.** At the recorded 64-position setting, DLB1 had 32 ordered-queue slots across its two groups. A third process can obtain a domain and queue if all the resources it requests are available, including compatible slots, ports, credits, and history entries. A failed allocation is reported during setup. EXP2 tested two queues in one domain. It did not measure a three-process allocation. [Resource snapshot](reordering/documentation/experimental_environment.txt) · [Driver allocation rules](reordering/dlb/driver/dlb2/sysfs-driver-dlb2)

The application’s requests matter in practice. For example, one instance of our native ordered benchmark requests 4,096 directed credits on DLB 2.0, the full per-device supply. Counting free queue slots alone would overestimate how many copies of that program can run together on one device. [Native benchmark](reordering/dlb_bench/dlb_ordered_bench.c) · [DLB 2.0 resource definitions](reordering/dlb/driver/dlb2/base/dlb2_hw_types.h)

---

### 4. Did you verify if 64 positions is the physical limit?
*Asked by: Classmate*

**We verified 64 as the configured per-queue scheduling limit.** In the held-head tests, workloads of 63, 64, 65, and 128 events yielded 63, 64, 64, and 64 worker receptions before recovery. The unordered control yielded 63, 64, 65, and 128. Both resource profiles showed the same boundary. The two groups provide 2,048 documented logical sequence positions in total. Physical SRAM capacity and counter widths were outside the measurements. [EXP1 figure statistics](reordering/figures_polished/figure_statistics.csv) · [Driver interface](reordering/dlb/driver/dlb2/sysfs-driver-dlb2) · [Report, §4.2](ECE_592_Final_Project.pdf#page=4)

---

### 5. Did you attempt to configure the capacity?
*Asked by: Marwan*

**We requested a larger queue allocation in the initial DPDK test. We left the device-wide group settings in place.** The initial DPDK ordering test requested 1,024 flows. In this test, the flow count also sets the requested number of ordered sequences. Queue creation returned `DLB2_ST_SEQUENCE_NUMBERS_UNAVAILABLE`. Both groups were configured for 64, and the kernel-driver-backed DPDK virtual device skips automatic group resizing. We then ran the matched sweep with 64 flows. [Failed run](reordering/results/order-worker-sweep/correctness-w1/correctness-dlb-0.log) · [DPDK source audit](reordering/benchmarks/research/SOURCE_AUDIT.md) · [Completed sweep](reordering/results/order-worker-sweep-64flows/REPORT.md)

---

### 6. Were you able to extend the 64-event limit? What was the limiting factor there and how can we increase it?
*Asked by: Bevan Jebanesan Noble Anbunesan*

**We did not extend the measured 64-event window.** A larger window requires a compatible group configuration and a matching queue request. The supplied physical-function driver accepts 64, 128, 256, 512, or 1,024 positions per queue. A group has 1,024 positions total, so changing from 64 to 128 trades 16 queue slots for 8. At 1,024 there is one slot. An administrator can select the larger size through the physical function’s per-group sysfs setting, then the application can request that size for its ordered queue. The driver checks that the selected group has no occupied slots and that its full allocation is available to the physical function before changing its size. These larger settings are documented capabilities. Our results establish behavior at 64. [Driver size and availability checks](reordering/dlb/driver/dlb2/base/dlb2_resource.c#L7266) · [Configuration interface](reordering/dlb/driver/dlb2/sysfs-driver-dlb2) · [Recorded setting](reordering/documentation/experimental_environment.txt)

---

### 7. What is the maximum number of workers the DLB can handle?
*Asked by: Kevin Chen*

**The device has 64 load-balanced ports. Our largest measured worker count was 16.** DLB1 reported 16 load-balanced ports in each of four classes of service, plus 64 directed ports. Our native benchmark uses one load-balanced port per worker and two directed ports for the producer and consumer. With sufficient free resources and CPUs, 64 is the port-based upper bound for that design. [Driver limits](reordering/dlb/driver/dlb2/base/dlb2_hw_types.h) · [Resource capture](reordering/documentation/experimental_environment.txt) · [Native benchmark](reordering/dlb_bench/dlb_ordered_bench.c)

The paired Rust/Tokio and C/DLB sweep recorded every integer worker count from 1 through 16. Its collector requires an ordering pass from each program before saving metrics. The separate DPDK diagnostic used 1, 2, 4, 8, and 16 workers. [Paired results](tokio_bench/benchmark_results.csv) · [Collector](tokio_bench/collect_benchmarks.py) · [DPDK diagnostic records](reordering/results/research-20261128-diagnostics/runs.json)

---

## 2. Platform, Device Discovery, and Background

### 8. Which machine did you use?
*Asked by: Classmate*

We used **Artemisia** at NC State, a dual-socket Intel Xeon Gold 5420+ (Sapphire Rapids) server. It had 28 physical cores per socket, 56 total, and 112 logical CPUs, of which 111 were online. The recorded system ran RHEL 9.8, kernel `6.17.8-1.el9.elrepo.x86_64`, and GCC 11.5.0. It had two Intel DLB 2.0 devices, one per NUMA node. The Xeon Gold 6438Y+ in the bundled ISCA 2025 artifact describes the other authors’ testbed. [Artemisia capture](reordering/documentation/experimental_environment.txt) · [Report, §3.3](ECE_592_Final_Project.pdf#page=3) · [ISCA artifact](reordering/ISCA-2025-DLB/README.md)

---

### 9. How do you know what devices in our lab have DLB and how did you verify that?
*Asked by: Vishwarudhresh*

**Artemisia is the lab machine we can verify from the saved records.** Its PCI inventory lists Intel device ID `8086:2710` at `0000:78:00.0` and `0000:f5:00.0`, both bound to `dlb2`. The first is on NUMA node 0 and the second on node 1. The capture also shows the loaded module and DLB1’s sequence-number settings. Section 3.3 leaves the installed driver version unverified for the report experiments. A separate November 28 benchmark capture records driver version 8.14.0 for the node-0 device. [Environment capture](reordering/documentation/experimental_environment.txt) · [Node-0 benchmark metadata](reordering/results/research-20261128-environment/hardware.json) · [Report, §3.3](ECE_592_Final_Project.pdf#page=3)

For another lab host, check its PCI inventory and bound driver, the account’s access to the corresponding device node, and whether a hardware-backed job completes. The partner guide gives permission-check instructions for `/dev/dlb0`. The completed DLB0 Eventdev runs and DLB1 native trials provide evidence of actual device use on Artemisia. [Partner setup guide](reordering/docs/Intel_DLB_2_0_Partner_Setup_Steps_1-5.pdf) · [DLB0 sweep](reordering/results/order-worker-sweep-64flows/REPORT.md) · [DLB1 trials](reordering/results/exp1_rob_capacity_dlb1.csv)

---

### 10. Why is the DLB partitioned? How much performance does the DLB add to a CPU? How long has it been a feature?
*Asked by: Classmate*

**Partitioning.** A sequence-number group divides a fixed supply of ordering positions among queues. Deeper per-queue windows leave room for fewer queues. EXP2 shows the practical benefit of separate windows for progress. Queue B completed work while queue A’s oldest event was still outstanding. Scheduling domains serve a different purpose by allocating queues, ports, credits, and other resources to pipelines. [Driver interface](reordering/dlb/driver/dlb2/sysfs-driver-dlb2) · [EXP2 results](reordering/results/exp2_rob_partitioning_dlb1.csv)

**Performance depends on the workload and metric.** These are separate comparisons on Artemisia.

| Benchmark | Measured result |
| --- | --- |
| Four-worker parallel DPDK, seven eligible repetitions per backend | DLB versus software averaged **3.39 vs. 1.54 million events/s** by wall time, about **2.2×** the throughput. Combined CPU-package energy averaged **66.46 vs. 145.84 µJ/event**, about 54% lower. Package energy includes other host activity. [Saturated runs](reordering/results/research-20261128-sweep/runs.csv) |
| Four-worker ordered DPDK, 64 flows, five repetitions per backend | DLB versus software averaged **3.200 vs. 1.417 million events/s** using the application-reported rate, and **72.16 vs. 159.98 µJ/event** of package energy. [Ordered sweep](reordering/results/order-worker-sweep-64flows/REPORT.md) |
| EXP7 synthetic pipeline, about 200,000 offered events/s | The median of the 20 trial end-to-end medians was **3.415 µs** in C software, **5.092 µs** on unordered DLB, **5.178 µs** on ordered DLB, and **3.915 µs** on fixed-work ordered DLB. [Trial summaries](reordering/results/exp7/all_modes_summary.csv) |
| Paired Tokio/software and C/DLB ordered sweep | Across one run per worker count, Tokio peaked at **142,911 events/s at 14 workers** and DLB at **145,490 at 11**. DLB recorded **18,180 at 8** and **36,325 at 16**. With one observation per setting, the sweep gives no measure of repeatability. [Worker-sweep CSV](tokio_bench/benchmark_results.csv) · [Collection method](tokio_bench/README.md) |

Intel reported **up to 96% lower latency** at the same throughput for a particular Istio ingress gateway comparison. Our application benchmarks above measured different workloads. [Intel product brief](https://cdrdv2-public.intel.com/793345/optimize-network-performance-better-business-results-pb.pdf#page=3)

**History.** Intel documented built-in DLB on 4th Gen Xeon Scalable processors in January 2023, nearly four years before the December 2026 report. The bundled software guide records an initial software release in April 2021, a DLB 2.0 beta in October 2021, and a production candidate in June 2022. These dates describe different milestones. [Intel’s January 2023 technology guide](https://builders.intel.com/solutionslibrary/intel-dynamic-load-balancer-intel-dlb-high-precision-network-rate-limiting-with-intel-dlb-technology-guide/1000) · [Software guide revision history](reordering/dlb/docs/DLB_SW_User_Guide.pdf)

---

## 3. Performance & Latency Diagnostics

### 11. Where did the huge ~1,400 µs saturated forward latency come from?
*Asked by: Ian and Preet (regarding Preet's progress slide)*

**1,395.42 µs was the mean of seven run-level forwarding-latency measurements in the saturated four-worker parallel DPDK benchmark.** The corresponding software mean was 1.42 µs. The DLB runs varied from 42.486 to 2,146.621 µs. This comparison used parallel scheduling and a timer that starts on first-stage dequeue and ends at last-stage processing. Waiting in the first queue is excluded. [Primary runs](reordering/results/research-20261128-sweep/runs.csv) · [Source audit](reordering/benchmarks/research/SOURCE_AUDIT.md)

The leading explanation is **where backlog accumulated relative to that timer**. Enabling forwarding latency also turned on queue priority. Software supported the requested global queue priority, while DLB supported priority on individual port links and the test assigned equal link priorities. Telemetry sampled approximately 3,900 events waiting in software’s first stage and 7,669 in DLB’s second stage. The configured in-flight limits also differed, 4,096 for software and 8,192 for DLB. These snapshots explain how the measurement could diverge but do not establish a sole cause. [DPDK source and telemetry audit](reordering/benchmarks/research/SOURCE_AUDIT.md)

**The priority-off comparison was incomplete.** The software log reached about 1,655 µs, then timed out after 900 seconds and reported failure. The DLB log ended near 7.19 µs and reported success. The completed matched-rate experiment provides a firmer comparison. At 700,667 offered events/s, seven runs per backend averaged **1.49 µs for DLB and 1.88 µs for software**, from scheduled arrival to completion, with zero drops. [Software timeout](reordering/results/research-20261128-diagnostics/p-global-off-software/capture.json) · [Software log](reordering/results/research-20261128-diagnostics/p-global-off-software/stdout.log) · [DLB log](reordering/results/research-20261128-diagnostics/p-global-off-dlb/stdout.log) · [Matched-rate results](reordering/results/research-20261129-controlled/runs.csv)

---

### 12. What kind of application are you planning to use for your testing?
*Asked by: HongChan Lee (asked during the Dec 1 progress presentation)*

The December 1 slides proposed application-level validation. The December 9 report evaluated **controlled synthetic pipelines**. EXP6 compared a constant-work pipeline under different peer workloads. EXP7 assigned two public input classes 64 or 1,984 recurrence iterations, then gave both classes 1,024 iterations in the fixed-work control. EXP8 compared synthetic workloads across processes. Linkerd2/Tokio and Istio were motivating application examples. A production application with confidential inputs remains future work. [Progress slides](reordering/docs/main.tex) · [EXP6 design](reordering/experiments/README_EXP6.md) · [EXP7 design](reordering/experiments/README_EXP7.md) · [Report, §§11–12](ECE_592_Final_Project.pdf#page=13)

We also ran DPDK Eventdev benchmarks and a separate Rust/Tokio versus C/DLB ordered benchmark. The Rust program runs pinned single-thread Tokio runtimes, passes events through bounded channels, and restores delivery order in software. This comparison measures that implementation and its synthetic worker computation. The C software baselines in EXP6 and EXP7 are separate programs. [Rust implementation](tokio_bench/src/main.rs) · [Native counterpart](reordering/dlb_bench/dlb_ordered_bench.c) · [Tokio benchmark design](tokio_bench/README.md)

---

## 4. Security, Threat Models, and Side-Channel Findings

### 13. What attack is enabled by these discoveries?
*Asked by: Dennis Chen*

**EXP8 demonstrated that timing could distinguish four selected synthetic workloads on a shared DLB.** Using held-out trials, both classifiers labeled **997 of 1,000 windows correctly (99.70%)**. Chance accuracy for the four equally represented classes was 25%. For the narrower steady versus heavy-variable comparison, nearest centroid scored 469/500 (93.80%) and Gaussian naive Bayes scored 500/500 (100%). These are window counts from five trials per class on one host. Recovery of private data and identification of the responsible hardware component remain open. [Report, Tables 5–6 and §11.7](ECE_592_Final_Project.pdf#page=14)

---

### 14. What vulnerabilities do you see an attack targeting?
*Asked by: Varun*

The results point to two different confidentiality questions. In EXP8, the timing of one process’s own events varied with the workload of another process on the same DLB. In EXP7, two public inputs took different amounts of worker compute time even in software. The median across trials of the class-1 minus class-0 end-to-end median gap was **2,880.5 ns** in software, **2,946 ns** on unordered DLB, and **2,920 ns** on ordered DLB. Giving the two classes equal work on ordered DLB changed the signed gap to **−3.5 ns**, a **99.88% reduction in its absolute value**. The measurements establish neither constant-time execution nor recovery of a secret. [EXP7 event records](reordering/results/exp7/all_modes_raw.csv) · [Report, §§10–11](ECE_592_Final_Project.pdf#page=12)

---

### 15. Can partitioning as a feature be exploited as well?
*Asked by: Vimal*

**We found a timing-isolation limitation under shared use.** In EXP2, a blocked queue and its peer made independent progress. In EXP8, processes with separate scheduling domains on the same DLB still exhibited workload-dependent timing. The study did not establish that sequence-number partitioning caused the signal or demonstrate a slot-exhaustion attack. [EXP2 records](reordering/results/exp2_rob_partitioning_dlb1.csv) · [Report, §11.7](ECE_592_Final_Project.pdf#page=15)

The separate-device control also shows why a latency spike alone is weak evidence. In EXP6, even with the peer idle, the median across ten trials of the monitored pipeline’s P99 was **28.142 µs** on separate devices. The experiment did not determine the cause of that tail. [Separate-device trial summaries](reordering/results/exp6/separate.FZeATr/hardware_separate_summary.csv) · [Report, Table 2](ECE_592_Final_Project.pdf#page=10)

---

### 16. What are the possible threat models that can be devised based off the hardware geometry discovered here?
*Asked by: Classmate*

We studied processes and threads on Artemisia. Virtualized co-tenancy is a related threat model that the project did not test. [Report, §§2.2, 7–11](ECE_592_Final_Project.pdf) · [DLB software guide](reordering/dlb/docs/DLB_SW_User_Guide.pdf)

| Setting | What the project established |
| --- | --- |
| Two host processes on one physical DLB | EXP8 found distinguishable timing among selected synthetic workload classes in independent scheduling domains. |
| One host with two physical DLB devices | EXP6 and EXP8 used this as a control. Host resources still overlap, and moving an observer to the other device can also change NUMA distance. |
| An observer of a pipeline’s end-to-end timing | EXP7 measured class-dependent timing within one pipeline using two public classes and deliberately different amounts of work. |
| Separate VMs or containers sharing a physical accelerator | This is a possible deployment model. The software guide describes accelerator virtualization, but this project collected no measurements across a VM or container boundary. |

---

### 17. Is this attack model something that works cross-thread or cross-core?
*Asked by: Classmate*

**Yes, the positive result crossed both a process boundary and physical cores on the same host.** EXP8 placed the two processes on disjoint physical cores on NUMA node 0. It demonstrates distinguishability across those processes under the tested conditions. EXP6 asked a different question using pinned threads in one process, with a nominal offer rate of 200,000 events/s per active pipeline. It found no reliable cross-domain timing channel in that configuration. The experiments changed several conditions, so the difference cannot be attributed to the process boundary alone. [CPU topology](reordering/documentation/experimental_environment.txt) · [EXP6 design](reordering/experiments/README_EXP6.md) · [Report, §§11.1–11.2](ECE_592_Final_Project.pdf#page=13)

---

### 18. Can an attacker use the ordering window behavior to infer how many events another user is processing?
*Asked by: Classmate*

**Exact event counting was not demonstrated.** In EXP2, queue B completed all 65 events while queue A was held at its 64-position boundary. In EXP8 the labels were workload categories, and the evaluation scored whether a window was assigned the correct category. It provided no estimate of another queue’s outstanding or completed event count. [EXP2 results](reordering/results/exp2_rob_partitioning_dlb1.csv) · [Report, Table 6](ECE_592_Final_Project.pdf#page=14)

---

### 19. Can another tenant tell when the 64-event window is full?
*Asked by: Classmate*

**We did not demonstrate that another tenant can tell when the window is full.** EXP8 used a 64-event burst workload. During those trials the observer’s mean trial median was 115.2 ns lower than its shared-device idle baseline, and its mean P99-minus-median spread rose from 88.8 to 272.4 ns. The recorded labels identify the workload for each trial. There is no synchronized record of the victim queue’s occupancy against which to score a full-window prediction. Recognizing a burst workload therefore leaves the instantaneous occupancy question open. [EXP8 trial summaries](reordering/dlb_security/results/summary.csv) · [Report, §§11.2–11.4](ECE_592_Final_Project.pdf#page=14)

---

### 20. Your model shows that `K` completed prefix events let `K` new events in, but you say you haven't demonstrated any leakage yet. What would a co-tenant observer see that depends on the victim's event pattern, and how will you test for it?
*Asked by: Classmate (asked after Dec 1 progress presentation)*

The “no leakage demonstrated yet” statement was accurate for the December 1 presentation. The December 9 report gives two follow-up results. **EXP3’s prefix rule describes when the same queue can admit more work.** Whether a different queue’s timing changes required a separate measurement. [Progress slides](reordering/docs/main.tex) · [Report, §5.2](ECE_592_Final_Project.pdf#page=6)

- **EXP6, rate-controlled pipelines.** Across 1,720,320 delivered events in the main runs, the shared-device monitored pipeline’s median stayed between **3.205 and 3.215 µs** across the four peer conditions, using the report’s rounded medians of ten trial medians. The experiment found no reliable cross-domain timing channel at that load. [Shared-device trials](reordering/results/exp6/hardware.Ctx0sc/hardware_shared_summary.csv) · [Report, Table 2](ECE_592_Final_Project.pdf#page=10)
- **EXP8, two processes.** Relative to the shared-device idle baseline, the observer’s mean trial median fell **154.0 ns** with steady work, **115.2 ns** with burst work, and **42.8 ns** with heavy-variable work. For bursts, the P99-minus-median spread grew by **183.6 ns** on the shared device and changed by **−0.6 ns** in the separate-device control, each relative to that device’s own idle baseline. Separate-device comparisons were recorded for steady and burst activity only. The four-class result was **99.70%** on held-out trial windows. What the observer could distinguish was the synthetic workload class. The internal mechanism, the victim’s instantaneous occupancy, and secret-data recovery remain unresolved. [EXP8 summary](reordering/dlb_security/results/summary.csv) · [Report, Tables 5–6](ECE_592_Final_Project.pdf#page=14)
