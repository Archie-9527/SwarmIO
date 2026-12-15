#!/usr/bin/env python3
"""512 B report study, single or dual DSA. No module or binding changes."""
import argparse,datetime,hashlib,json,os,random,shlex,shutil,subprocess,sys,statistics
from pathlib import Path as P
from analyze import save,curve,peaks,report,split,load
from build import WORK,ROOT,benchmark
from common import check_controller,PARAMS,VDEV
sys.path.insert(0,str(WORK/'src-async/benchmarks/async-io'))
if not (WORK/'src-async/benchmarks/async-io/run_throughput.py').exists():
    sys.path.insert(0,str(ROOT/'bam/benchmarks/async-io'))
import run_throughput as aio
sys.path.insert(0,str(ROOT/'script'))
import collect_bam_io as c

B=WORK/'baseline/bin/nvm-block-bench'
A=WORK/'async/bin/nvm-async-io-bench'
D=WORK/'profile/bin/nvm-block-bench'
N=4194304
BOOT=P('/proc/sys/kernel/random/boot_id')
def require(value,msg):
    if not value:raise RuntimeError(msg)

TIMING_BY_TARGET = {10: "800 49200", 20: "400 49600"}

def config(a):
    st=a.device.stat()
    require((P('/sys/class/misc/libnvm0/dev')).read_text().strip()==f'{os.major(st.st_rdev)}:{os.minor(st.st_rdev)}','device mismatch')
    check_controller(B,a.dsa)
    require(subprocess.run(['fuser',str(a.device)],capture_output=True).returncode==1,'device busy')
    cfg={k:(PARAMS/k).read_text().strip() for k in aio.MODULE_KNOBS if (PARAMS/k).exists()}
    for k,v in dict(num_service_units=4*a.dsa,num_workers_per_service_unit=1,prepare_unload=0,
                    dma_batch_size=32,dsa_wq_sizes='2,30',num_dma_descs_per_worker=30).items():
        require(cfg.get(k)==str(v),f'Expected {k}={v}, got {cfg.get(k)}')
    for k,v in [('read_times', TIMING_BY_TARGET[a.target_miops]),('num_sched_insts','8'),('io_unit_shift','9')]:
        actual=(P('/proc/swarmio')/k).read_text().strip()
        require(actual==v,f'Expected {k}: {v}; got {actual}')
        cfg['active_'+k]=actual
    require(int((PARAMS/'memmap_size').read_text())>= (4<<30)+N*512+4096,'namespace too small')
    return cfg

COMPACT_THREADS = {
    'baseline': (1024, 4096, 8192, 18432, 32768),
    'async': (1024, 2048, 4096, 6144, 27136),
}
COMPACT_PROFILE_THREADS = 32768
PAIRED_THREADS = (1024, 2048, 4096, 6144, 8192, 18432, 27136, 32768)

def grid(a):
    if a.paired:
        return [(kind, threads) for threads in PAIRED_THREADS for kind in ("baseline", "async")]
    if a.compact:
        return [(kind, threads) for kind, counts in COMPACT_THREADS.items() for threads in counts]
    if a.smoke: return [('baseline',8192),('async',4096)]
    def series(end,step):
        return sorted(set(range(step,end+1,step))|{64,512,1024,2048,4096,8192,16384,32768,end})
    return [('baseline',t) for t in series(a.base_max,a.step)]+[('async',t) for t in
        sorted(set(series(a.async_max,a.step))|set(range(64,8193,64)))]

def command(opts,kind,t,folder):
    p=c.geometry(opts,'baseline' if kind in ('baseline','profile') else 'async',512,t,1 if kind in ('baseline','profile') else 8)
    if kind=='profile' or kind=='baseline':
        cmd=c.baseline_command(opts,p,folder/'profile' if kind=='profile' else None)
        if kind=='profile':
            # Bound GPU profiling memory on small grids. Each QP starts at ticket 0.
            cmd=[f'--io_profile_tickets={min(int(arg.split("=")[1]),131072)}' if arg.startswith('--io_profile_tickets=') else arg for arg in cmd]
        return cmd
    cmd=c.async_command(opts,p,False)
    if kind=='direct':cmd[cmd.index('--sq-mode')+1]='direct'
    return cmd

def health():
    if not shutil.which('ipmitool'):return 'unavailable'
    s=subprocess.run(['ipmitool','sdr','type','Processor'],capture_output=True,text=True)
    if s.returncode:return 'unavailable'
    require('Throttled' not in s.stdout,'BMC reports Throttled. Check power/thermal events before resuming.')
    return s.stdout

def run(a):
    opts=c.parse_args(['--device',str(a.device),'--bdf',VDEV.name,'--io-bytes','512','--baseline',str(B),
        '--baseline-profile',str(D),'--async-binary',str(A),'--out',str(a.out),'--round-ops-down',
        '--extra-batch','64','--extra-wait-us','512','--profile-stride',str(a.stride)])
    print(f'{a.dsa} DSA, target {a.target_miops} MIOPS, read_times={TIMING_BY_TARGET[a.target_miops]} ns')
    points=grid(a)
    if a.paired:
        print(f"{len(PAIRED_THREADS)} thread counts × 2 implementations × {a.repeats} repeats")
    elif a.compact:
        print(f'{len(points)} points × {a.repeats} repeats + {a.profiles} reference/profile pairs '
              f'at {COMPACT_PROFILE_THREADS} threads')
    else:
        print(len(points),'initial points x',a.repeats,'repeats + warmup/refinement/diagnostics')
    if not a.run:
        if a.paired or a.compact:
            for kind, threads in points:
                print(shlex.join(command(opts, kind, threads, a.out)))
        if a.compact:
            for kind in ('baseline', 'profile'):
                print(shlex.join(command(opts, kind, COMPACT_PROFILE_THREADS, a.out)))
        elif not a.paired:
            for kind in ('baseline','async','profile','direct'):print(shlex.join(command(opts,kind,32768,a.out)))
        return
    require(os.geteuid()==0,'Use sudo for --run')
    binaries = (B, A) if a.paired else (B, D, A)
    require(all(os.access(p,os.X_OK) for p in binaries),'Build first')
    cfg=config(a)
    manifest=dict(config=cfg,options=vars(a)|{'out':str(a.out),'device':str(a.device)},
         commits=json.loads((WORK/'versions.json').read_text()),sha256={p.parent.parent.name:hashlib.sha256(p.read_bytes()).hexdigest() for p in binaries},
         kernel=os.uname().release,boot=BOOT.read_text().strip(),
         runner=hashlib.sha256(P(__file__).read_bytes()).hexdigest())
    out=a.out
    out.mkdir(parents=True,exist_ok=True)
    meta=out/'manifest.json'
    if meta.exists():require(json.loads(meta.read_text())==manifest,'Changed configuration or binaries: use a new --out')
    else:meta.write_text(json.dumps(manifest,indent=2))
    rows=[]
    def trial(phase,kind,t,i):
        key=f'{phase}-{kind}-{t}-{i}'
        folder=out/key
        result=folder/'result.json'
        if result.exists():
            rows.append(json.loads(result.read_text()));return
        require(config(a)==cfg,'Settings changed')
        if folder.exists():folder.rename(out/(key+'.incomplete-'+str(datetime.datetime.now().timestamp())))
        folder.mkdir()
        path=folder/'log.txt'
        cmd=command(opts,kind,t,folder.resolve())
        (folder/'command.json').write_text(json.dumps(cmd))
        print(len(rows)+1,key,flush=True)
        ops=N//t*t
        r=dict(id=key,phase=phase,impl=kind,threads=t,repeat=i,ops=ops,started=datetime.datetime.now().astimezone().isoformat())
        code=benchmark.run_benchmark(cmd,path)
        log=path.read_text(errors='replace')
        if code==77 and kind in ('async','direct') and 'CAPACITY ' in log:
            r.update(status='capacity')
        else:
            require(code==0,f'Failed ({code}), inspect {path}')
            if kind in ('baseline','profile'):
                us,logical,extra=benchmark.benchmark_result(path,'author',256,512,ops)
                r.update(logical_iops=logical,physical_iops=(ops+extra)*1e6/us,kernel_us=us,extra_reads=extra)
                if kind=='profile':
                    c.baseline_profile(folder/'profile',{})
                    samples=[z for z in load(folder/'profile-requests.csv') if z['read_kind']=='main']
                    require(samples,'No main samples')
                    for sample in samples:split(sample)
            else:
                r.update(aio.rows_from_log(log,512,256,512,t,ops,N,64,512))
                require(r['lba_bytes']==512,'Unexpected LBA')
            r.update(status='ok')
            print('  %.4f logical MIOPS'%(r['logical_iops']/1e6),flush=True)
        require(config(a)==cfg,'Settings changed during trial')
        tmp=folder/'pending'
        tmp.write_text(json.dumps(r));tmp.rename(result)
        rows.append(r)
    def snapshot(tag):
        state=health()
        with (out/'health.txt').open('a') as f:print(datetime.datetime.now(),tag,state,file=f)
        save(out/'runs.csv',rows)
    def scan(items):
        for i in range(1,a.repeats+1):
            batch=sorted(items)
            random.Random(100+i).shuffle(batch)
            for j,(kind,t) in enumerate(batch):
                if j%32==0:snapshot(f'round {i} offset {j}')
                trial('scan',kind,t,i)
            snapshot('end round')
            save(out/'curve.csv',curve(rows))
    snapshot('start')
    if a.paired:
        for repeat in range(1, a.repeats + 1):
            threads = list(PAIRED_THREADS)
            random.Random(200 + repeat).shuffle(threads)
            for count in threads:
                # Keep same-thread runs adjacent and reverse order between repeats.
                order = ("baseline", "async") if (PAIRED_THREADS.index(count) + repeat) % 2 else ("async", "baseline")
                for kind in order:
                    trial("scan", kind, count, repeat)
            snapshot(f"paired round {repeat}")
            save(out/"curve.csv", curve(rows))
        points_by_key = {(p["impl"], p["threads"]): p for p in curve(rows)}
        comparison = []
        for count in PAIRED_THREADS:
            base = points_by_key.get(("baseline", count))
            async_point = points_by_key.get(("async", count))
            result = {"threads": count, "async_window": 8, "async_service_lanes": 512}
            for kind, point in (("baseline", base), ("async", async_point)):
                if point:
                    result.update({f"{kind}_{key}": point[key] for key in
                                   ("repeats", "median_miops", "min_miops", "max_miops")})
            if base and async_point:
                result["async_change_pct"] = 100 * (async_point["median_miops"] / base["median_miops"] - 1)
            comparison.append(result)
        save(out/"comparison.csv", comparison)
        print("Done:", out)
        return
    if a.compact:
        scan(points)
        for i in range(1, a.profiles + 1):
            trial('reference', 'baseline', COMPACT_PROFILE_THREADS, i)
            trial('profile', 'profile', COMPACT_PROFILE_THREADS, i)
            ref, profiled = rows[-2:]
            profiled['profile_overhead_pct'] = 100 * (1 - profiled['logical_iops'] / ref['logical_iops'])
        snapshot('finish')
        sampled = [r for r in rows if r['phase'] == 'profile']
        save(out/'controls.csv', [dict(phase='profile', impl='profile', threads=COMPACT_PROFILE_THREADS,
            n=len(sampled), median_miops=statistics.median(r['logical_iops'] for r in sampled)/1e6,
            median_overhead_pct=statistics.median(r['profile_overhead_pct'] for r in sampled))])
        report(out, rows)
        print('Done:', out)
        return
    for k in ['baseline','async']:trial('warmup',k,32768,0)
    scan(points)
    if not a.smoke and a.step>64:
        fine=set()
        for k,p in peaks(curve(rows)).items():
            limit=a.base_max if k=='baseline' else a.async_max
            for key in ('t95','t99','peak_threads','common_threads'):
                t=p[key]
                if t:fine.update((k,i) for i in range(max(64,t-a.step),min(limit,t+a.step)+1,64))
        scan(fine-set(points))
    pts=curve(rows)
    pk=peaks(pts)
    save(out/'curve.csv',pts)
    save(out/'peaks.csv',list(pk.values()))
    print(pk,flush=True)
    for k,p in pk.items():
        for key in ['t95','t99','peak_threads']:
            t=p[key]
            for i in range(1,2 if a.smoke else 6):
                trial('confirm-'+key,k,t,i)
    for t in sorted({pk['baseline']['peak_threads'],pk['baseline']['t95'],32768} if not a.smoke else {8192}):
        snapshot('profile')
        for i in range(1,a.profiles+1):
            trial('reference','baseline',t,i)
            trial('profile','profile',t,i)
            ref,r=rows[-2:]
            r['profile_overhead_pct']=100*(1-r['logical_iops']/ref['logical_iops'])
    for t in sorted({pk['async']['t95'],pk['async']['peak_threads'],32768} if not a.smoke else {4096}):
        for i in range(1,a.repeats+1):
            for k in (['direct','async'] if i%2 else ['async','direct']):trial('sq-control',k,t,i)
    for k in ('baseline','async'):trial('end-anchor',k,32768,0)
    snapshot('finish')
    report(out,rows)
    extras=[]
    for phase,k,t in sorted({(r['phase'],r['impl'],r['threads']) for r in rows if r['phase']!='scan'}):
        g=[r for r in rows if (r['phase'],r['impl'],r['threads'])==(phase,k,t) and r['status']=='ok']
        if g:extras.append(dict(phase=phase,impl=k,threads=t,n=len(g),median_miops=statistics.median(r['logical_iops'] for r in g)/1e6,
            median_overhead_pct=statistics.median(r['profile_overhead_pct'] for r in g) if phase=='profile' else ''))
    save(out/'controls.csv',extras)
    for item in pk.values():
        if item['edge']: print('WARNING: peak on grid boundary:',item['impl'])
    for k in ('baseline','async'):
        anchor=[r['logical_iops'] for r in rows if r['impl']==k and r['phase'] in ('warmup','end-anchor') and r['status']=='ok']
        if len(anchor)==2: print(k,'last vs first anchor %+.2f%%'%(100*(anchor[1]/anchor[0]-1)))
    print('Done:',out)

if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('--out',type=P,required=True)
    p.add_argument('--run',action='store_true')
    modes = p.add_mutually_exclusive_group()
    modes.add_argument('--smoke', action='store_true')
    modes.add_argument('--paired', action='store_true',
                       help='measure original BaM and async window=8 at eight shared thread counts')
    modes.add_argument('--compact', action='store_true',
                       help='five throughput points per implementation plus baseline stage profiling')
    p.add_argument('--dsa',type=int,choices=[1,2],default=1)
    p.add_argument('--target-miops', type=int, choices=TIMING_BY_TARGET, default=10,
                   help='validate the target of the loaded instance (default: 10)')
    p.add_argument('--step',type=int,choices=[64,128,256],default=256)
    p.add_argument('--base-max',type=int,default=65536)
    p.add_argument('--async-max',type=int,default=32768)
    p.add_argument('--repeats',type=int,default=3)
    p.add_argument('--profiles',type=int,default=3)
    p.add_argument('--stride',type=int,default=512)
    a=p.parse_args()
    a.device=P('/dev/libnvm0')
    a.out=a.out.resolve()
    if a.smoke:a.profiles=a.repeats=1
    if min(a.repeats,a.profiles,a.stride)<1 or any(n%64 or not 32768<=n<=262144 for n in (a.base_max,a.async_max)):
        p.error('check repeats, stride and thread limits (32768..262144, multiples of 64)')
    try:run(a)
    except (OSError,ValueError,RuntimeError) as e:sys.exit(str(e))
