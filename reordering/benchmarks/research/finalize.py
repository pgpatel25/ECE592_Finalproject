#!/usr/bin/env python3
"""Run a final 16-worker clock/flow check and verify/archive all results."""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time
from common import ROOT, capture, inspect, manifest, write
HERE=Path(__file__).resolve().parent

def main():
    p=argparse.ArgumentParser();p.add_argument('--sweep',type=Path,required=True);p.add_argument('--diagnostics',type=Path,required=True)
    p.add_argument('--timed',type=Path);p.add_argument('--controlled',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    a=p.parse_args()
    while not (a.controlled/'completion.json').exists():time.sleep(2)
    if a.timed:
        while not (a.timed/'completion.json').exists():time.sleep(2)
    audit=a.output.resolve().with_name(a.output.name+'-validation');audit.mkdir(parents=True,exist_ok=False)
    meta=inspect();write(audit/'metadata.json',meta);c=meta['cores']
    if c['observer'] is not None:os.sched_setaffinity(0,{c['observer']})
    if len(c['workers']) != 16:raise RuntimeError('Final clock probe requires exactly 16 physical worker cores')
    clocks=[]
    for b in ['software','dlb']:
        cmd=[str(HERE/'build/arrival'),'-l',','.join(map(str,[c['main'],c['producer'],c['service']]+c['workers'])),
             '--main-lcore',str(c['main']),'--no-huge','--no-pci','--file-prefix=clock16_%d'%os.getpid(),
             '--vdev='+('event_sw0' if b=='software' else 'dlb2_event')]
        if b=='software':cmd+=['-S',str(c['service'])]
        cmd+=['--','--workers='+','.join(map(str,c['workers'])),'--producer='+str(c['producer']),
              '--service='+str(c['service']),'--rate=10000','--seconds=2','--schedule=o','--flows=1024','--sequences=64']
        r,text=capture(cmd,audit/('clock16-'+b),meta,timeout=40)
        if r['returncode']:raise RuntimeError('16-worker timestamp/flow probe failed')
        clocks += [json.loads(l[6:]) for l in text.splitlines() if l.startswith('CLOCK ')]
    write(audit/'clock-brackets.json',clocks)
    rows=json.loads((a.sweep/'runs.json').read_text()); counts=Counter((r['schedule'],r['mode'],r['backend']) for r in rows if r['primary'] and r['eligible'])
    assert len(counts)==8 and all(n>=7 for n in counts.values()),counts
    controlled=json.loads((a.controlled/'runs.json').read_text())
    cc=Counter((r['schedule'],r['rate_label'],r['backend']) for r in controlled if r['kind']=='controlled')
    assert len(cc)==12 and all(n>=7 for n in cc.values()),cc
    assert all(r['invalid']==r['backwards']==r['undrained']==0 and r['seconds']>=30 for r in controlled)
    baseline=manifest(ROOT/'results/order-worker-sweep-64flows')
    assert baseline==json.loads((a.sweep/'baseline-manifest.json').read_text()),'Baseline changed'
    write(audit/'verification.json',dict(primary_sweep_counts={str(k):v for k,v in counts.items()},
          controlled_counts={str(k):v for k,v in cc.items()},baseline_unchanged=True,
          clock_bracket_violations=sum(c['outside_bracket'] for c in clocks),
          final_resources=meta['resources'],final_sequence_groups=meta['sequence_groups']))
    subprocess.run([sys.executable,str(HERE/'report.py'),'--sweep',str(a.sweep),'--diagnostics',str(a.diagnostics),
                    '--controlled',str(a.controlled),'--output',str(a.output)]+(['--timed',str(a.timed)] if a.timed else []),check=True)
    # Archive exact source and build manifests alongside the report.
    import shutil
    for name in ['arrival.c','SOURCE_AUDIT.md','README.md','common.py','extended_sweep.py','controlled_suite.py','supplement.py','report.py','build.py','build_diagnostic.py','finalize.py','timed_suite.py']:
        shutil.copy2(HERE/name,a.output/name)
    shutil.copy2(HERE/'build/diagnostic/changes.patch',a.output/'diagnostic.patch')
    write(a.output/'source-and-binary-sha256.json',{str(p):hashlib.sha256(p.read_bytes()).hexdigest()
         for p in [HERE/'arrival.c',HERE/'build/arrival',HERE/'build/diagnostic/dpdk-test-eventdev']})
    if a.timed:
        shutil.copytree(HERE/'build/diagnostic-timed/source',a.output/'timed-diagnostic-source')
        for name in ['changes.patch','commands.json','link.log']:
            shutil.copy2(HERE/'build/diagnostic-timed'/name,a.output/('timed-'+name))
        write(a.output/'timed-binary-sha256.json',manifest(HERE/'build/diagnostic-timed'))
    write(a.output/'completion.json',dict(complete=True,baseline_unchanged=True))
    print('ALL EXPERIMENTS COMPLETE',flush=True)
if __name__=='__main__':main()
