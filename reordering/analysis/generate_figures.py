#!/usr/bin/env python3
"""Reproduce DLB 2.0 EXP1–5 figures from the original DLB1 CSVs.
Run from any directory: python3 reordering/analysis/generate_figures.py
Or pass --results and --output explicitly. No device access required.
"""
import argparse
import math
from pathlib import Path
import numpy as np
import pandas as pd
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

ROOT = Path(__file__).resolve().parent.parent
FILES = {
    1: 'exp1_rob_capacity_dlb1.csv',
    2: 'exp2_rob_partitioning_dlb1.csv',
    3: 'exp3_rob_reclamation_dlb1.csv',
    4: 'exp4_rob_wraparound_dlb1.csv',
    5: 'exp5_rob_retirement_dlb1.csv',
}
plt.rcParams.update({'font.size': 10, 'axes.labelsize': 10,
    'axes.titlesize': 11, 'legend.fontsize': 8, 'pdf.fonttype': 42,
    'ps.fonttype': 42, 'axes.spines.top': False, 'axes.spines.right': False,
    'figure.dpi': 120, 'savefig.dpi': 300, 'lines.linewidth': 1.6})


def require(condition, message):
    if not condition:
        raise ValueError(message)


def load(path, number, status):
    d = pd.read_csv(path / FILES[number])
    require(not d.empty, f'EXP{number}: empty CSV')
    allowed = ['PASS', 'PENDING'] if number == 4 else ['PASS']
    bad = ~d[status].isin(allowed)
    require(not bad.any(), f'EXP{number}: {bad.sum()} failed/unknown records; inspect CSV before plotting')
    print(f'EXP{number}: {len(d):,} records loaded from {FILES[number]}')
    return d


def stats(d, keys, metric):
    require(not d.empty, f'No rows for {metric}, grouped by {keys}')
    require(d[metric].notna().all() and np.isfinite(d[metric]).all(), f'Nonfinite {metric}')
    def p95(x):
        a = np.sort(x.to_numpy())
        return a[math.ceil(.95 * len(a)) - 1]
    return (d.groupby(keys, dropna=False)[metric]
            .agg(n='size', minimum='min', median='median', p95=p95, maximum='max')
            .reset_index())


class Plotter:
    def __init__(self, output):
        self.output = output
        self.output.mkdir(parents=True, exist_ok=True)
        self.tables = []

    def summarize(self, d, keys, metric, name, series=None):
        s = stats(d, keys, metric)
        self.tables.append(s.assign(figure=name, metric=metric, series=series or "all"))
        return s

    def axes(self, size=(5.5, 3.5)):
        fig, ax = plt.subplots(figsize=size, constrained_layout=True)
        ax.grid(axis='y', alpha=.22)
        ax.set_axisbelow(True)
        return fig, ax

    def save(self, fig, name):
        for ext in ('pdf', 'png'):
            fig.savefig(self.output / f'{name}.{ext}', bbox_inches='tight')
        plt.close(fig)
        print(f'  Saved {name}.pdf and .png')

    def line(self, ax, d, x, metric, label, name, style='-', timing=False, scale=1):
        s = self.summarize(d, [x], metric, name, label).sort_values(x)
        m = s['median'].to_numpy() / scale
        lo = s['minimum'].to_numpy() / scale
        hi = s['p95' if timing else 'maximum'].to_numpy() / scale
        ax.errorbar(s[x], m, yerr=[m-lo, hi-m], fmt='o'+style,
                    capsize=3, markersize=4, label=label)
        return s

    def bars(self, ax, d, x, metric, labels, name, timing=False, width=.65, offset=0, label=None):
        s = self.summarize(d, [x], metric, name, label).set_index(x).reindex(labels)
        require(s['n'].notna().all(), f'{name}: missing category')
        m = s['median'].to_numpy()
        lo = s['minimum'].to_numpy()
        hi = s['p95' if timing else 'maximum'].to_numpy()
        ax.bar(np.arange(len(labels)) + offset, m, width,
               yerr=[m-lo, hi-m], capsize=3, label=label)
        return s
#!/usr/bin/env python3
"""Reproduce DLB 2.0 EXP1–5 figures from the original DLB1 CSVs.
Run from any directory: python3 reordering/analysis/generate_figures.py
Or pass --results and --output explicitly. No device access required.
"""
import argparse
import math
from pathlib import Path
import numpy as np
import pandas as pd
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

ROOT = Path(__file__).resolve().parent.parent
FILES = {
    1: 'exp1_rob_capacity_dlb1.csv',
    2: 'exp2_rob_partitioning_dlb1.csv',
    3: 'exp3_rob_reclamation_dlb1.csv',
    4: 'exp4_rob_wraparound_dlb1.csv',
    5: 'exp5_rob_retirement_dlb1.csv',
}
plt.rcParams.update({'font.size': 10, 'axes.labelsize': 10,
    'axes.titlesize': 11, 'legend.fontsize': 8, 'pdf.fonttype': 42,
    'ps.fonttype': 42, 'axes.spines.top': False, 'axes.spines.right': False,
    'figure.dpi': 120, 'savefig.dpi': 300, 'lines.linewidth': 1.6})


def require(condition, message):
    if not condition:
        raise ValueError(message)


def load(path, number, status):
    d = pd.read_csv(path / FILES[number])
    require(not d.empty, f'EXP{number}: empty CSV')
    allowed = ['PASS', 'PENDING'] if number == 4 else ['PASS']
    bad = ~d[status].isin(allowed)
    require(not bad.any(), f'EXP{number}: {bad.sum()} failed/unknown records; inspect CSV before plotting')
    print(f'EXP{number}: {len(d):,} records loaded from {FILES[number]}')
    return d


def stats(d, keys, metric):
    require(not d.empty, f'No rows for {metric}, grouped by {keys}')
    require(d[metric].notna().all() and np.isfinite(d[metric]).all(), f'Nonfinite {metric}')
    def p95(x):
        a = np.sort(x.to_numpy())
        return a[math.ceil(.95 * len(a)) - 1]
    return (d.groupby(keys, dropna=False)[metric]
            .agg(n='size', minimum='min', median='median', p95=p95, maximum='max')
            .reset_index())


class Plotter:
    def __init__(self, output):
        self.output = output
        self.output.mkdir(parents=True, exist_ok=True)
        self.tables = []

    def summarize(self, d, keys, metric, name, series=None):
        s = stats(d, keys, metric)
        self.tables.append(s.assign(figure=name, metric=metric, series=series or "all"))
        return s

    def axes(self, size=(5.5, 3.5)):
        fig, ax = plt.subplots(figsize=size, constrained_layout=True)
        ax.grid(axis='y', alpha=.22)
        ax.set_axisbelow(True)
        return fig, ax

    def save(self, fig, name):
        for ext in ('pdf', 'png'):
            fig.savefig(self.output / f'{name}.{ext}', bbox_inches='tight')
        plt.close(fig)
        print(f'  Saved {name}.pdf and .png')

    def line(self, ax, d, x, metric, label, name, style='-', timing=False, scale=1):
        s = self.summarize(d, [x], metric, name, label).sort_values(x)
        m = s['median'].to_numpy() / scale
        lo = s['minimum'].to_numpy() / scale
        hi = s['p95' if timing else 'maximum'].to_numpy() / scale
        ax.errorbar(s[x], m, yerr=[m-lo, hi-m], fmt='o'+style,
                    capsize=3, markersize=4, label=label)
        return s

    def bars(self, ax, d, x, metric, labels, name, timing=False, width=.65, offset=0, label=None):
        s = self.summarize(d, [x], metric, name, label).set_index(x).reindex(labels)
        require(s['n'].notna().all(), f'{name}: missing category')
        m = s['median'].to_numpy()
        lo = s['minimum'].to_numpy()
        hi = s['p95' if timing else 'maximum'].to_numpy()
        ax.bar(np.arange(len(labels)) + offset, m, width,
               yerr=[m-lo, hi-m], capsize=3, label=label)
        return s

    def exp1(self, d):
        name = 'exp1_capacity'
        x = d[d['mode'].isin(['ordered_held', 'unordered_held'])].copy()
        require(x['stall_operation'].isin(['none', 'worker_receive']).all(),
                'EXP1: another stall stage present; later+1 is not a valid reception proxy')
        x['held_stage_received'] = x['later_forwarded_while_held'] + 1
        w = x.loc[x['mode']=='ordered_held', 'sequence_numbers'].unique()
        require(len(w)==1, 'EXP1: mixed sequence allocations')
        fig, ax = self.axes()
        for mode, label, style in [('ordered_held','Ordered, head held','-'),
                                  ('unordered_held','Unordered, head held','--')]:
            self.line(ax, x[x['mode']==mode], 'events', 'held_stage_received', label, name, style)
        ax.axhline(w[0], color='0.4', linestyle=':', label='Configured ordered limit')
        ax.set(xlabel='Workload size (events)', ylabel='Events received before head forwarding',
               xticks=sorted(x.events.unique()), ylim=(0,None))
        ax.legend(loc='upper left'); self.save(fig,name)

    def exp2(self, d):
        name = 'exp2_partitioning'
        x = d[(d.test=='simultaneous') & (d.combined_boundary_probed==1) & (d.pre_release_sampled==1)]
        keys = ['trial','requested_group_a','requested_group_b','cq_depth','ldb_credits',
                'event_state_per_port','events','sequence_numbers']
        require(not x.duplicated(keys+['queue']).any(), 'EXP2: duplicate queue rows')
        p = x.pivot(index=keys, columns='queue', values='pre_release_received').reset_index()
        require({'A','B'}.issubset(p.columns) and p[['A','B']].notna().all().all(), 'EXP2: incomplete pairs')
        p['Combined'] = p.A + p.B
        reported = x.groupby(keys)['combined_held_window'].agg(['min','max']).reset_index()
        check = p.merge(reported,on=keys,validate='one_to_one')
        require(((check.Combined==check['min']) & (check.Combined==check['max'])).all(),
                'EXP2: combined counts disagree')
        fig, ax = self.axes()
        q = p.melt(id_vars=keys, value_vars=['A','B','Combined'], var_name='queue',value_name='occupied')
        self.bars(ax,q,'queue','occupied',['A','B','Combined'],name)
        ax.set(xticks=range(3),xticklabels=['Queue A','Queue B','Combined'],
               ylabel='Events received with both heads held',ylim=(0,None))
        self.save(fig,name)

        name='exp2_independent_progress'
        a=d[(d.test=='independent') & (d.queue=='A') & (d.pre_release_sampled==1)]
        b=d[(d.test=='independent') & (d.queue=='B') & (d.peer_block_probed==1)]
        p=a.merge(b,on=keys,suffixes=('_a','_b'),validate='one_to_one')
        require(len(p)==len(a)==len(b) and len(p)>0,'EXP2: independent trial pairs missing')
        # A sampled before its head is released; B sampled while A is blocked.
        q=pd.DataFrame({'A forwarded':p.pre_release_forwarded_a,
                        'B forwarded':p.forwarded_while_peer_blocked_b,
                        'A delivered':p.pre_release_delivered_a,
                        'B delivered':p.delivered_while_peer_blocked_b}).melt(var_name='category',value_name='events')
        fig, ax=self.axes()
        order=['A forwarded','B forwarded','A delivered','B delivered']
        self.bars(ax,q,'category','events',order,name)
        ax.set(xticks=range(4),xticklabels=['A\nforwarded','B\nforwarded','A\ndelivered','B\ndelivered'],
               ylabel='Events during A head-held condition',ylim=(0,None))
        self.save(fig,name)

    def exp3(self,d):
        name='exp3_prefix_reclamation'
        x=d[(d['mode']=='partial') & (d.phase=='probe_without_consumer_calls')]
        require(((x.downstream_received==0)&(x.downstream_released==0)&(x.held_k_id==x.k)).all(),
                'EXP3: unexpected partial-probe state')
        fig, ax=self.axes()
        for cq, q in x.groupby('cq_depth'):
            self.line(ax,q,'k','newly_schedulable_since_last_phase',f'CQ {cq} profile',name,
                      '-' if cq==x.cq_depth.min() else '--')
        ks=sorted(x.k.unique())
        ax.plot(ks,ks,':',color='0.4',label='Model: reclaimed = K')
        ax.set(xlabel='Second held event position K',ylabel='Newly schedulable events',xticks=ks,ylim=(0,None))
        ax.legend();self.save(fig,name)

        name='exp3_reclamation_stage'
        phases=['head_held_boundary','head_forwarded','probe_without_consumer_calls']
        x=d[(d['mode']=='scheduling_disabled') & d.phase.isin(phases)].copy()
        require(((x.downstream_received==0)&(x.downstream_released==0)&(x.downstream_scheduling_enabled==0)).all(),
                'EXP3: disabled-consumer control not clean')
        fig,ax=self.axes()
        for metric,offset,label in [('worker_received',-.18,'Worker receptions'),('downstream_received',.18,'Consumer receptions')]:
            self.bars(ax,x,'phase',metric,phases,name,width=.34,offset=offset,label=label)
        ax.set(xticks=range(3),xticklabels=['Head held','Head forwarded','Extra event\nprobe'],
               ylabel='Cumulative event count',ylim=(0,None))
        ax.legend(loc='center right'); self.save(fig,name)

    def exp4(self,d):
        keys=['trial','mode','group','sequence_numbers','workload','ldb_credits','cq_depth',
              'held_worker_event_state','stride','requested_cycles']
        final=d[d.phase=='complete']
        require(not final.empty and (final.final_validation=='PASS').all(), 'EXP4: incomplete final status')
        require(not final.duplicated(keys).any(),'EXP4: trial keys not unique')
        require((final[['order_errors','duplicates','missing']]==0).all().all(),'EXP4: final event validation errors')
        x=d.merge(final[keys],on=keys,how='inner',validate='many_to_one')
        require(len(x)==len(d),'EXP4: phase records missing a matching PASS trial')
        confirmed=x[(x.phase=='held_boundary') & (x.probe_result=='expected_timeout') & (x.stall_operation=='worker_receive')]
        print(f'  Confirmed full-window probes: {len(confirmed):,}; inconclusive: {(x.probe_result=="inconclusive_no_extra_event").sum():,}')
        name='exp4_continuous_reuse'
        q=confirmed[confirmed['mode']=='full_reuse']
        fig,ax=self.axes()
        for cq,z in q.groupby('cq_depth'):
            self.line(ax,z,'cycle','effective_window_or_lower_bound',f'CQ {cq} profile',name,
                      '-' if cq==q.cq_depth.min() else '--')
        ax.set(xlabel='Full-window reuse cycle (1-, 10-, 100-cycle trials)',ylabel='Confirmed ordering window (events)',ylim=(0,None))
        ax.legend(loc='lower right'); self.save(fig,name)

        name='exp4_sliding_window'
        q=x[(x['mode']=='sliding_reuse') & (x.phase=='sliding_advance') &
            (x.probe_result=='expected_timeout') & (x.stall_operation=='worker_receive')]
        print(f'  Confirmed sliding advances: {len(q):,}')
        fig,ax=self.axes()
        for cq,z in q.groupby('cq_depth'):
            self.line(ax,z,'stride','newly_schedulable',f'CQ {cq} profile',name,
                      '-' if cq==q.cq_depth.min() else '--')
        strides=sorted(q.stride.unique())
        ax.plot(strides,strides,':',color='0.4',label='Model: reclaimed = stride')
        ax.set(xlabel='Logical head advance (events)',ylabel='Newly schedulable events',xticks=strides,ylim=(0,None))
        ax.legend(); self.save(fig,name)

    def exp5(self,d):
        require((d[['order_errors','duplicates','missing']]==0).all().all(),'EXP5: event validation errors')
        require(d.id.is_unique and (d.units=='ns').all(),'EXP5: unexpected IDs or timing units')
        expected=np.where(d['mode']=='scheduling_recovery',d.sequence_numbers+1,d.prefix)
        require((d.received==expected).all(),'EXP5: wrong received counts')
        print('  Trial counts by configuration:', d.groupby(['mode','prefix','cq_depth','receive_batch_limit']).size().value_counts().to_dict())
        name='exp5_delivery_latency'
        x=d[(d['mode']=='ordered_held')&(d.receive_batch_limit==1)]
        fig,ax=self.axes((6.2,3.8))
        for cq,z in x.groupby('cq_depth'):
            style='-' if cq==x.cq_depth.min() else '--'
            for metric,label in [('first_from_end_ns','First'),('last_from_end_ns','Final')]:
                self.line(ax,z,'prefix',metric,f'{label}, CQ {cq}',name,style,timing=True,scale=1000)
        ax.set(xlabel='Completed prefix length, including head (events)',ylabel='Latency from forward return (µs)',
               xticks=sorted(x.prefix.unique()),ylim=(0,None))
        ax.legend();self.save(fig,name)

        name='exp5_drain_bandwidth'
        x=d[(d['mode'].isin(['ordered_held','unordered','direct'])) & (d.receive_batch_limit==8) &
            (d.prefix==d.sequence_numbers)].copy()
        # One receive call cannot yield a first-to-last rate. Exclude undefined samples.
        invalid=(x.successful_receive_calls<2)|(x.first_to_last_ns<=0)
        print(f'  Undefined drain-rate samples excluded: {invalid.sum()}')
        x=x[~invalid]
        fig,ax=self.axes()
        modes=['ordered_held','unordered','direct']; profiles=sorted(x.cq_depth.unique())
        require(len(profiles)==2,'EXP5: expected two resource profiles')
        for i,cq in enumerate(profiles):
            self.bars(ax,x[x.cq_depth==cq],'mode','drain_events_per_us',modes,name,timing=True,
                      width=.34,offset=(-.18 if i==0 else .18),label=f'CQ {cq} profile')
        ax.set(xticks=range(3),xticklabels=['Ordered','Unordered','Direct bypass'],
               ylabel='Observed drain rate (events/µs)',ylim=(0,None))
        ax.legend();self.save(fig,name)

        name='exp5_scheduling_recovery'
        x=d[(d['mode']=='scheduling_recovery')&(d.receive_batch_limit==1)]
        fig,ax=self.axes()
        for cq,z in x.groupby('cq_depth'):
            self.line(ax,z,'prefix','recovery_from_end_ns',f'CQ {cq} profile',name,
                      '-' if cq==x.cq_depth.min() else '--',timing=True,scale=1000)
        ax.set(xlabel='Completed prefix length (events)',ylabel='Worker recovery from forward return (µs)',
               xticks=sorted(x.prefix.unique()),ylim=(0,None))
        ax.legend();self.save(fig,name)

    def finish(self):
        if self.tables:
            pd.concat(self.tables,ignore_index=True,sort=False).to_csv(self.output/'figure_statistics.csv',index=False)
        (self.output/'figure_notes.txt').write_text(
            'Figures generated from DLB1 CSVs. Lines/bars show medians; whiskers show min–max for EXP1–4 '
            'and min–nearest-rank p95 for EXP5 (not confidence intervals). Zero-width whiskers are expected '
            'for deterministic results. figure_statistics.csv also records maxima and sample counts; '
            'latency statistics there are in nanoseconds, plots in microseconds. Statistics rows combine '
            'only the profiles indicated by each plotted series; series identifiers are recorded in the series column.\n'
            'EXP1 uses workload size, not the number accepted before the stall, and later_forwarded_while_held+1 '
            'as the pre-head worker-reception proxy (valid for worker_receive/none stall stages).\n'
            'EXP2 combined counts pair A and B within the same trial/configuration. Independent progress compares '
            'A at its held-head sample with B while A is blocked.\n'
            'EXP3 partial probes precede consumer calls. Disabled-consumer control is a distinct test.\n'
            'EXP4 full-reuse curve includes confirmed full-window probes from 1-, 10-, and 100-cycle trials; '
            'inconclusive probes are excluded. Sliding points represent repeated advances, not independent trials.\n'
            'EXP5 timing is software-observed, not physical ROB latency or retirement width. Resource profiles '
            'vary CQ depth, credits and event-state together. Direct bypass uses the atomic output queue, '
            'not a DLB directed queue. Drain rate excludes events observed in the first receive call.\n',encoding='utf-8')


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--results',type=Path,default=ROOT/'results')
    parser.add_argument('--output',type=Path,default=ROOT/'figures')
    parser.add_argument('--experiments',type=int,nargs='+',choices=range(1,6),default=list(range(1,6)))
    args=parser.parse_args()
    plotter=Plotter(args.output)
    for n in args.experiments:
        d=load(args.results,n,{1:'validation',2:'validation',3:'final_validation',4:'final_validation',5:'status'}[n])
        getattr(plotter,f'exp{n}')(d)
    plotter.finish()
    print(f'Done. Figures and statistics: {args.output.resolve()}')

if __name__=='__main__':
    main()
