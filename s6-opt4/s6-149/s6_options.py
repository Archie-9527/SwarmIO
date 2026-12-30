"""Load configuration and ordinary-user result directories for the s6 runner."""
import configparser
from contextlib import contextmanager
from datetime import datetime
import os
from pathlib import Path
import pwd
import re
import shutil
import tempfile

PRESETS = Path(__file__).resolve().parent / 'configs'
OPTIONS = ('target_miops', 'target_latency', 'num_sched_insts', 'block_size', 'cpus',
           'dma_batch_size', 'dsa_wq_sizes', 'num_dma_descs_per_worker', 'mapping_policy',
           'mapping_mode', 'mapping_seed', 'nand_read_ns', 'controller_and_mapping_ns',
           'nand_output_granularity_bytes', 'channel_bytes_per_sec', 'pcie_bytes_per_sec',
           'valid_bytes')


def add_load_options(p):
    p.add_argument('-i', '--config', help='配置路径或 s6-149/configs 中的预设名，只读取 [load]')
    p.add_argument('--set', dest='overrides', action='append', default=[], metavar='KEY=VALUE',
                   help='覆盖一个 [load] 字段，可重复')
    p.add_argument('--dry-run', action='store_true', help='只显示合并后的配置，不加载模块')
    for key in OPTIONS:
        p.add_argument('--' + key.replace('_', '-'), metavar='VALUE')
    group = p.add_mutually_exclusive_group()
    group.add_argument('--pattern-256m', action='store_true', help='覆盖实验数据区前 256 MiB')
    group.add_argument('--existing', action='store_true', help='保留已准备的数据')
    group.add_argument('--allow-pattern', action='store_true', help='允许按配置覆盖 valid_bytes 范围')


def load_section(text):
    ini = configparser.ConfigParser(interpolation=None, inline_comment_prefixes=('#', ';'))
    ini.read_string(text)
    if ini.defaults() or not ini.has_section('load'):
        raise ValueError('需要 [load] 段，不支持 [DEFAULT]')
    return dict(ini['load'])


def preset_path(value):
    path = Path(value)
    if path.is_file() or '/' in value:
        return path
    name = value if value.endswith('.conf') else value + '.conf'
    for directory in (PRESETS, Path('configs'), Path('config')):
        if (directory / name).is_file():
            return directory / name
    raise ValueError(f'找不到配置 {value}，请指定 .conf 文件路径')


def validate(values, wq_limit):
    cpu_pattern = r'(?:[0-9]+(?:-[0-9]+)?(?:,[0-9]+(?:-[0-9]+)?)*)?'
    for key, value in values.items():
        if key == 'cpus':
            pattern = r'[0-9]+(?:-[0-9]+)?(?:,[0-9]+(?:-[0-9]+)?)*'
        elif key in ('dispatcher_cpus', 'dma_worker_cpus', 'nand_worker_cpus'):
            pattern = cpu_pattern
        elif key == 'coordinator_cpu':
            pattern = r'-1|[0-9]+'
        elif key in ('dsa_wq_sizes', 'dsa_wq_priorities'):
            pattern = r'[0-9]+(?:,[0-9]+)*'
        elif key in ('memmap_start', 'memmap_size'):
            pattern = r'[1-9][0-9]*G'
        elif key in ('model_type', 'mapping_mode', 'mapping_policy', 'preload',
                     'ftl_timing_engine', 'channel_schedule_policy',
                     'event_engine', 'event_channel_assignment',
                     'completion_mode', 'dram_cache_policy',
                     'dram_cache_fill_policy', 'l2p_cache_policy',
                     'l2p_miss_model', 'ftl_metadata_backend'):
            pattern = '[a-z_]+'
        elif key == 'target_miops':
            pattern = r'[0-9]+(?:\.[0-9]+)?'
        elif key.startswith('enable_'):
            pattern = '[01]'
        else:
            pattern = r'0|[1-9][0-9]*'
        if not re.fullmatch(pattern, value):
            raise ValueError(f'无效配置 {key}={value!r}')
    for key, lo, hi in [('direct_batch_size', 1, 32), ('coordinator_batch_limit', 1, 65536),
                        ('coordinator_max_wait_ns', 0, 2**32 - 1), ('event_active_poll', 0, 1),
                        ('direct_retry_filter', 0, 1)]:
        if key in values and not lo <= int(values[key]) <= hi:
            raise ValueError(f'{key} 需要在 {lo}..{hi} 范围内')
    for key in ('use_disp_dma', 'use_worker_dma'):
        if values[key] != '1':
            raise ValueError(f's6 测试需要 {key}=1')
    devices = int(values['dsa_num_devs'])
    n = int(values['dsa_num_wqs_per_grp'])
    sizes = list(map(int, values['dsa_wq_sizes'].split(',')))
    if n < 2 or len(sizes) != n or len(values['dsa_wq_priorities'].split(',')) != n:
        raise ValueError('每组 WQ 数量、深度和优先级列表不一致')
    groups = int(values['dsa_num_grps_per_dev'])
    units = int(values['num_service_units'])
    per_unit = int(values['num_workers_per_service_unit'])
    engines = int(values['dsa_num_engs_per_grp'])
    if not (1 <= devices <= 8 and 1 <= groups <= 4 and groups*n <= 8 and
            1 <= groups*engines <= 4):
        raise ValueError('检查每台 DSA 的组、WQ 和引擎配置；单设备最多 4 组/8 WQ/4 引擎')
    if units > devices * groups:
        raise ValueError('SU 数超过可用 DSA 组总数')
    if sizes[0] < 2 or min(per_unit, int(values['num_dma_descs_per_worker']),
                            int(values['dma_batch_size'])) < 1:
        raise ValueError('Dispatcher WQ 深度至少为 2，Worker 数、描述符数和 batch 大小须为正')

    def parse(text):
        result = set()
        if not text:
            return result
        for part in text.split(','):
            lo, _, hi = part.partition('-')
            result.update(range(int(lo), int(hi or lo) + 1))
        return result

    cpus = parse(values['cpus'])
    if not cpus or max(cpus) >= 8192:
        raise ValueError('无效的 CPU 范围')
    workers = units * per_unit
    d_cpus = parse(values.get('dispatcher_cpus', ''))
    w_cpus = parse(values.get('dma_worker_cpus', ''))
    n_cpus = parse(values.get('nand_worker_cpus', ''))
    if bool(d_cpus) != bool(w_cpus):
        raise ValueError('dispatcher_cpus 与 dma_worker_cpus 必须同时提供')
    if d_cpus:
        if len(d_cpus) != units or len(w_cpus) != workers or d_cpus & w_cpus:
            raise ValueError('Dispatcher/Worker CPU 数量不符或重叠')
    elif len(cpus) < units + workers:
        raise ValueError('CPU 数量不足以容纳所有 Dispatcher 与 Worker')
    nand_flag = values.get('enable_dedicated_nand_workers', '0') == '1'
    nand = int(values.get('nand_workers', '0'))
    event_workers = int(values.get('event_workers', '0'))
    if nand_flag:
        if not 1 <= nand <= min(64, int(values['num_channels'])):
            raise ValueError('nand_workers 超出范围')
        if len(n_cpus) != nand or event_workers not in (0, nand):
            raise ValueError('独立 NAND owner 的 CPU 或 event_workers 不匹配')
    elif nand or n_cpus:
        raise ValueError('关闭独立 NAND owner 时需要 nand_workers=0 且 CPU 为空')
    coord_flag = values.get('enable_dedicated_coordinator', '0') == '1'
    coord = int(values.get('coordinator_cpu', '-1'))
    if coord_flag:
        if coord < 0 or coord >= 8192:
            raise ValueError('独立协调线程需要 coordinator_cpu')
    elif coord != -1:
        raise ValueError('关闭独立协调线程时 coordinator_cpu 必须为 -1')
    role_cpus = d_cpus | w_cpus if d_cpus else cpus.copy()
    if n_cpus & role_cpus or (coord_flag and (coord in role_cpus or coord in n_cpus)):
        raise ValueError('D/W/N/C 角色 CPU 重叠')
    total = groups * sum(sizes)
    if total > wq_limit:
        raise ValueError(f'每台 DSA 请求 WQ 总深度 {total} 超过 {wq_limit}')
    wq_workers = (per_unit + n - 2) // (n - 1)
    if min(sizes[1:]) < int(values['num_dma_descs_per_worker']) * wq_workers:
        raise ValueError('Worker WQ 深度不足以容纳所有 DMA 描述符')
    if int(values['memmap_size'][:-1]) <= 4:
        raise ValueError('memmap_size 必须大于 4G')
    if 'target_miops' in values:
        inst = int(values['num_sched_insts'])
        unit = int(values['block_size'])
        rate = float(values['target_miops'])
        if not inst or inst & (inst-1) or unit < 512 or unit & (unit-1) or not rate:
            raise ValueError('检查 target_miops、num_sched_insts 和 block_size')
        if not 1 <= int(1000 / rate * inst) <= int(values['target_latency']):
            raise ValueError('目标延迟不足或调度间隔小于 1 ns')
        return

    if values['model_type'] != 'read_ftl' or values['preload'] not in ('pattern', 'existing'):
        raise ValueError('FTL 需要 model_type=read_ftl，preload=existing 或 pattern')
    policies = ['striped', 'table']
    if 'mapping_mode' in values:
        policies.extend(['channel_first', 'lun_first', 'plane_first', 'random'])
        mode = values['mapping_mode']
        if mode not in ('auto', 'arithmetic', 'table') or (
                mode == 'arithmetic' and values['mapping_policy'] in ('random', 'table')):
            raise ValueError('mapping_mode 与 mapping_policy 不兼容')
        if values['stats_sample_rate'] != '0':
            raise ValueError('当前隔离构建使用 profile_req=0，不能启用采样')
    if values['mapping_policy'] not in policies:
        raise ValueError('当前分支不支持该 mapping_policy')
    page, logical = int(values['flash_page_bytes']), int(values['logical_page_bytes'])
    unit = int(values.get('nand_output_granularity_bytes', '512'))
    if not 512 <= logical <= page <= 32768 or logical % 512 or page % logical or (
            unit < 512 or unit & (unit - 1) or page % unit):
        raise ValueError('检查逻辑页、物理页和 NAND 输出粒度')
    capacity = page
    for key in ('num_channels', 'luns_per_channel', 'planes_per_lun',
                'blocks_per_plane', 'flash_pages_per_block'):
        capacity *= int(values[key])
    valid = int(values['valid_bytes'])
    if not 0 < capacity <= (int(values['memmap_size'][:-1])-4) * (1 << 30) or (
            valid > capacity or valid % 512):
        raise ValueError('FTL 几何容量或 valid_bytes 超出范围，valid_bytes 还需 512 B 对齐')


def effective(args, defaults, wq_limit=128):
    values = load_section(defaults)
    changes = {}
    if args.config:
        path = preset_path(args.config)
        changes.update(load_section(path.read_text(encoding='utf-8')))
    cli = {key: getattr(args, key) for key in OPTIONS if getattr(args, key) is not None}
    for item in args.overrides:
        key, sep, value = item.partition('=')
        key = key.strip().replace('-', '_')
        if not sep or not key or not value.strip() or key in cli:
            raise ValueError(f'参数格式错误或重复 {item}')
        cli[key] = value.strip()
    changes.update(cli)
    unknown = set(changes) - set(values)
    if unknown:
        raise ValueError(f'{args.branch} 不支持 [load] 字段 {sorted(unknown)}')
    values.update(changes)
    if 'preload' not in values:
        if args.pattern_256m or args.existing or args.allow_pattern:
            raise ValueError('baseline 无 preload')
    elif args.pattern_256m:
        if 'valid_bytes' in cli and cli['valid_bytes'] != '268435456':
            raise ValueError('--pattern-256m 与自定义 valid_bytes 冲突')
        values.update(preload='pattern', valid_bytes='268435456')
    elif args.existing:
        values['preload'] = 'existing'
    elif args.allow_pattern and values['preload'] != 'pattern':
        raise ValueError('--allow-pattern 仅用于明确配置的 preload=pattern')
    elif 'preload' not in changes:
        if not args.dry_run:
            raise ValueError('请选择 --existing 或 --pattern-256m，或在配置中指定 preload')
        print('预览按 existing 展示，实际加载时请指定 --existing 或 --pattern-256m。')
    validate(values, wq_limit)
    if values.get('preload') == 'pattern':
        size = values['valid_bytes'] if values['valid_bytes'] != '0' else '整个 Namespace'
        print(f"注意，pattern 会覆盖数据区，valid_bytes={size}", flush=True)
        if not (args.pattern_256m or args.allow_pattern or args.dry_run):
            raise ValueError('请用 --allow-pattern 确认覆盖，或 --existing 保留数据')
    return values


def render(values):
    return '[load]\n' + ''.join(f'{k}={v}\n' for k, v in values.items())


@contextmanager
def as_caller():
    """Use the invoking account for destination writes, including all new parents."""
    if os.geteuid() != 0 or not int(os.environ.get('SUDO_UID', 0)):
        yield
        return
    user = pwd.getpwuid(int(os.environ['SUDO_UID']))
    gid = int(os.environ.get('SUDO_GID', user.pw_gid))
    original_gid, groups = os.getegid(), os.getgroups()
    try:
        os.initgroups(user.pw_name, gid)
        os.setegid(gid)
        os.seteuid(user.pw_uid)
        yield
    finally:
        os.seteuid(0)
        os.setegid(original_gid)
        os.setgroups(groups)


def result_root(value, branch):
    if not value:
        return Path.cwd() / 's6-results' / branch
    if value == '~' or value.startswith('~/'):
        home = pwd.getpwuid(int(os.environ.get('SUDO_UID', os.getuid()))).pw_dir
        return Path(home) / value[2:]
    return Path(value).absolute()


def destination(parent, name, prefix):
    with as_caller():
        parent.mkdir(mode=0o750, parents=True, exist_ok=True)
        if name:
            if not re.fullmatch(r'[A-Za-z0-9_\u4e00-\u9fff][A-Za-z0-9._\u4e00-\u9fff-]*', name):
                raise ValueError('--name 只能使用单个目录名')
            result = parent / name
            result.mkdir(mode=0o750, exist_ok=False)
        else:
            stamp = datetime.now().strftime('%Y%m%d-%H%M%S')
            result = Path(tempfile.mkdtemp(dir=parent, prefix=f'{prefix}-{stamp}-'))
    print(f'结果目录 {result}', flush=True)
    return result


def publish(source, dest):
    # Open the private input as root. No writes to the user's tree as root.
    if source.is_symlink() or not source.is_file():
        return
    with source.open('rb') as content, as_caller():
        dest.parent.mkdir(mode=0o750, parents=True, exist_ok=True)
        with dest.open('xb') as output:
            shutil.copyfileobj(content, output)


@contextmanager
def result_files(target):
    # Existing benchmark helpers write as root. Even a failed run gets its logs.
    stage = Path(tempfile.mkdtemp(prefix='swarmio-s6-'))
    try:
        yield stage
    finally:
        try:
            for source in sorted(stage.iterdir()):
                publish(source, target / source.name)
        except BaseException:
            print(f'导出未完成，原始结果保留在 {stage}', flush=True)
            raise
        shutil.rmtree(stage)


def export_results(builds, branches, parent, name):
    target = destination(parent, name, 'export')
    count = 0
    for branch in branches:
        for build in sorted((builds / branch).glob('build-*')):
            if build.is_symlink() or not build.is_dir():
                continue
            dest = target / branch / build.name
            for filename in ('revision.json', 'build.json', 'compile.log', 'source/s6.conf',
                             'source/pattern-256m.conf'):
                path = build / filename
                if not path.parent.is_symlink():
                    publish(path, dest / filename)
            for run in sorted(build.iterdir()):
                if run.is_symlink() or not run.is_dir() or not run.name.startswith(('smoke-', 'probe-')):
                    continue
                for path in run.iterdir():
                    if path.name == 'summary.json' or path.suffix in ('.log', '.kernel', '.cmd', '.before', '.after'):
                        publish(path, dest / run.name / path.name)
                count += 1
    print(f'已复制 {count} 轮历史测试及可用的构建记录，原文件不变。')
