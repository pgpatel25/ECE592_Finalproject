#!/usr/bin/env python3
"""Baseline-preserving worker/burst exploration and seven-pair primary cases."""
import argparse
import json
import os
from pathlib import Path
from types import SimpleNamespace
from common import ROOT, DPDK, capture, inspect, write, manifest, csv_rows
from compare_eventdev import command, parse_log


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--seconds',type=int,default=30)
    p.add_argument('--primary-repetitions',type=int,default=7)
    p.add_argument('--exploratory-repetitions',type=int,default=1)
    args=p.parse_args()
    args.output=args.output.resolve();args.output.mkdir(parents=True,exist_ok=False)
    meta=inspect()
    if len(meta['cores']['workers'])<16: raise RuntimeError('Scaling suite requires 16 worker CPUs')
    write(args.output/'metadata.json',meta)
    write(args.output/'baseline-manifest.json',manifest(ROOT/'results/order-worker-sweep-64flows'))
    # Pin Python/perf observer off the selected benchmark CPUs; EAL pins children explicitly.
    if meta['cores']['observer'] is not None: os.sched_setaffinity(0,{meta['cores']['observer']})
    c=meta['cores'];a=SimpleNamespace(binary=DPDK/'build/app/dpdk-test-eventdev',main=c['main'],
            producer=c['producer'],service=c['service'],socket=meta['dlb_numa'],hugepages=False,
            flows=64,pool=16384,burst=1,workers=[],schedule='p')
    write(args.output/'binary-manifest.json',{str(a.binary):__import__('hashlib').sha256(a.binary.read_bytes()).hexdigest()})
    rows=[]; restrictions=[]; checks=[]
    def one(n,b,s,mode,count,tag,primary=False):
        a.workers=c['workers'][:n];a.burst=b;a.schedule=s
        backend=tag.split('-')[0]
        cmd=command(a,backend,mode,count)
        path=args.output/('%s-w%d-b%d-%s'%(s,n,b,mode))/tag
        row,text=capture(cmd,path,meta,observe=(n==4 and b==1 and mode!='correctness'))
        row.update(workers=n,burst=b,schedule=s,mode=mode,backend=backend,path=str(path),primary=primary)
        if row['returncode']==0:
            try:
                row.update(parse_log(text,backend,mode,count))
                row['valid']=True
            except ValueError as e: row.update(valid=False,error=str(e))
        else: row.update(valid=False,error='application failed')
        if row['valid']:
            row['wall_mpps']=row['completed']/row['wall_seconds']/1e6
            row['package_nj_per_event']=row['package_combined_joules']*1e9/row['completed'] if row['package_combined_joules'] is not None else None
        write(path/'result.json',row)
        print('%s %s w%d b%d %s valid=%s samples=%s'%(s,mode,n,b,tag,row['valid'],row.get('samples')),flush=True)
        return row
    for n in [1,2,4,8,16]:
        for backend in ['software','dlb']:
            r=one(n,1,'o','correctness',1000000,backend+'-check');checks.append(r)
            write(args.output/'correctness.json',checks)
    configs=[(n,1) for n in [1,2,4,8,16]]+[(4,b) for b in [4,8,16,32]]
    for s in ['p','o']:
        for n,b in configs:
            primary=n==4 and b==1
            for mode in ['throughput','latency']:
                pilot=[one(n,b,s,mode,2000000,back+'-pilot') for back in ['software','dlb']]
                if not all(r['valid'] for r in pilot):
                    restrictions.append(dict(schedule=s,workers=n,burst=b,mode=mode,pilots=pilot))
                    write(args.output/'restrictions.json',restrictions);continue
                # Pilot wall rate underestimates saturated rate; include a margin and verify every run.
                count=int(max(r['wall_mpps'] for r in pilot)*1e6*(args.seconds+3)*1.25)
                count=((count+31)//32)*32
                reps=args.primary_repetitions if primary else args.exploratory_repetitions
                for rep in range(reps):
                    for attempt in range(5):
                        pair=[]
                        for back in (['software','dlb'] if rep%2==0 else ['dlb','software']):
                            r=one(n,b,s,mode,count,back+'-rep%d-attempt%d'%(rep,attempt),primary)
                            r.update(repetition=rep,attempt=attempt)
                            pair.append(r)
                        eligible=all(r['valid'] and r['samples']>=args.seconds for r in pair)
                        for r in pair: r['eligible']=eligible
                        rows.extend(pair);write(args.output/'runs.json',rows);csv_rows(args.output/'runs.csv',rows)
                        if eligible:break
                        if not all(r['valid'] for r in pair):break
                        count=((count*2+31)//32)*32
    write(args.output/'restrictions.json',restrictions)
    unchanged=manifest(ROOT/'results/order-worker-sweep-64flows')==json.loads((args.output/'baseline-manifest.json').read_text())
    write(args.output/'completion.json',dict(complete=True,baseline_unchanged=unchanged,measured_runs=len(rows)))
    print('COMPLETE',flush=True)

if __name__=='__main__':main()
