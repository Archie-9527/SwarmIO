import json, tempfile, unittest, sys, os
from unittest.mock import patch
from pathlib import Path as P
import study as s
from analyze import split, load, peaks

row=dict(read_kind='main',cid_begin=100,cid_end=110,built=130,ticket_start_ns=140,ticket_end=152,
         slot_ready_ns=160,sqe_ready_ns=200,sq_prefix_ready_ns=210,sq_doorbell_ns=220,db_end=240,
         poll_begin=205,poll_end=400,cq_poll_ns=195,scan_rounds=5,cqe_checks=11,cqe_other_cids=6,
         cqe_phase_misses=4,cq_status=0,sq_tail_lock_attempts=3,sq_tail_lock_failures=2,sq_tail_lock_waits=5,
         sq_path=1,sqe_copy_ns=30,sq_slot_wait_ns=20,sq_publish_wait_ns=20,sq_predecessor_wait_ns=10,
         sq_publisher_wait_ns=10,cq_mmio_samples=0,cq_mmio_ns=0)

def fake(cmd,log):
    opts=dict(x.split('=',1) for x in cmd if x.startswith('--') and '=' in x)
    n=4194304
    if '--ctrl' in opts:
        t=int(opts['--threads'])
        n=n//t*t
        log.write_text(f"Actual QPs: 256 SQD: 512 CQD: 512\nCompare kernel: author\nElapsed Time: 1000000 Number of Ops: {n}\nOps/sec: {n}\nExtra READs: 5\n")
        if '--io_profile_prefix' in opts:
            for k,data in [('requests',row),('construct',dict(samples=1,total_ns=20)),('run',dict(sampled_reads=1)),('sq-lock',dict(path='acquired'))]:
                s.save(log.parent/f'profile-{k}.csv',[data])
    else:
        t=int(cmd[cmd.index('--threads')+1])
        n=n//t*t
        log.write_text(f"mode=throughput io_bytes=512 actual_qps=256 sq_depth=512 cq_depth=512 app_threads={t} pages=4194304 requests_per_worker={n//t} extra_batch=64 extra_wait_ns=512000 lba_bytes=512 gpu_pci=test\n"
             f"completed={n} hits=0 merged=0 busy=123 failed=0 main={n} extra=65536 extra_covered={n} max_extra_covered=64 cqe={n+65536} sq_published={n+65536} sq_reclaimed={n+65536} sq_doorbells=50000 max_cids_per_qp=256 active_qps=256 held_cids=0 live_requests=0 slot_references=0 protocol_error=0 device_errors=0 kernel_us=1000000 logical_iops={n} physical_iops={n+65536}\nPASS\n")
    return 0

class Test(unittest.TestCase):
    def test_overlap(self):
        io,sq,m=split(row)
        self.assertEqual((sum(io.values()),sum(sq.values()),m['overlap_ns']),(300,140,35))
        self.assertEqual(split(dict(row,poll_begin=250,cq_poll_ns=150))[0]['db_to_poll_gap'],10)
        with self.assertRaises(ValueError):split(dict(row,cqe_checks=3))
    def test_peak(self):
        points=[dict(impl=k,threads=i,median_miops=x) for k,v in [('baseline',[9.6,9,10,9.9,9.8]),('async',[8,9])] for i,x in enumerate(v,1)]
        p=peaks(points)
        self.assertEqual(p['baseline']['t95_stable'],3)
        self.assertIsNone(p['async']['common_threads'])
    def test_smoke_resume(self):
        with tempfile.TemporaryDirectory() as d:
            out=P(d)/'out'
            (P(d)/'versions.json').write_text('{}')
            a=s.argparse.Namespace(out=out,device=P('/dev/libnvm0'),run=True,smoke=True,compact=False,paired=False,dsa=2,target_miops=20,stride=512,repeats=1,profiles=1,step=256)
            f=P(sys.executable)
            with patch.multiple(s,B=f,A=f,D=f,WORK=P(d),BOOT=P(__file__),config=lambda a:{},health=lambda:'simulated'),patch.object(os,'geteuid',return_value=0),patch.object(s.benchmark,'run_benchmark',side_effect=fake) as launcher:
                s.run(a)
                total=launcher.call_count
                s.run(a)
                self.assertEqual(total,launcher.call_count)
                for scope in ('sq','io'):
                    self.assertAlmostEqual(sum(float(z['share_pct']) for z in load(out/'stages.csv') if z['scope']==scope and z['trial']=='pooled'),100)
    def test_compact_runs_ten_points_and_one_profile_pair(self):
        with tempfile.TemporaryDirectory() as d:
            out=P(d)/'out'
            (P(d)/'versions.json').write_text('{}')
            a=s.argparse.Namespace(out=out, device=P('/dev/libnvm0'), run=True,
                smoke=False, compact=True, paired=False, dsa=2, target_miops=20, stride=512,
                repeats=1, profiles=1, step=256)
            f=P(sys.executable)
            with patch.multiple(s, B=f, A=f, D=f, WORK=P(d), BOOT=P(__file__),
                                config=lambda a:{}, health=lambda:'simulated'), \
                 patch.object(os,'geteuid',return_value=0), \
                 patch.object(s.benchmark,'run_benchmark',side_effect=fake) as launcher:
                s.run(a)
                self.assertEqual(launcher.call_count, 12)
                self.assertEqual(len(load(out/'curve.csv')), 10)
                self.assertEqual(len(load(out/'controls.csv')), 1)
                self.assertEqual({int(r['threads']) for r in load(out/'stages.csv')}, {32768})

    def test_paired_mode(self):
        with tempfile.TemporaryDirectory() as d:
            out = P(d)/'out'
            (P(d)/'versions.json').write_text('{}')
            a = s.argparse.Namespace(out=out, device=P('/dev/libnvm0'), run=True,
                smoke=False, compact=False, paired=True, dsa=2, target_miops=20, stride=512,
                repeats=3, profiles=3, step=256)
            f = P(sys.executable)
            with patch.multiple(s, B=f, A=f, D=P(d)/'missing-profile', WORK=P(d), BOOT=P(__file__),
                                config=lambda a:{}, health=lambda:'simulated'), \
                 patch.object(os,'geteuid',return_value=0), \
                 patch.object(s.benchmark,'run_benchmark',side_effect=fake) as launcher:
                s.run(a)
                self.assertEqual(launcher.call_count, 48)
                self.assertEqual(len(load(out/'curve.csv')), 16)
                self.assertEqual([int(row['threads']) for row in load(out/'comparison.csv')],
                                 list(s.PAIRED_THREADS))
                for cmd, log in (call.args for call in launcher.call_args_list):
                    if log.parent.name.startswith("scan-async"):
                        self.assertEqual(cmd[cmd.index('--window')+1],'8')
                s.run(a)
                self.assertEqual(launcher.call_count, 48)

if __name__=='__main__':unittest.main()
