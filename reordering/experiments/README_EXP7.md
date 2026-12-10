# EXP7 — Data-Dependent Timing Characterization and Mitigation Evaluation

## Hypothesis

Public input classes change computation time under variable work. Queueing and ordered result recovery may amplify or obscure the difference in end-to-end timing. Fixed iterations should reduce the class difference in the worker loop. The experiment measures the effect on latency tails and throughput.

## Methodology and controls

A pinned producer sends event IDs to two pinned workers. A fourth thread collects results. Each trial has equal numbers of alternating public classes 0 and 1. The starting class alternates between rounds and matches across modes within each round. A worker runs a synthetic unsigned integer recurrence. Variable work takes 1 or 31 work units according to class. Constant work takes 16 per event, matching total iterations exactly.

| Mode | Input scheduling | Compute | Validation |
| --- | --- | --- | --- |
| Software | Shared-memory publication and worker claims | Variable | Exactly once and in submission order |
| Unordered | DLB unordered | Variable | Exactly once |
| Ordered | DLB ordered | Variable | Exactly once and in submission order |
| Constant | DLB ordered | Fixed iterations | Exactly once and in submission order |

Execution mode and public input class are the independent variables. Keep the event count, CPUs, iterations per unit, nominal offer interval, device and resource profile fixed. Compare ordered with unordered for scheduling effects and ordered with constant for the mitigation. Software uses an ordered result sink and a 64-event outstanding cap.

Hardware follows EXP6 with a private domain, two load-balanced queues, four ports, eight CQ entries and 16 event-state entries per port, 512 load-balanced credits, 128 directed credits, and one reserved 64-position sequence slot. The unordered input leaves the reserved slot unused. Hardware modes share the same downstream atomic flow design. Workers forward results and the sink releases them. Cleanup detaches handles and returns resources from the benchmark's own domain.

Dependent variables include computation wall time, successful enqueue attempt to worker dequeue, successful enqueue attempt to sink dequeue, throughput, and trial variability. Timing uses CLOCK_MONOTONIC_RAW in nanoseconds. Throughput spans the first successful enqueue through the last result receipt. Each trial reports median, nearest-rank P95 and P99, enqueue and forward retries, and correctness counts. Raw nominal offer timestamps expose time spent before admission.

Warm-up rounds run the full workload and verify delivery. The benchmark reconstructs the pipeline for each trial. Mode order rotates across rounds. Startup allows two seconds for the thread gate. Datapath polling and retries have a deadline five seconds beyond the nominal offer duration. Failure stops the suite. A failed measured datapath trial retains partial CSV measurements.

## Compile and run

On Artemisia, link the existing Intel libdlb 8.14.0 static library.

~~~bash
cd ~/ECE592_Finalproject/reordering
gcc -std=c11 -O2 -Wall -Wextra -Werror -pthread -I dlb/libdlb \
  experiments/exp7_timing.c dlb/libdlb/libdlb.a -lrt -o /tmp/exp7_timing
~~~

Choose four distinct allocated CPUs in producer, worker 1, worker 2, sink order. The hardware command uses device 1 and requires a free slot in an existing group configured for 64 sequence numbers.

~~~bash
exp7_cpus=0,1,2,3
exp7_out=$(mktemp -d /tmp/dlb-exp7.XXXXXX)
/tmp/exp7_timing sw "$exp7_cpus" 1 5 8192 64 5000 0 "$exp7_out/software"
/tmp/exp7_timing 1 "$exp7_cpus" 1 20 8192 64 5000 0 "$exp7_out/all_modes"
python3 analysis/plot_exp7_timing.py "$exp7_out/all_modes"
~~~

Arguments are device ID or sw, CPU list, warm-up rounds (0–10), measured rounds (1–100), events (2–65,536, even), iterations per unit (1–10,000), offer interval in ns (0–1,000,000), sequence-number group (0 or 1), and new output prefix. An interval of zero offers events immediately. The offered schedule must fit within five seconds. Plotting requires Python 3 and Matplotlib.

## Outputs and interpretation

- **PREFIX_raw.csv** contains IDs, public classes, worker roles, timestamps, retry counts, delivery ranks, and latencies. Incomplete samples have empty latency fields.
- **PREFIX_summary.csv** contains per-trial status, validation counts, percentiles, throughput, and resource settings.
- **PREFIX_distributions**, **PREFIX_percentiles**, **PREFIX_variability**, **PREFIX_throughput**, and **PREFIX_mitigation** are written as PNG and PDF. The mitigation figure requires passing ordered and constant trials with matching trial IDs.

The mitigation figure tracks class 1 minus class 0 median latency for each paired trial. Use the aggregate plots to assess performance changes. Computation wall time includes timestamp overhead and preemption. CPU placement, NUMA, polling, batching, offered load, queue implementation, and the downstream flow can affect results. Warm-ups exercise the same paths with freshly allocated domains. Validation covers delivery IDs and order. The recurrence serves only as synthetic compute.

Fixed iterations control work in this loop. Residual timing variation can come from the rest of the system. An observed class difference quantifies timing for these public inputs. A claim about leakage or a specific hardware mechanism requires additional evidence.
