# Audit of the installed Intel-patched DPDK 25.11.2

Source paths below are relative to
`reordering/dlb/dpdk/dpdk-stable-25.11.2/`. Binary SHA-256 is saved per suite.
The exact local source takes precedence over online documentation for another
release. No original source or executable was modified by this investigation.

## Forwarding latency

`app/test-eventdev/test_perf_common.c:123` (`perf_producer`) initializes the
synthetic object's timestamp before enqueue and refreshes it on failed enqueue
retries when latency is enabled. The burst producer at line 180 similarly
initializes each object's timestamp, including pending retries.

`app/test-eventdev/test_perf_queue.c:69` (scalar) and line 121 (burst) overwrite
the timestamp on **first-stage dequeue**. Thus the final statistic excludes
producer enqueue waiting and first-stage queue residence, regardless of the
earlier producer timestamp initialization.

`app/test-eventdev/test_perf_common.h:128` writes `rte_get_timer_cycles()`;
`perf_process_last_stage_latency` at line 273 reads the stored timestamp before
returning the object to the pool, subtracts it from the current timer value,
and accumulates unsigned cycle deltas in the worker. A worker's completion
count is incremented immediately before its latency sum, so periodic main-core
reads are not an atomic count/sum snapshot. After workers finish, final counts
are stable. The bundled application does not report percentiles or detect
backwards timestamp deltas. Producer initialization and first-stage overwrite
are visible in the source; this alone does not rule out runtime corruption.
The new controlled app independently checks initialization and backwards deltas.

`test_perf_common.c:1011` computes integer `freq_mhz = rte_get_timer_hz()/1000000`;
line 1055 prints `(float)(latency/pkts)/freq_mhz` in microseconds. Both divisions
truncate before float conversion. At an exact integer-MHz timer frequency this
introduces at most a small cycle-level truncation, not a millisecond-scale
multiplication. Frequency checks and cross-core clock brackets are saved in
controlled raw logs; they must be consulted before claiming a clock problem is
ruled out. The Linux clocksource read during inspection was `tsc`.

## Enabling latency also changes priority

`test_perf_common.c:1826` unconditionally enables `opt->q_priority` when
forwarding latency is selected. `test_perf_queue.c:330` then assigns global
queue priorities 255 to stage 0 and 0 to stage 1. Later stages get higher priority.

However, `test_perf_common.c:1470` builds an all-zero `prio[]` array when linking
worker ports to load-balanced queues. Both stage links have equal priority.
The patched synthetic perf setup also reserves a directed queue/producer port;
telemetry reports three configured queues despite two measured stages.

`lib/eventdev/rte_eventdev.h:252` defines global queue QoS capability as bit 0.
Measured `/eventdev/info` reported software capabilities `0x0000e7f3` (bit 0 set)
and DLB `0x000105fe` (bit 0 clear). DLB supports per-port queue service priority
but does not implement that global queue-QoS mechanism. Consequently the same
`--fwd_latency` flag does not establish equivalent stage prioritization.

The copied diagnostic app supports environment variables `EVENTBENCH_NO_QPRIO`
(disable automatic global priority) and `EVENTBENCH_LINK_PRIO` (explicitly favor
the final-stage link). All other test parameters remain fixed within these
interventions. The patch, source copy, and build commands are retained.

**Measured clue:** primary-run telemetry captured a DLB stage-1 queue depth of
7,669 with 7,968 in-flight events, versus a software stage-1 input queue near
zero and stage-0 input queue near 3,900. DLB also reported repeated admission
failures at its software new-event limit. These are sampled observations,
not exact time averages. Their location matters because first-stage queue
waiting is excluded from the bundled forwarding metric.

**Hypothesis:** global-versus-link priority semantics and saturated queue
placement explain part of the large forwarding-latency gap. Priority intervention
and matched-rate end-to-end measurements are needed to evaluate it. Neither
these counters nor parallel/ordered comparisons isolate hardware reordering.

Some telemetry fields cannot be used literally: the DLB clock-gated percentage
occasionally equals UINT64_MAX, and the software generic `qid_*_inflight` value
can exceed its entire configured pool. These raw values are retained but are
not treated as physical occupancy. Use DLB `current_depth` and software
`iq_*_used` fields with their driver-specific meanings.

## Additional admission-limit asymmetry

`evt_common.h:245` configures `nb_events_limit = info.max_num_events`.
Software advertises 4,096 (`drivers/event/sw/sw_evdev.h:20`); observed DLB
xstats report 8,192. Equal pool sizes therefore do not imply equal in-flight
admission limits in the bundled benchmark. The controlled app explicitly
uses 4,096 on both backends and reports its port capabilities. This is another
reason not to attribute the saturated forwarding gap solely to hardware.

## Flow count is not a capacity measurement

`test_perf_queue.c:316` and `test_order_queue.c:147` copy `opt->nb_flows` into
both `nb_atomic_flows` and `nb_atomic_order_sequences`. This couples generated
flow IDs with a queue resource-allocation request in the bundled test.

`drivers/event/dlb2/dlb2.c:1584` copies `nb_atomic_order_sequences` to
`cfg.num_sequence_numbers` (and `num_qid_inflights`). Non-ordered queues clear
the sequence-number request. At line 1651 the automatic sequence-group
configuration routine is called only when `dlb2->is_vdev == false`.
This installation uses the bifurcated `dlb2_event` vdev and kernel driver 8.14.0,
so that automatic reconfiguration path is skipped.

Both sysfs sequence-number groups were configured for 64 entries per queue.
A request for 1,024 entries therefore did not match an available configured
slot, producing `DLB2_ST_SEQUENCE_NUMBERS_UNAVAILABLE`. This was a setup error,
not an ordering violation or a measurement of a physical reorder-buffer limit.
The supplement tests 1,024 generated flow IDs with an independently specified
64-entry ordered-sequence request using the new app. No group settings are changed.

## Ordering correctness result handling

In this patched `app/test-eventdev/evt_main.c:183`, the return value of
`test->ops.test_result(test, &opt)` is ignored. The final Success banner can
therefore reflect an earlier successful setup rather than the test result.
The ordering loop (`test_order_common.c:295`) exits successfully only when
outstanding events reach zero; sequence mismatches and deadlocks print errors
and set the failure state. All 16 baseline/new correctness logs inspected had
no such error paths. The generic parser now also rejects those errors even if
a Success banner appears. The diagnostic copy fixes the return-value handling
and repeats correctness at all five worker counts for both backends.

Reference context: [official DLB PMD guide](https://doc.dpdk.org/guides/eventdevs/dlb2.html).
The source locations above document the exact installed patched implementation;
current upstream behavior may differ.

## Burst call size versus configured port depth

`test_perf_queue.c:106` calls `rte_event_dequeue_burst(..., BURST_SIZE, 0)`;
`test_perf_common.h:102` defines BURST_SIZE as 16. The command-line
`--worker_deq_depth` sets the port configuration at `test_perf_queue.c:348`,
not the dequeue-call argument. Software's `sw_event_dequeue_burst()` passes its
`num` argument to the event ring; the two controls must not be equated.
Thus the original burst sweep changes producer enqueue request and port depth,
but does not request 1/4/8/16/32 events at the worker API. Raw logs are preserved.
The separate timed diagnostic copy uses a 33-event local array and requests
`min(opt->wkr_deq_dep,32)`; all other worker forwarding logic is unchanged.
The new sweep holds four workers, flows, pool, scheduling mode, and telemetry
settings fixed within each comparison. The sweep varies producer request,
worker dequeue request, and configured dequeue depth together; it cannot isolate
the effect of each of these three settings independently.

## Measurement batches and shared-host interference

On Nov 29, read-only process/topology inspection found CPU-bound unrelated jobs
on physical CPUs 2–7, overlapping earlier benchmark worker/service placement.
The host also reported a different maximum CPU frequency (2.0 GHz versus an
earlier 4.1 GHz) and online CPU set. These observations do not establish who
changed machine settings or the realized frequency during any individual run.
No shared setting was changed for the new measurements.

The Nov 28 supplemental software timeouts and very long runs remain in their
original directories. They are contention-confounded and are not substituted
for Nov 28 sweep anchors. The Nov 29 controlled/timed batches use main 8,
producer 9, service 11, workers 14/16/18/26, observer 27, after inspecting activity
on both SMT siblings. This reduces observed contention, without claiming an
exclusive machine or isolated energy measurement. Every run records process,
CPU and load snapshots. Short smoke checks showed microsecond rather than
millisecond scheduled-arrival means after placement changed, but they are not
primary statistical evidence or a controlled attribution to one machine change.
