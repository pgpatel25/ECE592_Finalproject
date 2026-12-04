#!/usr/bin/env python3
"""Isolated, duration-bounded perf_queue burst and priority experiments."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
from types import SimpleNamespace
from common import capture, inspect, write, manifest, csv_rows, ANSI
from compare_eventdev import command, parse_log
HERE=Path(__file__).resolve().parent


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--after',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    a=p.parse_args()
    print('Waiting for '+str(a.after),flush=True)
    while not a.after.exists():time.sleep(2)
    assert json.loads(a.after.read_text())['complete']
    a.output=a.output.resolve();a.output.mkdir(parents=True,exist_ok=False)
    # Build only after previous measurements end; preserve its logs with this batch.
    build=subprocess.run([sys.executable,str(HERE/'build_diagnostic.py'),'--timed'],capture_output=True,text=True)
    (a.output/'build.log').write_text(build.stdout+build.stderr)
    if build.returncode:raise RuntimeError('Timed diagnostic build failed')
    meta=inspect();write(a.output/'metadata.json',meta)
    write(a.output/'source-manifest.json',manifest(HERE))
    c=meta['cores'];os.sched_setaffinity(0,{c['observer']})
    opt=SimpleNamespace(binary=HERE/'build/diagnostic-timed/dpdk-test-eventdev',main=c['main'],producer=c['producer'],
        service=c['service'],socket=meta['dlb_numa'],hugepages=False,flows=64,pool=16384,
        burst=1,workers=c['workers'][:4],schedule='p')
    rows=[]
    def one(backend,schedule,burst,mode,variant,rep,seconds,kind):
        opt.schedule=schedule;opt.burst=burst
        env={'EVENTBENCH_SECONDS':str(seconds)}
        if variant=='global-off':env['EVENTBENCH_NO_QPRIO']='1'
        if variant=='link-priority':env['EVENTBENCH_LINK_PRIO']='1'
        path=a.output/('%s-%s-b%d-%s-%s-r%d-%s'%(kind,schedule,burst,mode,variant,rep,backend))
        r,text=capture(command(opt,backend,mode,0),path,meta,timeout=seconds+60,env=env,observe=seconds>=30)
        r.update(kind=kind,backend=backend,schedule=schedule,burst=burst,workers=4,mode=mode,variant=variant,repetition=rep,path=str(path))
        try:
            if r['returncode']:raise ValueError('nonzero exit')
            timed=[json.loads(line[6:]) for line in ANSI.sub('',text).splitlines() if line.startswith('TIMED ')]
            if len(timed)!=1:raise ValueError('missing TIMED record')
            t=timed[0]
            r.update(t,**parse_log(text,backend,mode,t['final_completed']))
            if t['phase_wall_seconds']<seconds:raise ValueError('short phase')
            if re.search(r'deadlock|seqn mismatch|invalid queue',text,re.I):raise ValueError('runtime error')
            r.update(valid=True,wall_mpps=r['completed']/r['wall_seconds']/1e6,
                     through_join_mpps=r['completed']/t['through_join_wall_seconds']/1e6)
            energy=r['package_combined_joules']
            r['package_nj_per_event']=energy*1e9/r['completed'] if energy is not None else None
        except (ValueError,KeyError,ZeroDivisionError) as e:r.update(valid=False,error=str(e))
        write(path/'result.json',r);rows.append(r);write(a.output/'runs.json',rows);csv_rows(a.output/'runs.csv',rows)
        print(kind,schedule,burst,mode,variant,rep,backend,'valid='+str(r['valid']),r.get('wall_mpps'),r.get('forward_latency_us'),flush=True)
        return r
    for b in ['software','dlb']:
        for burst in [1,32]:
            if not one(b,'p',burst,'latency','default',0,2,'smoke')['valid']:raise RuntimeError('Timed smoke failed')
    # Matched enqueue request/dequeue call size, same monitoring on all cells.
    for s in ['p','o']:
        for burst in [1,4,8,16,32]:
            for mode in ['throughput','latency']:
                for b in (['software','dlb'] if burst in [1,8,32] else ['dlb','software']):
                    one(b,s,burst,mode,'default',0,30,'burst')
    # Within-build interventions: no comparisons against a different binary/epoch.
    for s in ['p','o']:
        for rep in range(2):
            for variant in ['default','global-off','link-priority']:
                for b in (['software','dlb'] if rep==0 else ['dlb','software']):
                    one(b,s,1,'latency',variant,rep,30,'priority')
    write(a.output/'completion.json',dict(complete=True,runs=len(rows),failed=sum(not r['valid'] for r in rows)))
    print('COMPLETE',flush=True)

if __name__=='__main__':main()
