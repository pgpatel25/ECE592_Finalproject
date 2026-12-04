"""Read-only machine inspection and non-overwriting run capture."""
import csv
import hashlib
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import time
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from compare_eventdev import Energy, ROOT, ANSI
DPDK = ROOT / 'dlb/dpdk/dpdk-stable-25.11.2'
EVENTS = ['cycles', 'instructions', 'cache-misses', 'context-switches', 'cpu-migrations']


def write(path, data):
    path.write_text(json.dumps(data, indent=2))


def inspect():
    allowed = os.sched_getaffinity(0)
    topology = []
    for line in subprocess.check_output(['lscpu', '-p=CPU,CORE,SOCKET,NODE'], text=True).splitlines():
        if not line.startswith('#'):
            cpu, core, package, node = map(int,line.split(','))
            if cpu in allowed:
                topology.append(dict(cpu=cpu, core=core, package=package, node=node))
    dev = Path('/sys/class/dlb2/dlb0/device')
    node = int((dev/'numa_node').read_text())
    chosen, seen = [], set()
    for r in topology:
        key=(r['package'],r['core'])
        if r['node']==node and key not in seen:
            chosen.append(r['cpu']); seen.add(key)
    if len(chosen)<19:
        raise RuntimeError('Need 19 distinct permitted local physical cores for 16 workers')
    # Keep baseline CPU assignment while verifying it, and select a spare monitor core.
    cores = dict(main=chosen[0], producer=chosen[1], service=chosen[4],
                 workers=chosen[2:4]+chosen[5:19], observer=chosen[19] if len(chosen)>19 else None)
    override=os.environ.get('EVENTBENCH_CORES')
    if override:
        selected=[int(x) for x in override.split(',')]
        if len(selected)<8 or len(set(selected))!=len(selected):
            raise RuntimeError('EVENTBENCH_CORES needs main,producer,service,at least 4 workers,observer')
        topo={r['cpu']:r for r in topology}
        if not set(selected)<=set(topo) or any(topo[x]['node']!=node for x in selected):
            raise RuntimeError('Override CPUs must be allowed and local to DLB')
        if len({(topo[x]['package'],topo[x]['core']) for x in selected})!=len(selected):
            raise RuntimeError('Override must use distinct physical cores')
        cores=dict(main=selected[0],producer=selected[1],service=selected[2],workers=selected[3:-1],observer=selected[-1])
    resources={p.name:int(p.read_text()) for p in (dev/'avail_resources').iterdir()}
    if resources['num_ldb_ports']<16 or resources['num_ldb_queues']<2 or resources['num_sched_domains']<1:
        raise RuntimeError('Insufficient available DLB resources')
    probe=subprocess.run(['perf','stat','-x,','-e',','.join(EVENTS),'--','true'],capture_output=True,text=True)
    return dict(lscpu=subprocess.check_output(['lscpu'],text=True),
                process_snapshot=subprocess.check_output(['ps','-eo','pid,ni,cls,psr,pcpu,comm','--sort=-pcpu'],text=True),
                cores_override=override, topology=topology, cores=cores, dlb_numa=node, resources=resources,
                sequence_groups={p.name:int(p.read_text()) for p in (dev/'sequence_numbers').iterdir()},
                driver_version=(dev/'driver_ver').read_text().strip(), perf_probe=probe.stderr,
                perf_available=probe.returncode==0, uname=list(os.uname()),
                meminfo=Path('/proc/meminfo').read_text(), loadavg=Path('/proc/loadavg').read_text(),
                perf_event_paranoid=Path('/proc/sys/kernel/perf_event_paranoid').read_text().strip())


def manifest(root):
    return {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in root.rglob('*') if p.is_file()}


def telemetry(prefix, requests):
    paths=[Path('/run/user')/str(os.getuid())/'dpdk'/prefix/'dpdk_telemetry.v2',
           Path('/var/run/dpdk')/prefix/'dpdk_telemetry.v2']
    for path in paths:
        if path.exists():
            with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as s:
                s.settimeout(.2); s.connect(str(path)); greeting=json.loads(s.recv(65536))
                result={'greeting':greeting}
                for cmd in requests:
                    s.send(cmd.encode()); result[cmd]=json.loads(s.recv(262144))
                return result
    return {'unavailable':'telemetry socket not present'}


def capture(cmd, directory, metadata, timeout=900, env=None, observe=False):
    directory.mkdir(parents=True,exist_ok=False)
    write(directory/'command.json', dict(argv=cmd,env_overrides=env or {},cwd=str(Path.cwd())))
    prefix=next((x.split('=',1)[1] for x in cmd if x.startswith('--file-prefix=')), '')
    actual=cmd[:]
    if metadata['perf_available']:
        actual=['perf','stat','-x,','-o',str(directory/'perf.csv'),'-e',','.join(EVENTS),'--']+actual
    resource_dir=Path('/sys/class/dlb2/dlb0/device/avail_resources')
    write(directory/'resources-before.json',{p.name:p.read_text().strip() for p in resource_dir.iterdir()})
    energy=Energy(); start=time.monotonic(); last=0
    before=Path('/proc/loadavg').read_text()
    write(directory/'environment-before.json',dict(loadavg=before,cpu_stat=Path('/proc/stat').read_text(),
          lscpu=subprocess.check_output(['lscpu'],text=True),
          processes=subprocess.check_output(['ps','-eo','pid,ni,cls,psr,pcpu,comm','--sort=-pcpu'],text=True)))
    with (directory/'stdout.log').open('x') as out, (directory/'telemetry.jsonl').open('x') as tel:
        proc=subprocess.Popen(actual,stdout=out,stderr=subprocess.STDOUT,
                              env={**os.environ,**(env or {})},start_new_session=True)
        timedout=False
        try:
            while proc.poll() is None:
                time.sleep(.05); energy.sample(); elapsed=time.monotonic()-start
                if observe and elapsed-last>=5:
                    req=['/eventdev/info,0','/eventdev/dev_xstats,0']
                    req += ['/eventdev/queue_xstats,0,%d'%i for i in range(2)]
                    req += ['/eventdev/port_xstats,0,%d'%i for i in range(17)]
                    try: snapshot=telemetry(prefix,req)
                    except (OSError,ValueError) as e: snapshot={'error':str(e)}
                    tel.write(json.dumps(dict(wall_seconds=elapsed,stats=snapshot))+'\n');tel.flush();last=elapsed
                if elapsed>timeout:
                    timedout=True;break
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid,signal.SIGTERM)
                try: proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid,signal.SIGKILL);proc.wait()
    energy.sample(); elapsed=time.monotonic()-start; packages=energy.joules()
    row=dict(command=cmd,wall_seconds=elapsed,returncode=proc.returncode,timeout=timedout,
             load_before=before,load_after=Path('/proc/loadavg').read_text(),power_error=energy.error,
             package0_joules=packages.get('package-0') if packages else None,
             package1_joules=packages.get('package-1') if packages else None,
             package_combined_joules=sum(packages.values()) if packages else None)
    row['package_combined_watts']=row['package_combined_joules']/elapsed if packages else None
    if (directory/'perf.csv').exists():
        row['perf']={}
        for line in (directory/'perf.csv').read_text().splitlines():
            parts=line.split(',')
            if len(parts)>=3 and parts[2] in EVENTS:
                try: value=float(parts[0])
                except ValueError: value=None
                row['perf'][parts[2]]=dict(value=value,raw=line)
    write(directory/'capture.json',row)
    return row, ANSI.sub('',(directory/'stdout.log').read_text())


def csv_rows(path, rows):
    flat=[]
    for r in rows:
        row={k:v for k,v in r.items() if not isinstance(v,(list,dict))}
        for event, result in r.get('perf',{}).items(): row['perf_'+event]=result['value']
        flat.append(row)
    keys=sorted(set().union(*(r.keys() for r in flat)))
    with path.open('w') as f:
        w=csv.DictWriter(f,fieldnames=keys); w.writeheader();w.writerows(flat)
