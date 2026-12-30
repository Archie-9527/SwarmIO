#!/usr/bin/env python3
"""From the SwarmIO stage1 root. Each hardware action must be requested separately."""
import argparse
import configparser
import csv
import json
import os
from pathlib import Path
import pwd
import re
import shlex
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import s6_options as opts

root = Path.cwd()
sys.path.insert(0, str(root))
if not (root / 's6_bam_readftl.py').is_file():
    sys.exit('请在 ~/SwarmIO 的 v2-readftl-stage1 工作区执行。')
import s6_bam_readftl as s6
import branch_latency as bl
from common import check_controller
from branch_latency import output, require

KERNEL = '6.8.0-149-generic'
STAGE1 = 'v2-readftl-stage1'
OPT4 = 'v2-readftl-stage2-opt4'
REVS = {bl.BASE: '3441fb20ce13a0ef88a4ed3f367e85c33f3b7d53',
        bl.FTL: '736e767878df0a2c46d3b67153b897df7356c982',
        STAGE1: 'd2717186413f09887fc5dc8ac14e0aa0093f265f',
        OPT4: 'ad8f5a8ca2f1d72b3eda8fe0d3515fe2d12b8582'}
bl.CONFIG[STAGE1] = 'read-ftl.conf'
bl.CONFIG[OPT4] = 'read-ftl.conf'
bl.OUT = root / 'results' / ('s6-' + KERNEL)
bl.revision = REVS.__getitem__  # Export only the exact commits listed above.
export_stage = bl.stage


def stage(branch, folder):
    tree = export_stage(branch, folder)
    if branch == bl.BASE:
        return tree
    # Some Ubuntu HWE headers lack NVME_SC_DNR. Keep the unshifted status
    # local to read_status; a global -D could collide with a kernel enum.
    path = tree / 'src/ftl/read_ftl.c'
    source = path.read_text()
    before, sep, body = source.partition('static u16 read_status(')
    fn, end, after = body.partition('\n}\n')
    require(sep and end and fn.count('NVME_SC_DNR') == 7 and
            source.count('NVME_SC_DNR') == 7 and fn.count('\n{\n') == 1,
            f'{branch} read_status 与预期不符，未应用 DNR 兼容修复')
    fn = fn.replace('NVME_SC_DNR', 'RFTL_STATUS_DNR').replace(
        '\n{\n', '\n{\n\t/* DNR before the dispatcher shifts status for the CQ phase bit. */\n'
        '\tenum { RFTL_STATUS_DNR = 0x4000 };\n')
    path.write_text(before + sep + fn + end + after)
    bl.write_json(folder / 'revision.json', dict(
        branch=branch, commit=REVS[branch], compatibility='read_status: DNR=0x4000',
        read_ftl_sha256=bl.modules.digest(path)))
    print(f'{branch} 已在隔离副本应用 DNR 兼容修复', flush=True)
    return tree


bl.stage = stage


def config(tree, branch, pattern=False):
    src = tree / 'configs' / bl.CONFIG[branch]
    text = src.read_text()
    if branch != bl.BASE:
        require('preload=existing\n' in text and 'valid_bytes=0\n' in text, 'FTL 配置不符')
        text = text.replace('valid_bytes=0\n', 'valid_bytes=268435456\n')
        if pattern:
            text = text.replace('preload=existing\n', 'preload=pattern\n')
    for old, new in [('dsa_wq_sizes=2,32', 'dsa_wq_sizes=2,30'),
                     ('num_dma_descs_per_worker=32', 'num_dma_descs_per_worker=30'),
                     ('dma_batch_size=16', 'dma_batch_size=32'),
                     ('target_miops=40', 'target_miops=80')]:
        text = text.replace(old, new)
    for line in ['memmap_start=4G', 'memmap_size=24G', 'cpus=8-15', 'dsa_wq_sizes=2,30',
                 'dma_batch_size=32', 'num_dma_descs_per_worker=30']:
        require(line in text.splitlines(), '配置不符 ' + line)
    return text


def idxd_headers():
    explicit = os.environ.get('IDXD_INCLUDE')
    if explicit:
        include = Path(explicit).expanduser()
    else:
        home = Path.home()
        if os.geteuid() == 0 and os.environ.get('SUDO_UID'):
            home = Path(pwd.getpwuid(int(os.environ['SUDO_UID'])).pw_dir)
        include = (home / 'swarmio-deps' / KERNEL /
                   'ubuntu/linux-hwe-6.8-6.8.0/drivers/dma/idxd')
    include = include.resolve()
    print(f'IDXD_INCLUDE={include}', flush=True)
    for name in ('idxd.h', 'registers.h'):
        header = include / name
        require(header.is_file() and os.access(header, os.R_OK),
                f'找不到或无法读取 {header}。请确认 Ubuntu HWE {KERNEL} 源码路径，'
                '在普通用户终端设置 IDXD_INCLUDE 后运行 python3 -B s6-149/run.py build')
    return include


def build(plan, ftl_only=False):
    if ftl_only:
        artifact(bl.BASE)
        print('已校验并复用 v2-baseline', flush=True)
    if not plan:
        include = idxd_headers()
    for branch in REVS:
        if ftl_only and branch == bl.BASE:
            continue
        if plan:
            with tempfile.TemporaryDirectory() as tmp:
                tree = bl.stage(branch, Path(tmp))
                config(tree, branch)
                if branch != bl.BASE:
                    config(tree, branch, True)
            continue
        try:
            bl.build(branch, include)
        except subprocess.CalledProcessError:
            logs = sorted((bl.OUT / branch).glob('build-*/compile.log'), key=lambda x: x.stat().st_mtime)
            if logs:
                print(logs[-1], logs[-1].read_text(errors='replace')[-2000:], sep='\n')
            raise
        tree = bl.artifact(branch).parent
        (tree / 's6.conf').write_text(config(tree, branch))
        if branch != bl.BASE:
            (tree / 'pattern-256m.conf').write_text(config(tree, branch, True))


def artifact(branch):
    ko = bl.artifact(branch)
    rev = json.loads((ko.parent.parent / 'revision.json').read_text())['commit']
    require(rev == REVS[branch], '请先重建对应版本')
    require(output('modinfo', '-F', 'vermagic', ko).split()[0] == KERNEL, '内核不匹配')
    return ko


def check_memory(cmdline, iomem, values=None):
    """Require the requested window in both the boot arguments and live map."""
    gib = 1 << 30
    values = values or {}
    offset = int(values.get('memmap_start', '4G')[:-1])
    length = int(values.get('memmap_size', '24G')[:-1])
    start, end = offset*gib, (offset+length)*gib
    ranges = [(int(m[2]), int(m[1])) for word in cmdline.split()
              if (m := re.fullmatch(r'memmap=(\d+)G\$(\d+)G', word))]
    require(any(base <= offset and base+size >= offset+length for base, size in ranges),
            f'没有覆盖 [{offset},{offset+length}) GiB 的 memmap 预留参数')
    covered = start
    for line in iomem.splitlines():
        match = re.fullmatch(r'\s*([0-9a-fA-F]+)-([0-9a-fA-F]+)\s*:\s*(.+)', line)
        if not match:
            continue
        left, right = int(match[1], 16), int(match[2], 16) + 1
        if right <= start or left >= end:
            continue
        print(line)
        require(match[3].strip().lower() == 'reserved',
                '目标区间内存在非 Reserved 资源，请核对 /proc/iomem')
        require(left <= covered, '目标区间的 Reserved 记录不连续，请核对 /proc/iomem')
        covered = max(covered, right)
    require(covered >= end, '无法确认目标区间全部预留，请用 sudo 检查 /proc/iomem')
    print(f'SwarmIO 使用 [{offset},{offset+length}) GiB，数据区 [{offset+4},{offset+length}) GiB。')


def load_identity():
    # A reboot or a new sysfs module instance invalidates previous load options.
    st = Path('/sys/module/swarmio').stat()
    # sysfs timestamps can change while the same module remains loaded.
    return [Path('/proc/sys/kernel/random/boot_id').read_text().strip(), st.st_ino]


def active_load(ko):
    path = ko.parent.parent / 'active-load.json'
    if path.is_file() and not path.is_symlink():
        saved = json.loads(path.read_text())
        if saved.get('instance') == load_identity():
            return saved
    return {}


def settings(args, tree):
    cap = s6.DSA / 'max_work_queues_size'
    limit = int(cap.read_text()) if cap.is_file() else 128
    values = opts.effective(args, config(tree, args.branch), limit)
    print(opts.render(values), flush=True)
    return values


def load(args):
    if args.dry_run:
        with tempfile.TemporaryDirectory() as tmp:
            settings(args, bl.stage(args.branch, Path(tmp)))
        return
    require(not Path('/sys/module/libnvm').exists() and not Path('/sys/module/swarmio').exists(),
            '先排空和卸载旧实例')
    ko = artifact(args.branch)
    values = settings(args, ko.parent)
    check_memory(Path('/proc/cmdline').read_text(), Path('/proc/iomem').read_text(), values)
    with tempfile.TemporaryDirectory() as tmp:
        cfg = Path(tmp) / 'effective.conf'
        cfg.write_text(opts.render(values))
        bl.load(SimpleNamespace(branch=args.branch, config=cfg, paper=False))
    bl.Runner(args, ko.parent).verify_module(ko)
    s6.require_dma(s6.runtime())
    record = dict(instance=load_identity(), load=values,
                  out=str(opts.result_root(args.out, args.branch)) if args.out else None)
    with tempfile.NamedTemporaryFile('w', dir=ko.parent.parent, delete=False) as file:
        json.dump(record, file, indent=2)
    Path(file.name).replace(ko.parent.parent / 'active-load.json')
    print((bl.TIMES if args.branch == bl.BASE else s6.PROC).read_text())


def check_bam():
    require(os.access(s6.BENCH, os.X_OK), f'缺少 {s6.BENCH}')
    require('BAM_IO_PROFILE:BOOL=OFF' in (s6.BUILD / 'CMakeCache.txt').read_text().splitlines(),
            '需要 BAM_IO_PROFILE=OFF')
    require('not found' not in output('ldd', s6.BENCH), 'BaM 动态库缺失')
    require(s6.KO.is_file() and list(s6.KO.parent.rglob('libnvm.ko')) == [s6.KO],
            '需要唯一的 bam/Release/module/libnvm.ko')
    require(output('modinfo', '-F', 'vermagic', s6.KO).split()[0] == KERNEL and
            'nvidia' in output('modinfo', '-F', 'depends', s6.KO).split(','), '请重编 libnvm')
    subprocess.run([sys.executable, '-B', Path(__file__).resolve().with_name('nvidia_abi.py'),
                    '--ko', s6.KO], check=True)
    print('BaM', s6.BENCH, bl.modules.digest(s6.BENCH), flush=True)


def test(args):
    ko = artifact(args.branch)
    runner = bl.Runner(args, ko.parent)
    runner.verify_module(ko)
    check_bam()
    s6.require_dma(s6.runtime())
    require((s6.DEVICE / 'vendor').read_text().strip() == '0x0c51' and
            (s6.DEVICE / 'device').read_text().strip() == '0x0110', '虚拟盘 PCI ID 不匹配')
    require((s6.PARAM / 'prepare_unload').read_text().strip() == '0', '已进入排空状态')
    if args.action == 'bind':
        require(not s6.find_ctrl(), '已经绑定')
        driver = s6.DEVICE / 'driver'
        require(not driver.is_symlink() or driver.resolve().name == 'nvme', '设备驱动异常')
        s6.unbound_check()
        subprocess.run(['bash', 'scripts/load_bam.sh', s6.DEVICE.name], check=True)
        subprocess.run(['udevadm', 'settle', '--timeout=10'], check=True)
    check_controller(s6.BENCH, 1)
    runner.verify_module(s6.KO, 'libnvm')
    if args.action == 'bind':
        print(s6.DEVICE.name, '->', s6.find_ctrl())
        return
    saved = active_load(ko)
    parent = opts.result_root(args.out or saved.get('out'), args.branch)
    target = opts.destination(parent, args.name, args.branch + '-' + args.action)
    with opts.result_files(target) as out:
        if saved:
            (out / 'load.conf').write_text(opts.render(saved['load']))
        info = dict(branch=args.branch, revision=REVS[args.branch], kernel=KERNEL,
                    action=args.action, parameters=s6.runtime(), benchmark_sha256=bl.modules.digest(s6.BENCH),
                    module_sha256=bl.modules.digest(ko), module=str(ko))
        (out / 'runtime.json').write_text(json.dumps(info, indent=2) + '\n')
        run_points(args, runner, out)


def run_points(args, runner, out):
    gpu = output(sys.executable, '-c', s6.CUDA_BDF_QUERY, '0')
    proc = bl.TIMES if args.branch == bl.BASE else s6.PROC
    threads, queues, reqs = (64, 8, 8) if args.action == 'smoke' else (8192, 64, 16)
    summary = []
    for size in (512, 4096):
        check_controller(s6.BENCH, 1)
        before = proc.read_text()
        valid = 256*s6.MIB if args.branch == bl.BASE else int(s6.fields(before.splitlines()[0])['valid_bytes'])
        blocks = s6.plan(size, valid, False)
        pages = 64*s6.MIB // size
        require(s6.bar1_bytes(gpu)[1] >= s6.mapped_bytes(pages*size, queues, 512) + s6.BAR1_RESERVE,
                'BAR1 空间不足')
        cmd = ['env', 'BAM_SWARMIO_FAULT_EXIT=1', 'SWARMIO_COMPARE_KERNEL=author', str(s6.BENCH),
               '--ctrl=/dev/libnvm0', '--gpu=0', '--n_ctrls=1', '--blk_size=64',
               f'--threads={threads}', f'--reqs={reqs}', f'--pages={pages}', f'--num_blks={blocks}',
               f'--page_size={size}', f'--num_queues={queues}', '--queue_depth=512',
               '--random=true', '--access_type=0']
        log = out / f'{size}.log'
        log.with_suffix('.cmd').write_text(shlex.join(cmd) + '\n')
        log.with_suffix('.before').write_text(before)
        rc = bl.run_benchmark(cmd, log)
        after = proc.read_text()
        log.with_suffix('.after').write_text(after)
        runner.check_kernel(log.with_suffix('.kernel'))
        require(rc == 0, f'BaM 失败，检查 {log}')
        us, rate, extra = bl.benchmark_result(log, 'author', queues, 512, threads*reqs)
        row = dict(branch=args.branch, revision=REVS[args.branch], bytes=size, elapsed_us=us,
                   ops=threads*reqs, extra=extra, main_miops=rate/1e6, nvme_miops=(threads*reqs+extra)/us)
        if args.branch != bl.BASE:
            row['ftl'], row['counter_mode'] = s6.counters(before, after, threads*reqs, size, extra)
        print(row, flush=True)
        summary.append(row)
        (out / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
        rows = [{**{k: v for k, v in item.items() if k != 'ftl'}, **item.get('ftl', {})}
                for item in summary]
        with (out / 'summary.csv').open('w', newline='') as file:
            writer = csv.DictWriter(file, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    sub = cli.add_subparsers(dest='action', required=True)
    for action in ('plan', 'build', 'check-bam', 'check-memory', 'load', 'bind', 'smoke', 'probe',
                   'export-results'):
        p = sub.add_parser(action)
        if action == 'build':
            p.add_argument('--ftl-only', action='store_true', help='校验并复用已构建的 baseline，只编译两个 FTL')
        if action in ('load', 'bind', 'smoke', 'probe'):
            p.add_argument('branch', choices=REVS)
        if action == 'export-results':
            p.add_argument('branch', nargs='?', choices=REVS, help='省略时导出三个分支')
        if action in ('load', 'smoke', 'probe', 'export-results'):
            p.add_argument('--out', help='结果父目录，测试命令的设置优先于 load')
        if action in ('smoke', 'probe', 'export-results'):
            p.add_argument('--name', help='新建结果子目录名，默认含时间戳，不会覆盖已有目录')
        if action == 'load':
            opts.add_load_options(p)
    args = cli.parse_args()
    if args.action == 'plan':
        return build(True)
    if args.action == 'load' and args.dry_run:
        return load(args)
    if args.action == 'export-results':
        return opts.export_results(bl.OUT, [args.branch] if args.branch else REVS,
                                   opts.result_root(args.out, 'history'), args.name)
    require(os.uname().release == KERNEL, '需要 ' + KERNEL)
    if args.action == 'build':
        headers = Path('/lib/modules') / KERNEL / 'build'
        require((headers / 'Makefile').is_file() and (headers / 'Module.symvers').is_file(),
                f'缺少 {headers} 下的内核构建文件，请安装 linux-headers-{KERNEL}')
        require(f'"{KERNEL}"' in (headers / 'include/generated/utsrelease.h').read_text(),
                '内核头文件与运行版本不一致')
        return build(False, args.ftl_only)
    if args.action == 'check-bam':
        return check_bam()
    require(os.geteuid() == 0, '该动作需使用 sudo')
    if args.action == 'check-memory':
        return check_memory(Path('/proc/cmdline').read_text(), Path('/proc/iomem').read_text())
    if args.action == 'load':
        return load(args)
    test(args)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, RuntimeError, configparser.Error, subprocess.CalledProcessError) as err:
        sys.exit(f'停止执行，{err}')
