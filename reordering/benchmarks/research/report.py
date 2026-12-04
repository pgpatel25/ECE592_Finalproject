#!/usr/bin/env python3
"""Read-only aggregation into a fresh report directory; preserve every raw run."""
import argparse
from collections import defaultdict
import json
import math
from pathlib import Path
import random
import re
import statistics as st
from common import write, csv_rows


def paired(group,metric):
    pairs=defaultdict(dict)
    for r in group:
        if r.get(metric) is not None:pairs[r['repetition']][r['backend']]=r[metric]
    vals=[math.log(x['dlb']/x['software']) for x in pairs.values()
          if set(x)=={'software','dlb'} and x['software']>0 and x['dlb']>0]
    if len(vals)<7:return dict(pairs=len(vals),verdict='exploratory / insufficient primary pairs')
    rng=random.Random(592)
    estimates=sorted(math.exp(st.mean(rng.choices(vals,k=len(vals)))) for _ in range(10000))
    lo,hi=estimates[250],estimates[9749]
    return dict(pairs=len(vals),ratio=math.exp(st.mean(vals)),ci95=[lo,hi],
                verdict='DLB lower' if hi<1 else 'DLB higher' if lo>1 else 'inconclusive')


def telemetry_rows(sweep):
    rows=[]
    for file in sweep.rglob('telemetry.jsonl'):
        for line in file.read_text().splitlines():
            d=json.loads(line);stats=d.get('stats',{})
            row=dict(path=str(file),wall_seconds=d.get('wall_seconds'))
            for command,response in stats.items():
                if not isinstance(response,dict):continue
                for contents in response.values():
                    if not isinstance(contents,dict):continue
                    for key,value in contents.items():
                        if not isinstance(value,(int,float)):continue
                        # Only retain named raw fields; no fabricated cross-driver equivalence.
                        if any(x in key for x in ['current_depth','iq_','new_event_limit','inflight_events','zero_polls','total_polls','rx_ok','tx_ok']):
                            row[key]=value
            if len(row)>2:rows.append(row)
    return rows


def main():
    p=argparse.ArgumentParser();p.add_argument('--sweep',type=Path,required=True)
    p.add_argument('--controlled',type=Path);p.add_argument('--diagnostics',type=Path)
    p.add_argument('--timed',type=Path)
    p.add_argument('--output',type=Path,required=True);a=p.parse_args()
    a.output.mkdir(parents=True,exist_ok=False)
    rows=json.loads((a.sweep/'runs.json').read_text());valid=[r for r in rows if r.get('eligible')]
    for r in valid:
        for event in ['cycles','instructions','cache-misses']:
            value=r.get('perf',{}).get(event,{}).get('value')
            r[event.replace('-','_')+'_per_event']=value/r['completed'] if value is not None else None
    group=defaultdict(list)
    for r in valid:group[(r['schedule'],r['workers'],r['burst'],r['mode'])].append(r)
    means=[];summary={}
    metrics=['wall_mpps','reported_mpps','forward_latency_us','package0_joules','package1_joules',
             'package_combined_joules','package_combined_watts','package_nj_per_event',
             'cycles_per_event','instructions_per_event','cache_misses_per_event']
    for key,rs in sorted(group.items()):
        name='%s-w%d-b%d-%s'%key
        summary[name]={m:paired(rs,m) for m in metrics if any(r.get(m) is not None for r in rs)}
        for backend in ['software','dlb']:
            r=[x for x in rs if x['backend']==backend]
            result=dict(schedule=key[0],workers=key[1],burst=key[2],mode=key[3],backend=backend,repetitions=len(r),primary=any(x['primary'] for x in r))
            for m in metrics:
                vals=[x[m] for x in r if x.get(m) is not None]
                result[m]=st.mean(vals) if vals else None
                result[m+'_sd']=st.stdev(vals) if len(vals)>1 else None
            means.append(result)
    write(a.output/'sweep-summary.json',summary);csv_rows(a.output/'sweep-means.csv',means)
    tel=telemetry_rows(a.sweep);csv_rows(a.output/'telemetry-selected.csv',tel)
    distributions=[]
    for r in valid:
        text=re.sub(r'\x1b\[[0-9;]*[a-zA-Z]','',(Path(r['path'])/'stdout.log').read_text())
        values=[int(x,16) for x in re.findall(r'Worker \d+ packets:\s*([0-9a-fA-F]+)',text)]
        if values:
            d={k:r[k] for k in ['schedule','workers','burst','mode','backend','repetition','path']}
            d.update({f'worker_{i}_completed':v for i,v in enumerate(values)})
            d.update(min_share=min(values)/sum(values),max_share=max(values)/sum(values),
                     coefficient_of_variation=st.pstdev(values)/st.mean(values))
            distributions.append(d)
    csv_rows(a.output/'worker-distribution.csv',distributions)

    lines=['# Extended Eventdev results','',
           'Baseline preserved; see the recorded SHA-256 manifest and completion checks.',
           'Primary cells: four workers, burst 1, seven eligible paired repetitions per scheduling mode and measurement mode. Other cells are exploratory unless explicitly repeated.',
           'All attempted runs remain in source directories. Short attempts are excluded only by the predeclared duration criterion, never by latency value. Setup failures remain separately visible.','',
           '| Schedule | Workers | Burst | Mode | Backend | Reps | Wall M events/s | DPDK M events/s | Mean forward µs | Package µJ/event |',
           '|---|---:|---:|---|---|---:|---:|---:|---:|---:|']
    for r in means:
        latency='—' if r['forward_latency_us'] is None else '%.3f'%r['forward_latency_us']
        energy='—' if r['package_nj_per_event'] is None else '%.3f'%(r['package_nj_per_event']/1000)
        lines.append('| %s | %d | %d | %s | %s | %d | %.3f | %.3f | %s | %s |'%
                     (r['schedule'],r['workers'],r['burst'],r['mode'],r['backend'],r['repetitions'],r['wall_mpps'],r['reported_mpps'],latency,energy))
    lines+=['','## Primary paired comparisons','',
            'DLB/software geometric mean ratios with paired bootstrap 95% intervals; run-level variation only. No multiple-comparison correction.','',
            '| Case | Metric | Ratio | 95% interval | Result |','|---|---|---:|---|---|']
    for name,metrics_ in summary.items():
        if '-w4-b1-' not in name:continue
        for m in ['wall_mpps','forward_latency_us','package_nj_per_event']:
            if m not in metrics_:continue
            x=metrics_[m]
            lines.append('| %s | %s | %s | %s | %s |'%(name,m,'%.3f'%x['ratio'] if 'ratio'in x else '—',
                '%.3f–%.3f'%tuple(x['ci95']) if 'ci95'in x else '—',x['verdict']))
    failures=[r for r in rows if not r['valid']]
    write(a.output/'failures.json',failures)
    lines+=['','## Restrictions and failures','',
            '%d failed measured attempts; %d duration-ineligible or failed attempts retained.'%(len(failures),sum(not r['eligible'] for r in rows)),
            'See failures.json for exact paths. Resource-unavailable setup failures do not establish that a burst size is unsupported.']
    if a.diagnostics and (a.diagnostics/'runs.json').exists():
        diag=json.loads((a.diagnostics/'runs.json').read_text());csv_rows(a.output/'diagnostics.csv',diag)
        lines+=['','## Priority interventions (exploratory)','',
                '| Schedule | Variant | Backend | Forward latency µs |','|---|---|---|---:|']
        for r in diag:
            if r.get('kind')=='priority':lines.append('| %s | %s | %s | %s |'%(r['schedule'],r['variant'],r['backend'],r.get('forward_latency_us')))
        lines+=['','Corrected-return-value ordering checks: %d recorded.'%sum(r['kind']=='correctness' for r in diag)]
    controlled=[]
    if a.controlled and (a.controlled/'runs.json').exists():
        controlled=json.loads((a.controlled/'runs.json').read_text());cg=defaultdict(list);cm=[];cs={}
        for r in controlled:
            if r['kind']=='controlled':cg[(r['schedule'],r['rate_label'])].append(r)
        cmetrics=['end_to_end_mean_us','end_to_end_p50_us','end_to_end_p95_us','end_to_end_p99_us','end_to_end_max_us','first_attempt_mean_us','forward_mean_us','drop_fraction','phase_events_per_second','wall_events_per_second','package_nj_per_event','package0_joules','package1_joules','package_combined_joules','package_combined_watts']
        for key,rs in sorted(cg.items()):
            cs['-'.join(key)]={m:paired(rs,m) for m in cmetrics}
            for b in ['software','dlb']:
                subset=[r for r in rs if r['backend']==b]
                r=dict(schedule=key[0],rate_label=key[1],backend=b,rate=subset[0]['rate'],repetitions=len(subset))
                for m in cmetrics:r[m]=st.mean(x[m] for x in subset)
                r['maximum_observed_latency_us']=max(x['end_to_end_max_us'] for x in subset)
                r['clock_bracket_violations']=sum(x['clock_bracket_violations'] for x in subset)
                cm.append(r)
        write(a.output/'controlled-summary.json',cs);csv_rows(a.output/'controlled-means.csv',cm)
        lines+=['','## Controlled arrivals','',
                'Each latency column below averages run-level statistics across repetitions; maximum is the maximum across runs. Drops must be considered alongside successful-event latency. Histograms use upper-bound quantiles with <0.4% bin error.','',
                '| Schedule | Rate class | Offered events/s | Backend | Mean µs | P50 µs | P95 µs | P99 µs | Maximum µs | Drop % |',
                '|---|---|---:|---|---:|---:|---:|---:|---:|---:|']
        for r in cm:lines.append('| %s | %s | %d | %s | %.3f | %.3f | %.3f | %.3f | %.3f | %.4f |'%
             (r['schedule'],r['rate_label'],r['rate'],r['backend'],r['end_to_end_mean_us'],r['end_to_end_p50_us'],r['end_to_end_p95_us'],r['end_to_end_p99_us'],r['maximum_observed_latency_us'],100*r['drop_fraction']))
        lines+=['','| Schedule | Rate class | Backend | Package 0 J | Package 1 J | Combined J | Combined W |',
                '|---|---|---|---:|---:|---:|---:|']
        for r in cm:lines.append('| %s | %s | %s | %.3f | %.3f | %.3f | %.3f |'%(
            r['schedule'],r['rate_label'],r['backend'],r['package0_joules'],r['package1_joules'],r['package_combined_joules'],r['package_combined_watts']))
        lines+=['','Clock bracket violations across measured controlled/saturation/priority runs: %d.'%sum(r['clock_bracket_violations'] for r in controlled)]
        timebases=[]
        for r in controlled:
            for line in (Path(r['path'])/'stdout.log').read_text().splitlines():
                if line.startswith('TIMEBASE '):
                    tb=json.loads(line[9:]);tb['path']=r['path'];timebases.append(tb)
        write(a.output/'timebase-checks.json',timebases)
        if timebases:
            ppm=[1e6*(x['observed_hz']/x['timer_hz']-1) for x in timebases]
            lines+=['Measured timer frequencies: %s Hz; monotonic-raw calibration error range %.2f to %.2f ppm over ~100 ms checks.'%
                    (sorted({x['timer_hz'] for x in timebases}),min(ppm),max(ppm)),
                    'These checks bound observed clock behavior during probes; they do not prove zero offset throughout every run.']

    timed=[]
    if a.timed:
        timed=json.loads((a.timed/'runs.json').read_text())
        csv_rows(a.output/'timed-runs.csv',timed)
        csv_rows(a.output/'timed-telemetry.csv',telemetry_rows(a.timed))
        lines+=['','## Separate Nov 29 timed diagnostic build','',
                'These measurements use an isolated modified executable and selected idle NUMA-0 physical cores. They are not pooled with Nov 28 fixed-count runs. The burst worker explicitly requests the selected dequeue size; port depth and producer enqueue request match it. Other parameters and telemetry collection are constant. Only completed events enter rates and forwarding means; uncompleted queued events at shutdown are not latency samples.',
                'Burst sweep: one exploratory pair per cell. Priority interventions: two exploratory pairs per cell. Neither supports a primary seven-pair inference. Wall throughput includes process setup and cleanup; through-join throughput uses completed events divided by monotonic-raw time from status-loop start through worker join. DPDK reporting is retained separately.','',
                '| Kind | Schedule | Burst | Mode | Variant | Rep | Backend | Valid | Wall M events/s | DPDK M events/s | Final forward µs |',
                '|---|---|---:|---|---|---:|---|---|---:|---:|---:|']
        for r in timed:
            if r['kind']=='smoke':continue
            def fmt(k):return '—' if r.get(k) is None else '%.3f'%r[k]
            lines.append('| %s | %s | %d | %s | %s | %d | %s | %s | %s | %s | %s |'%(
                r['kind'],r['schedule'],r['burst'],r['mode'],r['variant'],r['repetition'],r['backend'],r['valid'],fmt('wall_mpps'),fmt('reported_mpps'),fmt('final_mean_forward_us') if r['mode']=='latency' else '—'))
        write(a.output/'timed-failures.json',[r for r in timed if not r['valid']])
    lines+=['','## Machine-state batches','',
            'Nov 29 inspection found unrelated CPU-bound processes on physical cores 2–7, overlapping the original placement. The reported maximum CPU frequency and online CPU set also differed from earlier metadata. No driver, CPU-frequency, binding, or other shared setting was changed by these scripts. Nov 28 supplementary slowdowns/timeouts are retained as contention-confounded observations; they do not isolate a backend effect.',
            'Nov 29 controlled and timed runs reserve main=8, producer=9, software service=11, workers=14,16,18,26, observer=27. Both backends reserve the same cores; only software actively uses a scheduler service core. Metadata verifies distinct physical cores local to DLB. This placement reduces observed contention but does not isolate package energy from unrelated workloads.',
            'The original burst sweep varied producer enqueue request and configured dequeue port depth, while the bundled worker requested 16 events on each burst dequeue. The new timed build removes that request-size mismatch. Neither batch is relabeled or pooled with the other.']
    lines+=['','## Interpretation limits','',
            'Measurement batches are not pooled across machine-state changes. Nov 28 supplementary anchors experienced contention and are not substituted into sweep plots. Primary four-worker/burst-1 cells used telemetry; other sweep cells did not, which limits direct scaling comparisons. Bundled dequeue calls request 16 events regardless of configured port depth, so the original burst plot is a producer-burst/port-depth sweep, not a matched dequeue-call-size sweep.',
            'Worker completion balance is in worker-distribution.csv; selected raw queue depth, admission-retry and poll fields are in telemetry-selected.csv. Package energy includes both sockets, startup/cleanup, and unrelated host activity. It is not accelerator-only or wall-plug energy. Per-package joules and raw performance counters are available in CSV and original run records.',
            'Bundled forwarding latency excludes the first queue wait and enabling it changes global queue priorities. DLB and software advertise different global queue-QoS capabilities. See SOURCE_AUDIT.md for exact code and measured queue placement.',
            'The 64 ordered-sequence setting is a configured allocation request, not a measured physical reorder-buffer capacity. No hardware-reordering attribution is established by these experiments.',
            'Single-pair worker/burst cells describe this observation only. Repeated primary intervals do not include systematic error from the host or measurement method. Failed, high-latency, and short attempts are retained.','']
    (a.output/'REPORT.md').write_text('\n'.join(lines))
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    plot_means=means[:]
    for dimension,selector,name in [('workers',lambda r:r['burst']==1,'workers'),('burst',lambda r:r['workers']==4,'bursts')]:
        fig,axes=plt.subplots(2,3,figsize=(13,7),constrained_layout=True)
        for ri,s in enumerate(['p','o']):
            for ci,(mode,m,title,factor) in enumerate([('throughput','wall_mpps','Wall throughput (M events/s)',1),('latency','forward_latency_us','Forward latency (µs, log scale)',1),('throughput','package_nj_per_event','Package energy/event (µJ)',.001)]):
                ax=axes[ri,ci]
                for b in ['software','dlb']:
                    rs=sorted([r for r in plot_means if r['schedule']==s and r['backend']==b and r['mode']==mode and selector(r) and r[m] is not None],key=lambda r:r[dimension])
                    ax.plot([r[dimension] for r in rs],[r[m]*factor for r in rs],marker='o',label=b)
                if ci==1:ax.set_yscale('log')
                ax.set_title(('Parallel: ' if s=='p' else 'Ordered: ')+title);ax.set_xlabel(dimension);ax.set_xticks(sorted({r[dimension] for r in means if selector(r)}));ax.grid(alpha=.3);ax.legend()
        fig.suptitle('Nov 28 Eventdev: exploratory sweeps; primary anchor uses telemetry')
        fig.savefig(a.output/(name+'.svg'));fig.savefig(a.output/(name+'.png'),dpi=150);plt.close(fig)
    if timed:
        fig,axes=plt.subplots(2,3,figsize=(13,7),constrained_layout=True)
        for ri,s in enumerate(['p','o']):
            for ci,(mode,metric,title,scale) in enumerate([
                ('throughput','wall_mpps','Wall M events/s',1),
                ('latency','final_mean_forward_us','Final mean forward µs',1),
                ('throughput','package_nj_per_event','Combined package µJ/event',.001)]):
                ax=axes[ri,ci]
                for b in ['software','dlb']:
                    selected=sorted([r for r in timed if r['kind']=='burst' and r['schedule']==s and r['mode']==mode and r['backend']==b and r['valid'] and r.get(metric) is not None],key=lambda r:r['burst'])
                    ax.plot([r['burst'] for r in selected],[r[metric]*scale for r in selected],marker='o',label=b)
                ax.set_title(s+': '+title);ax.set_xlabel('Matched requested burst');ax.set_xticks([1,4,8,16,32]);ax.grid(alpha=.3);ax.legend()
                if ci==1:ax.set_yscale('log')
        fig.suptitle('Nov 29 isolated timed build: matched burst sweep, exploratory single pairs')
        fig.savefig(a.output/'timed-bursts.svg');fig.savefig(a.output/'timed-bursts.png',dpi=150);plt.close(fig)
    if controlled:
        fig,axes=plt.subplots(2,2,figsize=(11,7),constrained_layout=True)
        for ri,s in enumerate(['p','o']):
            for ci,(m,title) in enumerate([('end_to_end_mean_us','Mean end-to-end latency (µs)'),('end_to_end_p99_us','P99 end-to-end latency (µs)')]):
                for b in ['software','dlb']:
                    rs=sorted([r for r in cm if r['schedule']==s and r['backend']==b],key=lambda r:r['rate'])
                    axes[ri,ci].plot([r['rate']/1e6 for r in rs],[r[m] for r in rs],marker='o',label=b)
                axes[ri,ci].set_title(s+': '+title);axes[ri,ci].set_yscale('log');axes[ri,ci].set_xlabel('Offered million events/s');axes[ri,ci].legend();axes[ri,ci].grid(alpha=.3)
        fig.suptitle('Identical offered rates; inspect drop fractions before comparing latency')
        fig.savefig(a.output/'controlled.svg');fig.savefig(a.output/'controlled.png',dpi=150)
    print('Report created:',a.output)

if __name__=='__main__':main()
