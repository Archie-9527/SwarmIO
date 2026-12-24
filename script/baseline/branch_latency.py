#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Isolated SwarmIO branch builds and a 512 B single-DSA latency sweep."""
import argparse
import csv
from datetime import datetime
import fcntl
import json
import os
from pathlib import Path
import random
import statistics
import subprocess
import sys
import tempfile

import baseline_modules as modules
import benchmark
from benchmark import benchmark_result, run_benchmark
from common import (ROOT, PARAMS, DATA_SIZE, BAR1_RESERVE, CUDA_BDF_QUERY,
                    bar1_bytes, mapped_bytes, check_controller)
from paper_baseline import Runner, parameters, write_json

OUT = ROOT / 'results/branch-latency'
BAM_REV = '2a08f650b28d29157633378a95fa05a8233db2a0'
BUILD = OUT / 'bam' / BAM_REV
PROC = Path('/proc/swarmio')
TIMES = PROC / 'read_times'
BASE = 'v2-baseline'
FTL = 'v2-readftl'
CONFIG = {BASE: 'baseline-single-dsa.conf', FTL: 'read-ftl.conf'}


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def output(*args):
    return subprocess.check_output(args, cwd=ROOT, text=True).strip()


def revision(branch):
    for ref in ('refs/heads/' + branch, 'refs/remotes/origin/' + branch):
        try:
            return output('git', 'rev-parse', '--verify', '--quiet', ref + '^{commit}')
        except subprocess.CalledProcessError:
            pass
    raise RuntimeError(f'缺少 {branch}，请先获取对应分支')


def stage(branch, folder):
    commit = revision(branch)
    tree = folder / 'source'
    tree.mkdir()
    config = 'configs/' + CONFIG[branch]
    archive = subprocess.check_output(
        ['git', 'archive', commit, 'Makefile', 'Kbuild', 'src', 'nvmev', 'dsa',
         'scripts/load.sh', config], cwd=ROOT)
    subprocess.run(['tar', '-xf', '-', '-C', tree], input=archive, check=True)
    # Only adapt module selection in the exported launcher. Keep kernel sources intact.
    launcher = tree / 'scripts/load.sh'
    modules.replace_once(launcher, 'modinfo swarmio', 'modinfo "$module_path"')
    modules.replace_once(launcher, 'sudo modprobe swarmio', 'sudo insmod "$module_path"')
    modules.replace_once(launcher, 'sudo modprobe -r swarmio', 'sudo rmmod swarmio')
    subprocess.run(['bash', '-n', launcher], check=True)
    write_json(folder / 'revision.json', dict(branch=branch, commit=commit))
    print(branch, commit, tree, flush=True)
    return tree


def build(branch, include):
    path = OUT / branch
    path.mkdir(parents=True, exist_ok=True)
    folder = Path(tempfile.mkdtemp(dir=path, prefix='build-'))
    tree = stage(branch, folder)
    ko = modules.compile_module(tree, include, False, folder / 'compile.log')
    require(output('modinfo', '-F', 'vermagic', ko).split()[0] == os.uname().release,
            f'内核版本不符 {ko}')
    link = path / (folder.name + '.new')
    link.symlink_to(folder.name)
    link.replace(path / 'current')
    print(path / 'current/source/swarmio.ko')


def stage_bam(source):
    # The user's active submodule may carry experimental GPU kernels.
    if not source.exists():
        source.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(['git', 'clone', '--local', '--no-checkout', ROOT / 'bam', source], check=True)
        subprocess.run(['git', '-C', source, 'checkout', '--detach', BAM_REV], check=True)
    require(output('git', '-C', source, 'rev-parse', 'HEAD') == BAM_REV and
            not output('git', '-C', source, 'status', '--porcelain'), '隔离 BaM 源码已变化')
    benchmark.author_source((source / 'benchmarks/block/main.cu').read_text())
    benchmark.fault_queue_source((source / 'include/nvm_parallel_queue.h').read_text())


def artifact(branch):
    folder = (OUT / branch / 'current').resolve(strict=True)
    ko = folder / 'source/swarmio.ko'
    meta = json.loads((folder / 'revision.json').read_text())
    require(meta['branch'] == branch and
            modules.digest(ko) == json.loads((folder / 'build.json').read_text())['module_sha256'],
            '模块与构建记录不符')
    print(meta, ko, flush=True)
    return ko


def load(args):
    require(not PARAMS.exists(), '请先停止 I/O，排空并卸载当前实例')
    ko = artifact(args.branch)
    cfg = args.config.resolve() if args.config else ko.parent / 'configs' / CONFIG[args.branch]
    require(cfg.is_file(), f'配置不存在 {cfg}')
    cmd = ['bash', ko.parent / 'scripts/load.sh', '-i', cfg]
    if args.paper:
        cmd += ['-T', '80', '--dma-batch-size', '32', '--dsa-wq-sizes', '2,30',
                '--num-dma-descs-per-worker', '30']
    subprocess.run(['modprobe', 'idxd'], check=True)
    subprocess.run(cmd, check=True)


def read_times():
    sched, delay = map(int, TIMES.read_text().split())
    return sched, delay


def set_times(pair):
    TIMES.write_text('%d %d\n' % pair)
    require(read_times() == pair, 'read_times 回读不符')


def sweep(args):
    ko = artifact(BASE)
    binary = args.binary.resolve()
    check_controller(binary, 1)
    require(not (PARAMS / 'model_type').exists() and
            (PARAMS / 'prepare_unload').read_text().strip() == '0', '需要运行中的原版 baseline')
    require(int((PROC / 'io_unit_shift').read_text()) == 9, '需要 512 B 调度单元')
    require(int((PROC / 'num_sched_insts').read_text()) == 8, '需要 8 个调度实例')
    original = read_times()
    sched = original[0]
    points = list(dict.fromkeys([50000, *args.ns]))
    require(0 < sched <= min(points) and max(points) <= 4294967295, '目标延迟超出可用范围')
    require(args.repeat > 0 and args.threads % (32 * args.qps) == 0 and
            32 * args.qps <= args.threads <= DATA_SIZE // 512 and
            args.ops > 0 and args.ops % args.threads == 0, '请检查线程、队列和操作数')
    folder = OUT / datetime.now().strftime('run-%Y%m%d-%H%M%S-%f')
    folder.mkdir()
    runner = Runner(args, folder)
    runner.verify_module(ko)
    gpu = output(sys.executable, '-c', CUDA_BDF_QUERY, str(args.gpu))
    cmd = ['env', 'BAM_SWARMIO_FAULT_EXIT=1', 'SWARMIO_COMPARE_KERNEL=author', str(binary),
           f'--threads={args.threads}', '--blk_size=64', f'--reqs={args.ops // args.threads}',
           f'--pages={DATA_SIZE // 512}', '--page_size=512', f'--num_blks={DATA_SIZE // 512}',
           f'--queue_depth={args.qd}', f'--num_queues={args.qps}', f'--gpu={args.gpu}',
           '--n_ctrls=1', '--random=true', '--access_type=0']
    write_json(folder / 'run.json', dict(module=str(ko), build_id=runner.build_id(ko),
               initial_parameters=parameters(), original_read_times=original, command=cmd,
               gpu=gpu, binary_sha256=modules.digest(binary), points_ns=points, repeat=args.repeat))
    print(folder, 'original read_times:', original, flush=True)
    rates = {ns: [] for ns in points}
    rng = random.Random(42)
    with (folder / 'trials.csv').open('w', newline='') as f:
        rows = csv.writer(f)
        rows.writerow(['repeat', 'target_ns', 'sched_ns', 'min_ns', 'elapsed_us',
                       'main_miops', 'extra_reads', 'nvme_miops'])
        try:
            for trial in range(args.repeat):
                if trial:
                    rng.shuffle(points)
                for ns in points:
                    check_controller(binary, 1)
                    runner.verify_module(ko)
                    require(bar1_bytes(gpu)[1] >= mapped_bytes(DATA_SIZE, args.qps, args.qd)
                            + BAR1_RESERVE, 'BAR1 空间不足')
                    pair = sched, ns - sched
                    set_times(pair)
                    log = folder / f'r{trial+1}-{ns}.log'
                    rc = run_benchmark(cmd, log)
                    runner.check_kernel(log.with_suffix('.kernel'))
                    require(rc == 0 and read_times() == pair, f'测试失败或参数改变 {log}')
                    us, rate, extra = benchmark_result(log, 'author', args.qps, args.qd, args.ops)
                    rates[ns].append(rate / 1e6)
                    rows.writerow([trial+1, ns, *pair, us, rate / 1e6, extra, (args.ops+extra)/us])
                    f.flush()
                    print(log.name, rate / 1e6, 'MIOPS', flush=True)
        finally:
            runner.verify_module(ko)
            set_times(original)
    ref = statistics.median(rates[50000])
    with (folder / 'summary.csv').open('w', newline='') as f:
        rows = csv.writer(f)
        rows.writerow(['target_ns', 'median_main_miops', 'min', 'max', 'change_pct_vs_50us'])
        for ns, samples in sorted(rates.items()):
            mid = statistics.median(samples)
            rows.writerow([ns, mid, min(samples), max(samples), 100 * (mid / ref - 1)])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='action', required=True)
    sub.add_parser('plan')
    sub.add_parser('build')
    sub.add_parser('bench-build')
    start = sub.add_parser('load')
    start.add_argument('branch', choices=CONFIG)
    start.add_argument('--config', type=Path)
    start.add_argument('--paper', action='store_true', help='80 MIOPS, batch 32, WQ 2,30')
    test = sub.add_parser('sweep')
    test.add_argument('--binary', type=Path, default=BUILD / 'bin/nvm-block-bench')
    test.add_argument('--gpu', type=int, default=0)
    test.add_argument('--threads', type=int, default=65536)
    test.add_argument('--qps', type=int, choices=[8,16,32,64,128,256], default=128)
    test.add_argument('--qd', type=int, choices=[256,512,1024], default=512)
    test.add_argument('--ops', type=int, default=67108864)
    test.add_argument('--repeat', type=int, default=3)
    test.add_argument('--ns', nargs='+', type=int, default=[100000,25000,10000,5000,2000,1000])
    args = parser.parse_args()
    if args.action == 'plan':
        for branch in CONFIG:
            with tempfile.TemporaryDirectory() as tmp:
                stage(branch, Path(tmp))
        return
    require(sys.platform == 'linux', '在目标 Linux 主机执行')
    if args.action == 'build':
        include = modules.headers()
        for branch in CONFIG:
            build(branch, include)
    elif args.action == 'bench-build':
        benchmark.BAM = BUILD.parent / ('source-' + BAM_REV)
        benchmark.BUILD = BUILD
        stage_bam(benchmark.BAM)
        benchmark.build_benchmark()
    else:
        require(os.geteuid() == 0, 'load 和 sweep 需要 sudo')
        with open(__file__, 'rb') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            (load if args.action == 'load' else sweep)(args)


if __name__ == '__main__':
    main()
