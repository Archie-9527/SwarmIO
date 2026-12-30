#!/usr/bin/env python3
"""s6 6.8.0-149-generic. In the Stage 2/4 checkout, using the previous s6-149 config tools."""
import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
from types import SimpleNamespace

root = Path.cwd()
branch = 'v2-readftl-stage2-opt3'
base_commit = '1df5e3ca6c0244378a64d832a786fa78e684ab30'
if not (root/'scripts/read_ftl_ablation.py').is_file():
    sys.exit('请在 ~/SwarmIO 切换到 ' + branch)
commit = subprocess.check_output(['git','rev-parse','HEAD'], cwd=root, text=True).strip()
tools = Path(__file__).resolve().parent/'s6-149'
if not (tools/'s6_options.py').is_file():
    sys.exit('请完整解压或签出 s6-opt3/。')
sys.path[:0] = [str(tools), str(root/'scripts')]
from read_ftl_ablation import variants
import run as old
from run import bl, s6, opts, require

old.REVS[branch] = commit
bl.CONFIG[branch] = 'read-ftl.conf'
bl.OUT = root/'s6-build'/old.KERNEL
execution = ('event_parallel_channels', 'event_pool_backpressure', 'event_measure_runtime',
             'event_pool_entries', 'event_engine', 'event_channel_assignment',
             'event_workers', 'enable_single_page_fastpath', 'enable_event_batch',
             'event_batch_size', 'enable_pcie_batch', 'event_pcie_batch_size',
             'event_profile', 'completion_mode', 'bulk_reclaim',
             'lookup_ordered_append', 'local_accounting',
             'generation_fast_poll', 'pcie_cross_ready_batch')
profiles = dict(variants())
profiles['stage1'] = dict(profiles['legacy'], mapping_mode='arithmetic')


def settings(tree, name, pattern=False, tr=4000):
    # Use the exact exported config, including the s6 WQ and valid prefix fixes.
    values = opts.load_section(old.config(tree, branch, pattern))
    values.update(profiles[name], nand_read_ns=str(tr))
    require(0 < tr < 2**32, 'nand_read_ns 必须是正整数且小于 2^32')
    require(values['dsa_wq_sizes']=='2,30' and values['dma_batch_size']=='32' and
            values['valid_bytes']=='268435456' and values['num_dma_descs_per_worker']=='30',
            's6 单 DSA 参数不匹配')
    return values


def plan():
    with tempfile.TemporaryDirectory() as tmp:
        tree = bl.stage(branch, Path(tmp))
        for name in profiles:
            cfg = settings(tree, name)
            assert cfg['preload']=='existing'
            print(name, cfg['ftl_timing_engine'], cfg['channel_schedule_policy'],
                  'backfill='+cfg['enable_channel_backfill'], 'pipeline='+cfg['enable_nand_pipeline'],
                  'data='+cfg['enable_dram_cache'], 'l2p='+cfg['enable_l2p_cache'],
                  'engine='+cfg['event_engine'], 'workers='+cfg['event_workers'],
                  'fastpath='+cfg['enable_single_page_fastpath'],
                  'batch='+cfg['enable_event_batch'],
                  'pcie_batch='+cfg['enable_pcie_batch'],
                  'completion='+cfg['completion_mode'])



def test_snapshot():
    # The loader tests assert the committed sample delays. Keep local experiment
    # settings out of those fixtures, just as bl.build does for module sources.
    print(f'在临时目录测试 {commit[:7]} 的源码和配置，保留本地实验配置。', flush=True)
    with tempfile.TemporaryDirectory(prefix='s6-opt-tests-') as tmp:
        archive = subprocess.check_output(
            ['git', 'archive', '--format=tar', commit, 'tests', 'src', 'scripts',
             'configs', 's6_bam_readftl.py'], cwd=root)
        subprocess.run(['tar', '-xf', '-', '-C', tmp], input=archive, check=True)
        require((Path(tmp)/'tests/test_read_ftl.py').is_file(), '缺少 Read-FTL 测试文件')
        subprocess.run([sys.executable, '-B', '-m', 'unittest', 'discover', '-s', 'tests',
                        '-p', 'test_read_ftl.py', '-v'], cwd=tmp, check=True)


def build():
    require(os.geteuid()!=0, '请使用普通用户编译，不加 sudo')
    test_snapshot()
    try:
        bl.build(branch, old.idxd_headers())
    except subprocess.CalledProcessError:
        logs = list((bl.OUT/branch).glob('build-*/compile.log'))
        if logs:
            log = max(logs, key=lambda p:p.stat().st_mtime_ns)
            print(log, log.read_text(errors='replace')[-3500:], sep='\n')
        raise
    ko = old.artifact(branch)
    flags = old.output('modinfo', '-p', ko)
    for key in ('ftl_timing_engine', 'enable_channel_backfill', 'enable_l2p_cache', *execution):
        require(key+':' in flags, '模块缺少参数 '+key)
    print('编译完成', ko)


def load(args):
    require(not Path('/sys/module/swarmio').exists() and not Path('/sys/module/libnvm').exists(),
            '请先排空并卸载旧实例')
    ko = old.artifact(branch)
    values = settings(ko.parent, args.profile, args.pattern_256m, args.nand_read_ns)
    require(256 <= args.pool_entries <= 65536, '事件池允许 256 至 65536 个片段')
    profile_values = dict(profiles[args.profile])
    values.update(event_parallel_channels=str(int(not args.serial_channels)),
                  event_pool_backpressure=str(int(not args.no_backpressure)),
                  event_measure_runtime=str(int(args.measure_runtime)),
                  event_pool_entries=str(args.pool_entries))
    if values['ftl_timing_engine'] != 'event_driven':
        require(not (args.serial_channels or args.no_backpressure or args.measure_runtime
                     or args.profile_events or args.pool_entries != 4096),
                '这些参数仅用于事件引擎')
    if args.profile_events:
        values['event_profile'] = '1'
        profile_values['event_profile'] = '1'
    old.check_memory(Path('/proc/cmdline').read_text(), Path('/proc/iomem').read_text(), values)
    if args.pattern_256m:
        print('即将覆盖测试数据区前 256 MiB', flush=True)
    with tempfile.TemporaryDirectory() as tmp:
        cfg = Path(tmp)/'effective.conf'
        cfg.write_text(opts.render(values))
        bl.load(SimpleNamespace(branch=branch, config=cfg, paper=False))
    subprocess.run(['udevadm', 'settle', '--timeout=10'], check=True)
    bl.Runner(args, ko.parent).verify_module(ko)
    s6.require_dma(s6.runtime())
    snap = s6.PROC.read_text()
    actual = s6.fields(snap)
    for key in ('model_type','mapping_mode','nand_read_ns','valid_bytes','ftl_timing_engine'):
        require(actual.get(key)==values[key], f'{key} 回读不匹配，请检查 /proc/swarmio/read_ftl')
    if values['ftl_timing_engine']=='event_driven':
        for key in execution:
            require(actual.get(key) == values[key], f'{key} 回读不匹配')
        for key, val in profile_values.items():
            require(actual.get(key)==val, f'{key} 回读不匹配')
    saved = dict(instance=old.load_identity(), load=values, profile=args.profile)
    path = ko.parent.parent/'active-load.json'
    with tempfile.NamedTemporaryFile('w', dir=path.parent, delete=False) as f:
        json.dump(saved, f, indent=2)
    Path(f.name).replace(path)
    print(snap)


def bench(args):
    ko = old.artifact(branch)
    runner = bl.Runner(args, ko.parent)
    runner.verify_module(ko)
    old.check_bam()
    old.check_controller(s6.BENCH, 1)
    runner.verify_module(s6.KO, 'libnvm')
    require((s6.PARAM/'prepare_unload').read_text().strip()=='0', '设备正在排空')
    saved = old.active_load(ko)
    require(saved and saved.get('profile') in profiles, '本轮请用 s6-opt3/go.py load 加载')
    gpu = old.output(sys.executable, '-c', s6.CUDA_BDF_QUERY, '0')
    threads, reqs = args.threads, args.reqs
    require(4096 <= threads <= 262144 and threads % 4096 == 0 and 0 < reqs and threads*reqs < 2**32,
            '线程数需为 4096 的倍数且不超过 262144，请求数需为正且总数小于 2^32')
    require(s6.bar1_bytes(gpu)[1] >= s6.mapped_bytes(128*s6.MIB,128,1024)+s6.BAR1_RESERVE,
            'GPU 0 BAR1 空间不足')
    before = s6.PROC.read_text()
    valid = int(s6.fields(before.splitlines()[0])['valid_bytes'])
    require(valid >= 128*s6.MIB+4096, '有效前缀不足')
    cmd = ['env','BAM_SWARMIO_FAULT_EXIT=1','SWARMIO_COMPARE_KERNEL=author',str(s6.BENCH),
           '--ctrl=/dev/libnvm0','--gpu=0','--n_ctrls=1','--blk_size=64',
           f'--threads={threads}',f'--reqs={reqs}','--pages=262144','--num_blks=262144',
           '--page_size=512','--num_queues=128','--queue_depth=1024','--random=true','--access_type=0']
    target = opts.destination(opts.result_root(args.out,branch),None,saved['profile']+'-512B')
    with opts.result_files(target) as out:
        (out/'load.conf').write_text(opts.render(saved['load']))
        (out/'command.txt').write_text(shlex.join(cmd)+'\n')
        (out/'before.txt').write_text(before)
        log = out/'bam.log'
        print(f'开始 512 B 随机读，共 {threads*reqs:,} 次主读，BaM 退出后打印结果。', flush=True)
        rc = bl.run_benchmark(cmd,log)
        after = s6.PROC.read_text()
        (out/'after.txt').write_text(after)
        runner.check_kernel(out/'kernel.log')
        print(log.read_text(errors='replace')[-750:])
        require(not rc, f'BaM 退出码 {rc}，查看 {target}/bam.log')
        us,rate,extra = bl.benchmark_result(log,'author',128,1024,threads*reqs)
        stats,mode = s6.counters(before,after,threads*reqs,512,extra)
        if 'submitted' in stats:
            require(stats['submitted']==stats['completed']==stats['host_reads'] and
                    s6.fields(after)['pending']==s6.fields(after)['active']=='0','事件队列未排空或计数不一致')
        if 'issue_checks' in stats:
            n = stats['completed']
            stats['checks_per_io'] = round(sum(stats[k] for k in
                ('issue_checks', 'ready_checks', 'gap_checks')) / n, 3)
            stats['late_percent'] = round(100 * stats['late_admissions'] / n, 3)
            if stats['advance_ns']:
                stats['advance_ns_per_io'] = round(stats['advance_ns'] / n, 2)
            stats['snapshot_peaks'] = {k:int(s6.fields(after)[k]) for k in
                ('peak_pending','peak_active','max_admission_delay_ns','max_advance_ns')}
        result = dict(profile=saved['profile'],commit=commit,threads=threads,reqs=reqs,
                      gpu=gpu,logical_miops=rate/1e6,elapsed_us=us,extra=extra,mode=mode,
                      stats=stats,swarmio_sha256=bl.modules.digest(ko),bam_sha256=bl.modules.digest(s6.BENCH))
        (out/'summary.json').write_text(json.dumps(result,indent=2)+'\n')
        print(saved['profile'], f'{rate/1e6:.3f} MIOPS', {k:stats[k] for k in
              ('backfills','pipeline_reads','data_hits','map_hits','retries','pressure_stops',
               'assisted_runs','checks_per_io','late_percent','advance_ns_per_io') if k in stats})
    print('结果',target)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    sub = cli.add_subparsers(dest='action',required=True)
    for action in ('plan','test','build','load','bind','smoke','bench'):
        p = sub.add_parser(action)
        if action=='load':
            p.add_argument('profile',choices=profiles)
            p.add_argument('--pattern-256m',action='store_true',help='覆盖测试数据区前 256 MiB，默认保留已有数据')
            p.add_argument('--serial-channels', action='store_true', help='关闭其他 Worker 协助仲裁')
            p.add_argument('--no-backpressure', action='store_true', help='事件池满时逐条重试')
            p.add_argument('--measure-runtime', action='store_true', help='测量推进时钟的实际开销')
            p.add_argument('--profile-events', action='store_true',
                           help='打开 event_profile 细粒度阶段计时（会明显影响吞吐）')
            p.add_argument('--pool-entries', type=int, default=4096)
            p.add_argument('--nand-read-ns',type=int,default=4000)
        if action in ('bench','smoke'):
            p.add_argument('--out')
        if action=='bench':
            p.add_argument('--threads',type=int,default=65536)
            p.add_argument('--reqs',type=int,default=256)
    args = cli.parse_args()
    args.branch, args.name = branch, None
    require(old.output('git','branch','--show-current')==branch, '请切换到 '+branch)
    require(subprocess.run(['git','merge-base','--is-ancestor',base_commit,'HEAD'],
                           cwd=root).returncode==0, '分支必须包含基准提交 e878e23')
    if args.action=='plan':
        return plan()
    if args.action=='test':
        return test_snapshot()
    require(os.uname().release==old.KERNEL, '需要内核 '+old.KERNEL)
    if args.action=='build':
        return build()
    require(os.geteuid()==0, '请用 sudo 运行此动作')
    if args.action=='load':
        return load(args)
    if args.action=='bench':
        return bench(args)
    return old.test(args)


if __name__=='__main__':
    try:
        main()
    except (OSError, ValueError, RuntimeError, KeyError, subprocess.CalledProcessError) as err:
        sys.exit(f'停止执行，{err}')
