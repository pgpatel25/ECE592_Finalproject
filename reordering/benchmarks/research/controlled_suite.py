#!/usr/bin/env python3
"""Run controlled arrivals only after the saturation sweep releases the machine."""
import argparse
import json
import os
from pathlib import Path
import statistics
import time
from common import ROOT, capture, inspect, write, manifest, csv_rows
HERE=Path(__file__).resolve().parent


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output',type=Path,required=True)
    p.add_argument('--after',type=Path)
    p.add_argument('--repetitions',type=int,default=7)
    p.add_argument('--seconds',type=int,default=30)
    a=p.parse_args()
    if a.after:
        print('Waiting for '+str(a.after),flush=True)
        while not a.after.exists():time.sleep(2)
        if not json.loads(a.after.read_text())['complete']:raise SystemExit('Preceding experiment did not complete')
    a.output=a.output.resolve();a.output.mkdir(parents=True,exist_ok=False)
    meta=inspect();write(a.output/'metadata.json',meta)
    write(a.output/'source-manifest.json',manifest(HERE))
    if meta['cores']['observer'] is not None:os.sched_setaffinity(0,{meta['cores']['observer']})
    c=meta['cores'];cpus=[c['main'],c['producer'],c['service']]+c['workers'][:4]
    rows=[]
    def one(backend,sched,rate,tag,secs,priority=0):
        cmd=[str(HERE/'build/arrival'),'-l',','.join(map(str,cpus)),'--main-lcore',str(c['main']),
             '--no-huge','--no-pci','--file-prefix=arrival_%d'%os.getpid(),
             '--vdev='+('event_sw0' if backend=='software' else 'dlb2_event')]
        if backend=='software':cmd+=['-S',str(c['service'])]
        cmd+=['--','--workers='+','.join(map(str,c['workers'][:4])),
              '--producer='+str(c['producer']),'--service='+str(c['service']),
              '--schedule='+sched,'--rate='+str(rate),'--seconds='+str(secs),
              '--burst=1','--flows=64','--sequences=64','--priority='+str(priority)]
        path=a.output/(sched+'-'+tag+'-'+backend)
        row,text=capture(cmd,path,meta,timeout=secs+60,observe=secs>=30)
        result=[json.loads(l[7:]) for l in text.splitlines() if l.startswith('RESULT ')]
        clocks=[json.loads(l[6:]) for l in text.splitlines() if l.startswith('CLOCK ')]
        if row['returncode'] or len(result)!=1:
            raise RuntimeError('Controlled benchmark failed: '+str(path))
        r=result[0]
        assert r['accepted']==r['completed'] and r['offered']==r['accepted']+r['drops']
        assert r['invalid']==r['backwards']==r['undrained']==0
        assert all(r[h]['count']==r['completed'] for h in ['end_to_end','first_attempt','forward'])
        row.update(r,backend=backend,schedule=sched,rate=rate,tag=tag,priority=priority,path=str(path),
                   clocks=clocks,clock_bracket_violations=sum(x['outside_bracket'] for x in clocks))
        row['phase_events_per_second']=r['window_completed']/secs
        row['wall_events_per_second']=r['completed']/row['wall_seconds']
        row['drop_fraction']=r['drops']/r['offered'] if r['offered'] else 0
        row['package_nj_per_event']=row['package_combined_joules']*1e9/r['completed'] if r['completed'] else None
        for metric in ['end_to_end','first_attempt','forward']:
            for k,v in r[metric].items():row[metric+'_'+k]=v
        write(path/'result.json',row)
        print('%s %s %s rate=%d mean=%.3fus p99=%.3fus drops=%.5f'%(sched,tag,backend,rate,r['end_to_end']['mean_us'],r['end_to_end']['p99_us'],row['drop_fraction']),flush=True)
        return row
    for s in ['p','o']:
        for b in ['software','dlb']:
            one(b,s,10000,'smoke',2)
            one(b,s,100000,'warmup',3)
        sat=[]
        for rep in range(3):
            for b in (['software','dlb'] if rep%2==0 else ['dlb','software']):
                r=one(b,s,0,'saturation%d'%rep,a.seconds);r.update(kind='saturation',repetition=rep)
                sat.append(r);rows.append(r);write(a.output/'runs.json',rows);csv_rows(a.output/'runs.csv',rows)
        capacities={b:min(r['phase_events_per_second'] for r in sat if r['backend']==b) for b in ['software','dlb']}
        rates={'below_common':int(.5*min(capacities.values())),
               'near_common':int(.9*min(capacities.values())),
               'near_faster':int(.9*max(capacities.values()))}
        write(a.output/(s+'-rates.json'),dict(capacities=capacities,rates=rates,method='minimum of 3 saturation trials; same instrumented application'))
        for label,rate in rates.items():
            for rep in range(a.repetitions):
                for b in (['software','dlb'] if rep%2==0 else ['dlb','software']):
                    r=one(b,s,rate,'%s-rep%d'%(label,rep),a.seconds)
                    r.update(kind='controlled',rate_label=label,repetition=rep)
                    rows.append(r);write(a.output/'runs.json',rows);csv_rows(a.output/'runs.csv',rows)
        # Explicit link-priority intervention at a common offered rate. Exploratory, two pairs.
        for rep in range(2):
            for b in (['software','dlb'] if rep%2==0 else ['dlb','software']):
                r=one(b,s,rates['near_common'],'link-priority-rep%d'%rep,a.seconds,priority=1)
                r.update(kind='priority_diagnostic',rate_label='near_common',repetition=rep)
                rows.append(r);write(a.output/'runs.json',rows);csv_rows(a.output/'runs.csv',rows)
    write(a.output/'completion.json',dict(complete=True,runs=len(rows)))
    print('COMPLETE',flush=True)

if __name__=='__main__':main()
