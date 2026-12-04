#!/usr/bin/env python3
"""Separate retries, corrected correctness checks, and scheduler interventions."""
import argparse
import json
import os
from pathlib import Path
import time
from types import SimpleNamespace
from common import ROOT, DPDK, capture, inspect, write, csv_rows
from compare_eventdev import command, parse_log
HERE=Path(__file__).resolve().parent

def main():
    p=argparse.ArgumentParser();p.add_argument('--sweep',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    a=p.parse_args()
    while not (a.sweep/'completion.json').exists():time.sleep(2)
    a.output=a.output.resolve();a.output.mkdir(parents=True,exist_ok=False)
    meta=inspect();write(a.output/'metadata.json',meta);c=meta['cores']
    if c['observer'] is not None:os.sched_setaffinity(0,{c['observer']})
    rows=[]
    # Validate the new app and demonstrate flow IDs can exceed sequence entries.
    for b in ['software','dlb']:
        cmd=[str(HERE/'build/arrival'),'-l',','.join(map(str,[c['main'],c['producer'],c['service']]+c['workers'][:4])),
             '--main-lcore',str(c['main']),'--no-pci','--no-huge','--file-prefix=probe_%d'%os.getpid(),
             '--vdev='+('event_sw0' if b=='software' else 'dlb2_event')]
        if b=='software':cmd+=['-S',str(c['service'])]
        cmd+=['--','--workers='+','.join(map(str,c['workers'][:4])),'--schedule=o',
              '--rate=10000','--seconds=2','--flows=1024','--sequences=64','--burst=1']
        r,text=capture(cmd,a.output/('flow-probe-'+b),meta,timeout=30)
        write(a.output/('flow-probe-'+b+'.json'),r)
        if r['returncode']:raise RuntimeError('Arrival smoke failed; inspect '+b+' log')
        print('FLOW PROBE passed '+b,flush=True)
    opt=SimpleNamespace(binary=HERE/'build/diagnostic/dpdk-test-eventdev',main=c['main'],producer=c['producer'],
                        service=c['service'],socket=meta['dlb_numa'],hugepages=False,flows=64,pool=16384,
                        burst=1,workers=[],schedule='o')
    for n in [1,2,4,8,16]:
        opt.workers=c['workers'][:n]
        for b in ['software','dlb']:
            r,text=capture(command(opt,b,'correctness',1000000),a.output/('correctness-w%d-'%n+b),meta)
            if r['returncode']:raise RuntimeError('Corrected ordering test failed')
            r.update(parse_log(text,b,'correctness',1000000),backend=b,workers=n,kind='correctness')
            rows.append(r);write(a.output/'runs.json',rows)
            print('Corrected correctness w%d %s passed'%(n,b),flush=True)
    opt.workers=c['workers'][:4]
    source=json.loads((a.sweep/'runs.json').read_text())
    # Retry any missing valid >=30-second configuration, retaining earlier failures.
    for s in ['p','o']:
        for n,burst in [(n,1) for n in [1,2,4,8,16]]+[(4,b) for b in [4,8,16,32]]:
            for mode in ['throughput','latency']:
                group=[r for r in source if (r['schedule'],r['workers'],r['burst'],r['mode'])==(s,n,burst,mode)]
                if any(r.get('eligible') for r in group):continue
                opt.schedule=s;opt.workers=c['workers'][:n];opt.burst=burst
                count=max([r.get('completed',0) for r in group]+[100000000])*2
                for b in ['software','dlb']:
                    r,text=capture(command(opt,b,mode,count),a.output/('retry-%s-w%d-b%d-%s-%s'%(s,n,burst,mode,b)),meta)
                    if r['returncode']==0:r.update(parse_log(text,b,mode,count))
                    r.update(kind='retry',backend=b,schedule=s,workers=n,burst=burst,mode=mode)
                    rows.append(r);write(a.output/'runs.json',rows)
                    print('RETRY',s,n,burst,mode,b,r['returncode'],flush=True)
    # Unobserved anchor matches the exploratory scaling/burst monitoring settings.
    opt.workers=c['workers'][:4];opt.burst=1
    diagnostic_binary=opt.binary
    opt.binary=DPDK/'build/app/dpdk-test-eventdev'
    for s in ['p','o']:
        opt.schedule=s
        for mode in ['throughput','latency']:
            count=max(r['completed'] for r in source if r['schedule']==s and r['workers']==4 and r['burst']==1 and r['mode']==mode and r.get('eligible'))
            for b in ['software','dlb']:
                r,text=capture(command(opt,b,mode,count),a.output/('anchor-%s-%s-%s'%(s,mode,b)),meta,observe=False)
                if r['returncode']==0:r.update(parse_log(text,b,mode,count))
                r.update(kind='anchor',backend=b,schedule=s,workers=4,burst=1,mode=mode)
                if 'completed' in r:
                    r['wall_mpps']=r['completed']/r['wall_seconds']/1e6
                    r['package_nj_per_event']=r['package_combined_joules']*1e9/r['completed']
                rows.append(r);write(a.output/'runs.json',rows)
                print('ANCHOR',s,mode,b,r.get('samples'),flush=True)
    opt.binary=diagnostic_binary
    for s in ['p','o']:
        opt.schedule=s
        count=max(r['completed'] for r in source if r['schedule']==s and r['workers']==4 and r['burst']==1 and r['mode']=='latency' and r.get('eligible'))
        for label,env in [('global-off',{'EVENTBENCH_NO_QPRIO':'1'}),('link-priority',{'EVENTBENCH_LINK_PRIO':'1'})]:
            for b in ['software','dlb']:
                r,text=capture(command(opt,b,'latency',count),a.output/('%s-%s-%s'%(s,label,b)),meta,env=env,observe=True)
                if r['returncode']==0:r.update(parse_log(text,b,'latency',count))
                r.update(kind='priority',backend=b,schedule=s,variant=label)
                rows.append(r);write(a.output/'runs.json',rows)
                print('PRIORITY',s,label,b,r.get('forward_latency_us'),flush=True)
    csv_rows(a.output/'runs.csv',rows);write(a.output/'completion.json',dict(complete=True))
    print('COMPLETE',flush=True)
if __name__=='__main__':main()
