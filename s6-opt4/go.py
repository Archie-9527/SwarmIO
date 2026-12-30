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
branch = 'v2-readftl-stage2-opt4'
base_commit = 'ad8f5a8ca2f1d72b3eda8fe0d3515fe2d12b8582'
if not (root/'scripts/read_ftl_ablation.py').is_file():
    sys.exit('请在 ~/SwarmIO 切换到 ' + branch)
commit = subprocess.check_output(['git','rev-parse','HEAD'], cwd=root, text=True).strip()
tools = Path(__file__).resolve().parent/'s6-149'
if not (tools/'s6_options.py').is_file():
    sys.exit('请完整解压或签出 s6-opt4/。')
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
             'generation_fast_poll', 'pcie_cross_ready_batch',
             'enable_owner_lookup_flush', 'enable_direct_channel_dispatch',
             'enable_dedicated_nand_workers', 'nand_workers',
             'enable_dedicated_coordinator', 'direct_batch_size', 'direct_retry_filter',
             'coordinator_max_wait_ns', 'coordinator_batch_limit', 'event_active_poll')
profiles = dict(variants())
profiles['stage1'] = dict(profiles['legacy'], mapping_mode='arithmetic')
PLAN_PROFILES = (
    'local4_opt3_all', 'local4_opt4_owner_flush', 'local4_opt4_direct',
    'local4_opt4_c', 'local4_opt4_n4', 'local4_opt4_n4_c',
    'local4_opt4_n8_c', 'local4_opt4_n8_incoming',
)


def parse_cpus(text):
    cpus = set()
    if not text:
        return cpus
    for part in text.split(','):
        lo, _, hi = part.partition('-')
        require(lo.isdigit() and (not hi or hi.isdigit()), f'无效 CPU 列表 {text!r}')
        first, last = int(lo), int(hi or lo)
        require(first <= last and last < 8192, f'无效 CPU 列表 {text!r}')
        cpus.update(range(first, last + 1))
    return cpus


def online_cpus():
    text = Path('/sys/devices/system/cpu/online').read_text().strip()
    return parse_cpus(text)


TOPOLOGY_ARGS = (
    ('dispatcher_cpus', 'dispatcher-cpus', str),
    ('dma_worker_cpus', 'dma-worker-cpus', str),
    ('nand_worker_cpus', 'nand-worker-cpus', str),
    ('coordinator_cpu', 'coordinator-cpu', int),
    ('num_service_units', 'num-service-units', int),
    ('num_workers_per_service_unit', 'workers-per-su', int),
    ('dsa_num_devs', 'dsa-num-devs', int),
    ('dsa_num_grps_per_dev', 'dsa-num-grps-per-dev', int),
    ('dsa_num_wqs_per_grp', 'dsa-num-wqs-per-grp', int),
    ('dsa_num_engs_per_grp', 'dsa-num-engs-per-grp', int),
    ('dsa_wq_sizes', 'dsa-wq-sizes', str),
    ('dsa_wq_priorities', 'dsa-wq-priorities', str),
    ('num_dma_descs_per_worker', 'num-dma-descs-per-worker', int),
    ('dma_batch_size', 'dma-batch-size', int),
    ('nand_workers', 'nand-workers', int),
    ('event_workers', 'event-workers', int),
)


def add_topology_args(parser):
    for key, flag, kind in TOPOLOGY_ARGS:
        parser.add_argument('--' + flag, dest=key, type=kind,
                            help='Opt4 拓扑/绑核覆盖；省略时使用配置值')


def apply_topology(values, args, for_plan=False):
    for key, flag, kind in TOPOLOGY_ARGS:
        value = getattr(args, key, None)
        if value is not None:
            values[key] = str(value)
    for key, default in (('dispatcher_cpus', ''), ('dma_worker_cpus', ''),
                         ('nand_worker_cpus', ''), ('coordinator_cpu', '-1')):
        values.setdefault(key, default)
    values.setdefault('nand_workers', '0')
    values.setdefault('enable_dedicated_nand_workers', '0')
    values.setdefault('enable_dedicated_coordinator', '0')
    values.setdefault('enable_owner_lookup_flush', '0')
    values.setdefault('enable_direct_channel_dispatch', '0')
    if for_plan:
        early = {k: values.get(k, '0') for k in (
            'enable_dedicated_nand_workers', 'enable_dedicated_coordinator')}
        if early['enable_dedicated_nand_workers'] != '1':
            values['nand_workers'] = '0'
            values['nand_worker_cpus'] = ''
        if early['enable_dedicated_coordinator'] != '1':
            values['coordinator_cpu'] = '-1'

    direct = values['enable_direct_channel_dispatch'] == '1'
    dedicated = (values['enable_dedicated_nand_workers'] == '1' or
                 values['enable_dedicated_coordinator'] == '1')
    values.update(direct_retry_filter=str(args.direct_retry_filter if direct and args.direct_batch_size > 1 else 0),
                  direct_batch_size=str(args.direct_batch_size if direct else 1),
                  coordinator_batch_limit=str(args.coordinator_batch_limit),
                  coordinator_max_wait_ns=str(args.coordinator_max_wait_ns),
                  event_active_poll=str(args.event_active_poll if dedicated else 0))
    online = online_cpus()
    old_cpus = parse_cpus(values['cpus'])
    require(old_cpus and old_cpus <= online, '旧 cpus 列表必须全部在线且非空')
    n_su = int(values['num_service_units'])
    w_count = n_su * int(values['num_workers_per_service_unit'])
    d_cpus = parse_cpus(values['dispatcher_cpus'])
    w_cpus = parse_cpus(values['dma_worker_cpus'])
    n_cpus = parse_cpus(values['nand_worker_cpus'])
    require(bool(d_cpus) == bool(w_cpus),
            'dispatcher_cpus 与 dma_worker_cpus 必须同时提供')
    if d_cpus:
        require(d_cpus <= online and w_cpus <= online, 'D/W 列表含离线 CPU')
        require(len(d_cpus) == n_su, f'dispatcher_cpus 需要 {n_su} 个核')
        require(len(w_cpus) == w_count, f'dma_worker_cpus 需要 {w_count} 个核')
        require(not (d_cpus & w_cpus), 'Dispatcher 与 DMA Worker CPU 重叠')
        effective_dw = d_cpus | w_cpus
    else:
        require(len(old_cpus) >= n_su + w_count,
                f'旧 cpus 只有 {len(old_cpus)} 核，需要 {n_su + w_count} 个')
        effective_dw = old_cpus

    flags = {k: values.get(k, '0') for k in (
        'enable_dedicated_nand_workers', 'enable_dedicated_coordinator',
        'enable_direct_channel_dispatch', 'enable_owner_lookup_flush',
        'enable_event_batch', 'event_engine', 'ftl_timing_engine')}
    nand = int(values['nand_workers'])
    if (for_plan and flags['enable_dedicated_nand_workers'] == '1' and
            len(n_cpus) > nand):
        # A plan for an 8-owner topology also covers 4-owner profiles: take
        # the first N physical CPUs for each profile's required owner count.
        n_cpus = set(sorted(n_cpus)[:nand])
        values['nand_worker_cpus'] = ','.join(str(c) for c in sorted(n_cpus))
    if flags['enable_dedicated_nand_workers'] == '1':
        require(flags['event_engine'] == 'channel_local' and
                flags['ftl_timing_engine'] == 'event_driven',
                '独立 NAND owner 需要 channel_local + event_driven')
        require(1 <= nand <= min(64, int(values['num_channels'])),
                'nand_workers 必须在 1..min(64,num_channels)')
        require(len(n_cpus) == nand and n_cpus <= online,
                f'nand_worker_cpus 需要 {nand} 个在线 CPU')
        require(int(values['event_workers']) in (0, nand),
                '独立 NAND owner 时 event_workers 必须为 0 或等于 nand_workers')
    else:
        require(nand == 0 and not n_cpus,
                '未启用独立 NAND owner 时 nand_workers=0 且 CPU 列表为空')
    coord = int(values['coordinator_cpu'])
    if flags['enable_dedicated_coordinator'] == '1':
        require(flags['event_engine'] == 'channel_local' and
                flags['ftl_timing_engine'] == 'event_driven',
                '独立协调线程需要 channel_local + event_driven')
        require(coord >= 0 and coord in online, '独立协调线程需要在线 coordinator_cpu')
        require(coord not in effective_dw and coord not in n_cpus,
                'coordinator_cpu 与 D/W/N 角色冲突')
    else:
        require(coord == -1, '关闭独立协调线程时 coordinator_cpu 必须为 -1')
    require(not (n_cpus & effective_dw), 'NAND owner 与 D/W CPU 冲突')
    if flags['enable_direct_channel_dispatch'] == '1':
        require(flags['event_engine'] == 'channel_local' and
                flags['enable_event_batch'] == '1' and
                flags['enable_owner_lookup_flush'] == '1',
                '直投需要 channel_local + event_batch + owner_lookup_flush')
    if flags['enable_owner_lookup_flush'] == '1':
        require(flags['event_engine'] == 'channel_local' and
                flags['enable_event_batch'] == '1',
                'owner_lookup_flush 需要 channel_local + event_batch')
    return values


def settings(tree, name, args=None, pattern=False, tr=4000, for_plan=False):
    # Use the exact exported config, including the s6 WQ and valid prefix fixes.
    values = opts.load_section(old.config(tree, branch, pattern))
    values.update(profiles[name], nand_read_ns=str(tr))
    if args is not None:
        apply_topology(values, args, for_plan=for_plan)
    require(0 < tr < 2**32, 'nand_read_ns 必须是正整数且小于 2**32')
    require(values.get('valid_bytes') == '268435456',
            's6 固定 valid_bytes=268435456，禁止默认覆盖数据区')
    limits = []
    for dev in range(int(values['dsa_num_devs'])):
        cap = Path(f'/sys/bus/dsa/devices/dsa{dev}/max_work_queues_size')
        if cap.is_file():
            limits.append(int(cap.read_text()))
    require(not limits or len(limits) == int(values['dsa_num_devs']),
            '请求的 DSA 设备数量超过当前可用设备，不能伪造拓扑')
    opts.validate(values, min(limits) if limits else 128)
    return values


def plan(args):
    want = (set(args.profile) if args.profile else
            (set(profiles) if args.all else set(PLAN_PROFILES)))
    shown = failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        tree = bl.stage(branch, Path(tmp))
        for name in profiles:
            try:
                cfg = settings(tree, name, args, for_plan=True)
            except (ValueError, RuntimeError) as err:
                failed += 1
                if name in want or args.verbose:
                    print(f'{name} NEEDS_TOPOLOGY: {err}', flush=True)
                continue
            if name not in want:
                continue
            shown += 1
            n_su = int(cfg['num_service_units'])
            w_count = n_su * int(cfg['num_workers_per_service_unit'])
            nand = int(cfg['nand_workers'])
            coordinator = int(cfg['enable_dedicated_coordinator'])
            print(f"{name:28s} roles=D{n_su}+W{w_count}+N{nand}+C{coordinator} "
                  f"cpus={cfg['dispatcher_cpus'] or 'legacy'}/"
                  f"{cfg['dma_worker_cpus'] or 'legacy'}/"
                  f"{cfg['nand_worker_cpus'] or '-'}/{cfg['coordinator_cpu']} "
                  f"owner_flush={cfg['enable_owner_lookup_flush']} "
                  f"direct={cfg['enable_direct_channel_dispatch']} "
                  f"workers_req={cfg['event_workers']} batch={cfg['direct_batch_size']} "
                  f"limit={cfg['coordinator_batch_limit']} wait_ns={cfg['coordinator_max_wait_ns']} "
                  f"active_poll={cfg['event_active_poll']} retry_filter={cfg['direct_retry_filter']}")
            if not args.verbose:
                continue
            total_wq = int(cfg['dsa_num_grps_per_dev']) * sum(
                int(x) for x in cfg['dsa_wq_sizes'].split(','))
            channels = int(cfg['num_channels'])
            print(f"  DSA devs={cfg['dsa_num_devs']} groups/dev={cfg['dsa_num_grps_per_dev']} "
                  f"wq/group={cfg['dsa_num_wqs_per_grp']} wq_sizes={cfg['dsa_wq_sizes']} "
                  f"per-device-depth={total_wq}/128 wq_priorities={cfg['dsa_wq_priorities']} "
                  f"worker_descs={cfg['num_dma_descs_per_worker']} batch={cfg['dma_batch_size']} "
                  f"pool={cfg['event_pool_entries']} valid={cfg['valid_bytes']} "
                  f"preserve_data={cfg['preload']} "
                  f"direct_queues={n_su * channels}x64 "
                  f"readback=event_workers_requested/effective,channel_owners,"
                  f"enable_owner_lookup_flush,enable_direct_channel_dispatch,"
                  f"enable_dedicated_nand_workers,nand_workers,"
                  f"enable_dedicated_coordinator,role_cpu_map,event_owner_cpus")
    print(f'plan: validated {len(profiles)} profiles, shown {shown}, '
          f'needs_topology {failed}; --all shows all, --profile NAME selects, '
          f'--verbose adds DSA/WQ details')


def test_snapshot():
    # The loader tests assert the committed sample delays. Keep local experiment
    # settings out of those fixtures, just as bl.build does for module sources.
    print(f'在临时目录测试 {commit[:7]} 的源码和配置，保留本地实验配置。', flush=True)
    with tempfile.TemporaryDirectory(prefix='s6-opt-tests-') as tmp:
        archive = subprocess.check_output(
            ['git', 'archive', '--format=tar', commit, 'tests', 'src', 'scripts', 'nvmev', 'dsa', 'script/baseline',
             'configs', 's6-opt4', 's6_bam_readftl.py'], cwd=root)
        subprocess.run(['tar', '-xf', '-', '-C', tmp], input=archive, check=True)
        require((Path(tmp)/'tests/test_read_ftl.py').is_file(), '缺少 Read-FTL 测试文件')
        for suite in ('test_read_ftl.py', 'test_stability.py'):
            subprocess.run([sys.executable, '-B', '-m', 'unittest', 'discover', '-s', 'tests',
                            '-p', suite, '-v'], cwd=tmp, check=True)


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
    for key in ('ftl_timing_engine', 'enable_channel_backfill', 'enable_l2p_cache',
                'dispatcher_cpus', 'dma_worker_cpus', 'nand_worker_cpus',
                'coordinator_cpu', *execution):
        require(key+':' in flags, '模块缺少参数 '+key)
    print('编译完成', ko)


def load(args):
    require(not Path('/sys/module/swarmio').exists() and not Path('/sys/module/libnvm').exists(),
            '请先排空并卸载旧实例')
    ko = old.artifact(branch)
    values = settings(ko.parent, args.profile, args,
                      args.pattern_256m, args.nand_read_ns)
    require(256 <= args.pool_entries <= 65536, '事件池允许 256 至 65536 个片段')
    profile_values = {k: values[k] for k in profiles[args.profile]
                      if k in values and k != 'event_workers'}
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
            expected = values[key]
            if key == 'event_workers':
                if values['enable_dedicated_nand_workers'] == '1':
                    expected = values['nand_workers']
                elif expected == '0':
                    expected = str(int(values['num_service_units']) *
                                   int(values['num_workers_per_service_unit']))
            require(actual.get(key) == expected, f'{key} 回读不匹配')
        for key, val in profile_values.items():
            require(actual.get(key)==val, f'{key} 回读不匹配')
        require(actual.get('event_workers_requested') == values['event_workers'],
                'event_workers_requested 回读不匹配')
        for key in ('dispatcher_cpus', 'dma_worker_cpus', 'nand_worker_cpus',
                    'coordinator_cpu'):
            path = s6.PARAM / key
            require(path.is_file(), f'缺少模块参数 {key}')
            require(path.read_text().strip() == values[key],
                    f'{key} 模块参数回读不匹配')
        require('role_cpu_map=' in snap and 'event_owner_cpus=' in snap,
                '缺少角色 CPU 回读')
        require('direct_queues=' in snap or values['enable_direct_channel_dispatch'] == '0',
                '缺少直投队列容量回读')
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
    require(saved and saved.get('profile') in profiles, '本轮请用 s6-opt4/go.py load 加载')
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
            if stats.get('direct_commits'):
                stats['reads_per_commit'] = round(stats['direct_requests'] / stats['direct_commits'], 2)
            if stats.get('direct_batch_attempts'):
                stats['empty_batch_pct'] = round(100 * stats['direct_empty_batches'] /
                                                 stats['direct_batch_attempts'], 2)
                if stats['direct_batch_accepted']:
                    stats['prepared_per_accepted'] = round(stats['direct_batch_prepared'] /
                                                          stats['direct_batch_accepted'], 3)
            if stats.get('local_windows'):
                stats['reads_per_window'] = round(n / stats['local_windows'], 2)
            if 'admission_delay_ns' in stats:
                stats['admission_us_per_read'] = round(stats['admission_delay_ns'] / n / 1000, 2)
            stats['late_percent'] = round(100 * stats['late_admissions'] / n, 3)
            if stats['advance_ns']:
                stats['advance_ns_per_io'] = round(stats['advance_ns'] / n, 2)
                if stats.get('window_owners_ns'):
                    for key in ('window_open', 'window_owners', 'window_merge_publish', 'window_close'):
                        stats[key + '_pct'] = round(100 * stats[key + '_ns'] / stats['advance_ns'], 2)
            stats['snapshot_peaks'] = {k:int(s6.fields(after)[k]) for k in
                ('peak_pending','peak_active','max_admission_delay_ns','max_advance_ns')}
        result = dict(profile=saved['profile'],commit=commit,threads=threads,reqs=reqs,
                      gpu=gpu,logical_miops=rate/1e6,elapsed_us=us,extra=extra,mode=mode,
                      stats=stats,swarmio_sha256=bl.modules.digest(ko),bam_sha256=bl.modules.digest(s6.BENCH))
        (out/'summary.json').write_text(json.dumps(result,indent=2)+'\n')
        print(saved['profile'], f'{rate/1e6:.3f} MIOPS', {k:stats[k] for k in
              ('backfills','pipeline_reads','data_hits','map_hits','retries','pressure_stops',
               'assisted_runs','checks_per_io','late_percent','advance_ns_per_io',
               'window_open_pct','window_owners_pct','window_merge_publish_pct','window_close_pct',
               'local_windows','coordinator_polls',
               'coordinator_batch_waits','coordinator_batch_items','window_io_completed',
               'coordinator_pressure_opens','coordinator_timeout_opens','coordinator_hold_ns',
               'direct_retry_skips','direct_batch_attempts','direct_empty_batches',
               'empty_batch_pct','prepared_per_accepted','admission_us_per_read',
               'reads_per_commit','reads_per_window','direct_lock_wait_ns','direct_hold_ns',
               'window_io_max','direct_commits','direct_entries',
               'direct_queue_full','direct_pending_fragments',
               'direct_peak_queue','local_worker_polls') if k in stats})
    print('结果',target)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    sub = cli.add_subparsers(dest='action',required=True)
    for action in ('plan','test','build','load','bind','smoke','bench'):
        p = sub.add_parser(action)
        if action in ('plan', 'load'):
            add_topology_args(p)
            p.add_argument('--direct-retry-filter', type=int, choices=(0, 1), default=1,
                           help='直投队列满时，在复制整批前检查队首目标通道，0 关闭')
            p.add_argument('--direct-batch-size', type=int, default=32, help='512 B 直投每批 1..32')
            p.add_argument('--coordinator-batch-limit', type=int, default=768)
            p.add_argument('--coordinator-max-wait-ns', type=int, default=100000)
            p.add_argument('--event-active-poll', type=int, choices=(0, 1), default=1)
        if action=='plan':
            group = p.add_mutually_exclusive_group()
            group.add_argument('--all', action='store_true',
                               help='显示全部 profile（默认只显示 8 个 Opt4 关键对照）')
            group.add_argument('--profile', action='append', choices=profiles,
                               help='只显示指定 profile，可重复')
            p.add_argument('--verbose', action='store_true',
                           help='附加 DSA/WQ 容量和回读键详情')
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
        if action=='smoke':
            p.add_argument('--threads',type=int,default=4096)
            p.add_argument('--reqs',type=int,default=16)
    args = cli.parse_args()
    args.branch, args.name = branch, None
    require(old.output('git','branch','--show-current')==branch, '请切换到 '+branch)
    require(subprocess.run(['git','merge-base','--is-ancestor',base_commit,'HEAD'],
                           cwd=root).returncode==0, '分支必须包含基准提交 '+base_commit)
    if args.action=='plan':
        return plan(args)
    if args.action=='test':
        return test_snapshot()
    require(os.uname().release==old.KERNEL, '需要内核 '+old.KERNEL)
    if args.action=='build':
        return build()
    require(os.geteuid()==0, '请用 sudo 运行此动作')
    if args.action=='load':
        return load(args)
    if args.action in ('bench', 'smoke'):
        require(Path('/sys/module/swarmio').exists(),
                'swarmio 尚未加载。请先用 s6-opt4/go.py load <profile> 和拓扑参数加载模块')
        return bench(args)
    if args.action == 'bind':
        require(Path('/sys/module/swarmio').exists(),
                'swarmio 尚未加载。plan 只做 dry-run；请先执行 load，再执行 bind')
    return old.test(args)


if __name__=='__main__':
    try:
        main()
    except (OSError, ValueError, RuntimeError, KeyError, subprocess.CalledProcessError) as err:
        sys.exit(f'停止执行，{err}')
