"""Offline analysis. Durations on a single request's GPU globaltimer timeline."""
import csv, math, statistics as st
from collections import defaultdict
from pathlib import Path

def save(path,rows):
    if not rows: return
    with path.open('w',newline='') as f:
        w=csv.DictWriter(f,list(dict.fromkeys(k for row in rows for k in row)))
        w.writeheader()
        w.writerows(rows)

def load(path):
    with path.open(newline='') as f: return list(csv.DictReader(f))

def quant(x,p):
    return sorted(x)[math.ceil(len(x)*p)-1]

def distribution(x):
    return dict(n=len(x),mean=st.mean(x),p50=quant(x,.50),p95=quant(x,.95),p99=quant(x,.99))

def curve(rows):
    groups=defaultdict(list)
    for r in rows:
        if r['phase']=='scan' and r['status']=='ok':
            groups[r['impl'],int(r['threads'])].append(r)
    points=[]
    for (name,t),g in sorted(groups.items()):
        rates=[float(r['logical_iops'])/1e6 for r in g]
        points.append(dict(impl=name,threads=t,service_lanes=512 if name=='async' else 0,
            ops=g[0]['ops'],repeats=len(g),median_miops=st.median(rates),
            min_miops=min(rates),max_miops=max(rates),cv_pct=100*st.pstdev(rates)/st.mean(rates),
            physical_miops=st.median(float(r['physical_iops']) for r in g)/1e6))
    return points

def peaks(points):
    result={}
    for name in ('baseline','async'):
        g=[p for p in points if p['impl']==name]
        best=max(g,key=lambda p:p['median_miops'])
        result[name]=dict(impl=name,peak_miops=best['median_miops'],peak_threads=best['threads'],
            max_tested=g[-1]['threads'],edge=best in (g[0],g[-1]))
    common=.95*result['baseline']['peak_miops']
    for name,r in result.items():
        g=[p for p in points if p['impl']==name]
        r['common_miops']=common
        for key,goal in [('t95',.95*r['peak_miops']),('t99',.99*r['peak_miops']),('common_threads',common)]:
            r[key]=next((p['threads'] for p in g if p['median_miops']>=goal),None)
            r[key+'_stable']=next((g[i]['threads'] for i in range(len(g)-2)
                if min(p['median_miops'] for p in g[i:i+3])>=goal),None)
    return result

def split(r):
    a={k:int(v) for k,v in r.items() if k!='read_kind'}
    if a['cq_status'] or a['cqe_checks']!=1+a['cqe_other_cids']+a['cqe_phase_misses']:
        raise ValueError('invalid CQ sample')
    if not 1<=a['scan_rounds']<=a['cqe_checks'] or a['scan_rounds']<=a['cqe_phase_misses']:
        raise ValueError('invalid scan count')
    stamps=[a[k] for k in 'cid_begin cid_end built ticket_start_ns ticket_end slot_ready_ns sqe_ready_ns sq_prefix_ready_ns sq_doorbell_ns db_end'.split()]
    if stamps!=sorted(stamps) or not stamps[0] or a['poll_end']<stamps[-1] or a['poll_end']-a['poll_begin']!=a['cq_poll_ns']:
        raise ValueError('inconsistent timestamps '+str(r))
    sq=dict(zip('get_cid construct_sqe before_ticket get_ticket wait_slot copy_and_mark wait_predecessors wait_publisher db_issue'.split(),
                [y-x for x,y in zip(stamps,stamps[1:])]))
    sq['copy_sqe']=a['sqe_copy_ns']
    sq['copy_and_mark']-=sq['copy_sqe']
    sq['setup_and_ready']=sq.pop('copy_and_mark')
    if min(sq.values())<0: raise ValueError('invalid SQ copy interval')
    # A peer can publish before or after the submitting lane enters cq_poll.
    begin=max(a['poll_begin'],a['db_end'])
    io=dict(submission=sum(sq.values()),db_to_poll_gap=begin-a['db_end'],poll_after_db=a['poll_end']-begin)
    metrics={k:a[k] for k in ('scan_rounds','cqe_checks','cqe_phase_misses','cqe_other_cids','cq_poll_ns',
        'sq_tail_lock_attempts','sq_tail_lock_failures','sq_tail_lock_waits')}
    metrics.update(restarts=a['scan_rounds']-1,io_ns=sum(io.values()),sq_ns=sum(sq.values()),
        overlap_ns=max(0,a['db_end']-a['poll_begin']),peer_no_lock=int(a['sq_path'] in (2,4)))
    return io,sq,metrics

def report(out,rows):
    by=defaultdict(list)
    for r in rows:
        if r['phase']=='profile':
            by[int(r['threads'])].append(r)
    stages=[]; metrics=[]; locks=[]
    for t,runs in sorted(by.items()):
        pool=defaultdict(list)
        for r in runs:
            folder=out/r['id']
            samples=load(folder/'profile-requests.csv')
            summary,=load(folder/'profile-run.csv')
            if len(samples)!=int(summary['sampled_reads']) or any(int(a['cq_status']) for a in samples):
                raise ValueError('profile integrity failure '+str(folder))
            data=defaultdict(list)
            for a in samples:
                if a['read_kind']!='main':continue
                for scope,values in zip(('io','sq','metric'),split(a)):
                    for k,v in values.items():data[scope,k].append(v)
            if not data: raise ValueError('no sampled main reads')
            for k,v in data.items():pool[k].extend(v)
            locks.extend(dict(threads=t,trial=r['id'],**z) for z in load(folder/'profile-sq-lock.csv'))
            emit(t,r['id'],data,stages,metrics)
        emit(t,'pooled',pool,stages,metrics)
    save(out/'stages.csv',stages)
    save(out/'cq_and_sq.csv',metrics)
    save(out/'lock_paths.csv',locks)

def emit(t,trial,data,stages,metrics):
    for (scope,k),v in data.items():
        row=dict(threads=t,trial=trial,scope=scope,metric=k,**distribution(v))
        if scope=='metric':
            metrics.append(row)
        else:
            denom=sum(data['metric',scope+'_ns'])
            stages.append(dict(**row,total_ns=sum(v),share_pct=100*sum(v)/denom,
                share_of_io_pct=100*sum(v)/sum(data['metric','io_ns'])))
if __name__=='__main__':
    import sys,json
    out=Path(sys.argv[1])
    rows=[json.loads(p.read_text()) for p in sorted(out.glob('*/result.json'))]
    save(out/'runs.csv',rows)
    points=curve(rows)
    save(out/'curve.csv',points)
    if len({p['impl'] for p in points})==2: save(out/'peaks.csv',list(peaks(points).values()))
    report(out,rows)
