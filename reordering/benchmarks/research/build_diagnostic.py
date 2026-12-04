#!/usr/bin/env python3
"""Build a separate test-eventdev executable; never mutate original source/build."""
import argparse
import difflib
import json
from pathlib import Path
import shlex
import shutil
import subprocess
from common import DPDK
here=Path(__file__).resolve().parent
parser=argparse.ArgumentParser()
parser.add_argument('--timed',action='store_true')
args=parser.parse_args()
out=here/('build/diagnostic-timed' if args.timed else 'build/diagnostic');out.mkdir(parents=True,exist_ok=True)
src=out/'source'
if not src.exists():shutil.copytree(DPDK/'app/test-eventdev',src)
main=src/'evt_main.c'
original_main=(DPDK/'app/test-eventdev/evt_main.c').read_text()
main.write_text(original_main.replace('test->ops.test_result(test, &opt);','ret = test->ops.test_result(test, &opt);'))
p=src/'test_perf_common.c';original=(DPDK/'app/test-eventdev/test_perf_common.c').read_text()
changed=original.replace('if (opt->fwd_latency && !opt->q_priority) {',
    'if (opt->fwd_latency && !opt->q_priority && !getenv("EVENTBENCH_NO_QPRIO")) {')
needle='ret = rte_event_port_link(opt->dev_id, port, queues, prio, i);'
replacement='''if (getenv("EVENTBENCH_LINK_PRIO"))
                for (uint8_t j = 0; j < i; j++)
                    prio[j] = (j % stride == stride - 1) ? 0 : 255;
            '''+needle
assert changed!=original and needle in changed
changed=changed.replace(needle,replacement)
if args.timed:
    changed = '#include <time.h>\n' + changed
    anchor='int\nperf_test_result'
    declarations = """static uint64_t bench_begin_ns, bench_end_ns;
static double bench_duration;
static uint64_t bench_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

"""
    assert anchor in changed
    changed=changed.replace(anchor,declarations+anchor,1)
    anchor='\treturn t->result;'
    result = r'''    if (bench_duration > 0) {
        uint64_t sum_latency = 0;
        for (i = 0; i < t->nb_workers; i++) sum_latency += t->worker[i].latency;
        printf("TIMED {\"target_seconds\":%.6f,\"phase_wall_seconds\":%.9f,\"through_join_wall_seconds\":%.9f,\"final_completed\":%" PRIu64 ",\"final_mean_forward_us\":%.9f}\n",
               bench_duration, (bench_end_ns - bench_begin_ns) / 1e9, (bench_now_ns() - bench_begin_ns) / 1e9, total,
               total ? (double)sum_latency / total * 1e6 / rte_get_timer_hz() : 0.0);
    }
'''
    assert anchor in changed
    changed=changed.replace(anchor,result+anchor,1)
    anchor='\tconst uint64_t dead_lock_sample = rte_get_timer_hz() * 5;'
    setup = """    const char *bench_env = getenv("EVENTBENCH_SECONDS");
    bench_duration = bench_env ? strtod(bench_env, NULL) : 0;
    bench_begin_ns = bench_now_ns();
    uint64_t bench_check_cycles = rte_get_timer_cycles();
"""
    assert anchor in changed
    changed=changed.replace(anchor,setup+anchor,1)
    anchor='\t\tconst uint64_t new_cycles = rte_get_timer_cycles();'
    stop = """
        if (bench_duration > 0 && new_cycles - bench_check_cycles > rte_get_timer_hz() / 1000) {
            bench_check_cycles = new_cycles;
            uint64_t current_ns = bench_now_ns();
            if (current_ns - bench_begin_ns >= bench_duration * 1e9) {
                bench_end_ns = current_ns;
                t->result = EVT_TEST_SUCCESS;
                t->done = true;
                break;
            }
        }
"""
    assert anchor in changed
    changed=changed.replace(anchor,anchor+stop,1)
p.write_text(changed)
# Separate timed build also honors the requested dequeue call size (up to 32).
queue_original=(DPDK/'app/test-eventdev/test_perf_queue.c').read_text()
queue_changed=queue_original
if args.timed:
    queue_changed=queue_original.replace('struct rte_event ev[BURST_SIZE + 1];','struct rte_event ev[32 + 1];',1)
    queue_changed=queue_changed.replace('rte_event_dequeue_burst(dev, port, ev, BURST_SIZE, 0)',
        'rte_event_dequeue_burst(dev, port, ev, RTE_MIN(opt->wkr_deq_dep, 32), 0)',1)
    assert queue_changed != queue_original
(src/'test_perf_queue.c').write_text(queue_changed)
(out/'changes.patch').write_text(''.join(difflib.unified_diff(original.splitlines(True),changed.splitlines(True),fromfile='original/test_perf_common.c',tofile='diagnostic/test_perf_common.c')))
with (out/'changes.patch').open('a') as f:
    f.write(''.join(difflib.unified_diff(original_main.splitlines(True),main.read_text().splitlines(True),fromfile='original/evt_main.c',tofile='diagnostic/evt_main.c')))
with (out/'changes.patch').open('a') as f:
    f.write(''.join(difflib.unified_diff(queue_original.splitlines(True),queue_changed.splitlines(True),fromfile='original/test_perf_queue.c',tofile='diagnostic/test_perf_queue.c')))
build=DPDK/'build';commands=json.loads((build/'compile_commands.json').read_text());mapping={};record=[]
for entry in commands:
    name=Path(entry['file']).name
    if '/app/test-eventdev/' not in entry['file']:continue
    cmd=shlex.split(entry['command']);obj=cmd[cmd.index('-o')+1];newobj=out/(name+'.o')
    cmd[cmd.index('-o')+1]=str(newobj)
    cmd[-1]=str(src/name)
    for opt in ['-MF','-MQ']:
        if opt in cmd:cmd[cmd.index(opt)+1]=str(newobj)+('.d' if opt=='-MF' else '')
    record.append(cmd)
    result=subprocess.run(cmd,cwd=build,capture_output=True,text=True)
    (out/(name+'.log')).write_text(result.stdout+result.stderr)
    if result.returncode:raise SystemExit('Compile failed: '+name)
    mapping[obj]=str(newobj)
link=shlex.split(subprocess.check_output(['ninja','-C',str(build),'-t','commands','app/dpdk-test-eventdev'],text=True).splitlines()[-1])
link=[mapping.get(x,x) for x in link];link[link.index('-o')+1]=str(out/'dpdk-test-eventdev')
record.append(link);(out/'commands.json').write_text(json.dumps(record,indent=2))
result=subprocess.run(link,cwd=build,capture_output=True,text=True)
(out/'link.log').write_text(result.stdout+result.stderr)
if result.returncode:raise SystemExit('Link failed')
print('Built diagnostic executable with %d recompiled objects'%len(mapping))
