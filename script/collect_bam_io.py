#!/usr/bin/env python3
"""Collect uninstrumented throughput, sampled stages, and async service placement."""

import argparse
import csv
import hashlib
import json
import math
import os
import re
import shlex
import statistics
import subprocess
import sys
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
IO_UNIT_SHIFTS = {512: 9, 4096: 12}
ACTIVE_IO_UNIT = Path("/proc/swarmio/io_unit_shift")
sys.path.insert(0, str(ROOT / "script/baseline"))
from benchmark import benchmark_result, run_benchmark

sys.path.insert(0, str(ROOT / "bam/benchmarks/async-io"))
try:
    import run_throughput as async_bench
except ModuleNotFoundError as error:
    if error.name != "run_throughput":
        raise
    sys.exit("Check out the async BaM revision before running the collector.")


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("baseline", "baseline-profile", "async-binary", "device", "out"):
        parser.add_argument("--" + name, type=Path, required=name != "baseline-profile")
    parser.add_argument("--bdf", required=True)
    parser.add_argument("--gpu", type=int, default=0)
    parser.add_argument("--io-bytes", type=int, choices=IO_UNIT_SHIFTS, required=True,
                        help="collect one size using a matching SwarmIO timing-model I/O unit")
    parser.add_argument("--qps", type=async_bench.positive, default=256)
    parser.add_argument("--queue-depth", type=async_bench.positive, default=512)
    parser.add_argument("--baseline-threads", type=async_bench.numbers, default=[4096, 8192, 16384, 32768, 65536])
    parser.add_argument("--async-threads", type=async_bench.numbers, default=[512, 1024, 2048, 4096, 8192, 16384, 32768])
    parser.add_argument("--windows", type=async_bench.numbers, default=[8])
    parser.add_argument("--layout-block-threads", type=async_bench.numbers, default=[64, 128, 256])
    parser.add_argument("--ops-512", type=async_bench.positive, default=4194304)
    parser.add_argument("--ops-4096", type=async_bench.positive, default=1048576)
    parser.add_argument("--round-ops-down", action="store_true",
                        help="round the requested reads down to a multiple of each point's thread count")
    parser.add_argument("--throughput-only", action="store_true", help="skip all sampled runs")
    parser.add_argument("--controller-extra-threshold", type=async_bench.positive, default=0)
    parser.add_argument("--repeats", type=async_bench.positive, default=3)
    parser.add_argument("--profile-repeats", type=async_bench.positive, default=1)
    parser.add_argument("--profile-point", choices=("peak", "knee", "both"), default="both")
    parser.add_argument("--profile-stride", type=async_bench.positive, default=512)
    parser.add_argument("--baseline-cache-mib", type=async_bench.positive, default=128)
    parser.add_argument("--cache-slots-512", type=async_bench.positive, default=65536)
    parser.add_argument("--cache-slots-4096", type=async_bench.positive, default=32768)
    parser.add_argument("--sq-batch", type=async_bench.positive, default=1)
    parser.add_argument("--sq-wait-us", type=async_bench.positive, default=4)
    parser.add_argument("--extra-batch", type=async_bench.positive, default=32)
    parser.add_argument("--extra-wait-us", type=async_bench.positive, default=4)
    parser.add_argument("--timeout-seconds", type=async_bench.positive, default=600,
                        help="async watchdog timeout")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args(argv)
    if not args.throughput_only and not args.baseline_profile:
        parser.error("--baseline-profile is required unless --throughput-only is set")
    if args.gpu < 0 or not re.fullmatch(r"[\da-fA-F]{4}:[\da-fA-F]{2}:[\da-fA-F]{2}\.[0-7]", args.bdf):
        parser.error("invalid GPU index or PCI BDF")
    args.bdf = args.bdf.lower()
    depth = args.queue_depth
    if args.qps > 256 or not 4 <= depth <= 4096 or depth & (depth - 1):
        parser.error("expected at most 256 QPs and a power-of-two queue depth in [4, 4096]")
    if any(n % 64 for n in args.baseline_threads) or any(n % 32 for n in args.async_threads):
        parser.error("baseline threads must be a multiple of 64 and async threads a multiple of 32")
    if (args.extra_batch > 64 or args.sq_batch > 65535 or args.profile_stride > 1048576
            or args.sq_wait_us > 1000000 or args.extra_wait_us > 1000000
            or args.timeout_seconds > 86400 or max(args.windows) > 4096
            or any(n < 32 or n > 1024 or n % 32 for n in args.layout_block_threads)):
        parser.error("invalid timing, layout, or window configuration")
    size = args.io_bytes
    ops = getattr(args, f"ops_{size}")
    args.ops = {size: ops}
    slots = getattr(args, f"cache_slots_{size}")
    if not 4 <= slots <= 65536 or slots % 4:
        parser.error(f"cache slots for {size} B must be a multiple of four in [4, 65536]")
    if args.controller_extra_threshold > 2**32 - 1:
        parser.error("controller threshold exceeds uint32")
    counts = args.baseline_threads + args.async_threads
    if not max(counts) <= ops <= 2**30:
        parser.error("ops must cover all threads and not exceed 2^30")
    if not args.round_ops_down and any(ops % n for n in counts):
        parser.error(f"ops for {size} B must divide evenly across all thread counts and be in [2, 2^30]")
    return args


def geometry(args, impl, size, threads, window, block=64):
    return dict(implementation=impl, io_bytes=size, qps=args.qps, queue_depth=args.queue_depth,
                threads=threads, window=window, block_threads=block)


def points(args):
    for threads in args.baseline_threads:
        yield geometry(args, "baseline", args.io_bytes, threads, 1)
    for window in args.windows:
        for threads in args.async_threads:
            yield geometry(args, "async", args.io_bytes, threads, window)


def check_study_instance(args):
    params = async_bench.check_bound_instance(args.device, args.bdf)
    try:
        shift = ACTIVE_IO_UNIT.read_text().strip()
        source = str(ACTIVE_IO_UNIT)
    except FileNotFoundError:
        shift = params.get("io_unit_shift")
        source = str(async_bench.PARAMETERS / "io_unit_shift")
    expected = str(IO_UNIT_SHIFTS[args.io_bytes])
    if shift != expected:
        raise ValueError(f"{args.io_bytes} B collection requires io_unit_shift={expected}; "
                         f"{source} reports {shift if shift is not None else 'unavailable'}")
    return {**params, "active_io_unit_shift": shift, "io_unit_shift_source": source}


def baseline_command(args, point, prefix):
    size, threads = point["io_bytes"], point["threads"]
    cmd = ["env", "BAM_SWARMIO_FAULT_EXIT=1", str(args.baseline_profile if prefix else args.baseline),
           f"--ctrl={args.device}", f"--gpu={args.gpu}", "--n_ctrls=1", "--blk_size=64",
           f"--threads={threads}", f"--reqs={args.ops[size] // threads}",
           f"--pages={args.baseline_cache_mib * 2**20 // size}", f"--num_blks={128 * 2**20 // size}",
           f"--page_size={size}", f"--num_queues={args.qps}", f"--queue_depth={args.queue_depth}",
           "--random=true", "--access_type=0"]
    if prefix:
        # Original BaM assigns at most ceil(warps/QP) warps to any QP and at most one
        # extra READ per main READ. This window covers all tickets, even at the least balanced point.
        max_q_ops = math.ceil((threads // 32) / args.qps) * 32 * (args.ops[size] // threads)
        cmd += [f"--io_profile_prefix={prefix}", f"--io_profile_stride={args.profile_stride}",
                f"--io_profile_tickets={2 * max_q_ops}", "--io_profile_sq_breakdown=true",
                "--io_profile_sq_lock=true"]
    return cmd


def async_command(args, point, profile):
    size = point["io_bytes"]
    opts = SimpleNamespace(
        binary=args.async_binary, device=args.device, gpu=args.gpu, nsid=1, lba=0,
        ops_by_size=args.ops, pages_by_size={size: 1 << (args.ops[size] - 1).bit_length()},
        block_threads=point["block_threads"], window=point["window"],
        cache_slots=getattr(args, f"cache_slots_{size}"), cache_ways=4, request_slots=65536,
        sq_mode="dedicated", sq_batch=args.sq_batch, sq_wait_us=args.sq_wait_us,
        controller_extra_threshold=args.controller_extra_threshold,
        extra_batch=args.extra_batch, extra_wait_us=args.extra_wait_us, timeout_seconds=args.timeout_seconds,
        sq_publish_profile=False, sq_publish_breakdown=profile,
        stage_profile_stride=args.profile_stride if profile else None)
    return async_bench.command(opts, size, args.qps, args.queue_depth, point["threads"])


def read_csv(path):
    with path.open(newline="") as file:
        return list(csv.DictReader(file))


def single_csv(path):
    row, = read_csv(path)
    return row


def fields(line):
    return dict(token.split("=", 1) for token in line.split() if "=" in token)


def stage(context, name, unit, samples, total_ns):
    return {**context, "stage": name, "unit": unit, "samples": samples, "total_ns": total_ns,
            "mean_ns": total_ns / samples if samples else None}


def baseline_profile(prefix, context):
    request_rows = read_csv(prefix.with_name(prefix.name + "-requests.csv"))
    report = single_csv(prefix.with_name(prefix.name + "-run.csv"))
    if not request_rows or len(request_rows) != int(report["sampled_reads"]):
        raise ValueError("baseline profile sample count does not match its run report")
    if any(int(row["cq_status"]) for row in request_rows):
        raise ValueError("baseline profile contains failed NVMe completions")
    constructed = single_csv(prefix.with_name(prefix.name + "-construct.csv"))
    stages = [stage(context, "sqe_construct", "main_sqe", int(constructed["samples"]),
                    int(constructed["total_ns"]))]
    if not stages[0]["samples"]:
        raise ValueError("no baseline SQE construction samples")
    for kind in ("main", "extra"):
        rows = [row for row in request_rows if row["read_kind"] == kind]
        for key, name in (("sqe_copy_ns", "sqe_copy"), ("sq_slot_wait_ns", "sq_slot_wait"),
                          ("sq_publish_wait_ns", "sq_ready_to_db"), ("sq_predecessor_wait_ns", "sq_predecessor_wait"),
                          ("sq_publisher_wait_ns", "sq_publisher_wait"), ("cq_poll_ns", "cq_poll_until_own_cqe")):
            stages.append(stage(context, name, kind + "_sqe", len(rows), sum(int(r[key]) for r in rows)))
    stages.append(stage(context, "cq_mmio_instruction", "doorbell",
                        sum(int(r["cq_mmio_samples"]) for r in request_rows),
                        sum(int(r["cq_mmio_ns"]) for r in request_rows)))
    lock = [{**context, **row} for row in read_csv(prefix.with_name(prefix.name + "-sq-lock.csv"))]
    return stages, lock


ASYNC_STAGE_UNITS = {
    "sqe_construct": "main_sqe", "sqe_copy": "main_sqe", "sq_publish_work": "sq_doorbell_batch",
    "sq_mmio_instruction": "doorbell", "cq_consume_batch": "cq_batch", "cq_poll_empty": "empty_poll",
    "cq_mmio_instruction": "doorbell", "app_submit_accepted": "app_call", "app_submit_busy": "app_call",
    "app_check_pending": "app_call", "app_check_complete": "app_call",
}


def async_profile(text, report, context):
    groups = {}
    placements = []
    resources = {}
    for line in text.splitlines():
        if line.startswith("stage_metric="):
            stat = fields(line)
            groups[stat["stage_metric"]] = stat
        elif line.startswith("kernel_resources="):
            resources = fields(line)
            del resources["kernel_resources"]
        elif line.startswith("service_block="):
            placements.append(fields(line))
        elif line.startswith("mode="):
            layout = fields(line)
    if groups.keys() != ASYNC_STAGE_UNITS.keys() or not resources:
        raise ValueError("async stage or resource data missing")
    stages = []
    for name, unit in ASYNC_STAGE_UNITS.items():
        data = groups[name]
        stages.append(stage(context, name, unit, int(data["samples"]), int(data["total_ns"])))
    cq = groups["cq_consume_batch"]
    stages.append(stage(context, "cq_consume_batch", "cqe", int(cq["units"]), int(cq["total_ns"])))
    samples = report["sq_publish_samples"]
    for name in ("sq_predecessor_wait", "sq_publisher_wait"):
        mean = report[name + "_mean_ns"]
        stages.append({**stage(context, name, "mixed_sqe", samples, mean * samples),
                       "p50_ns": report[name + "_p50_ns"], "p99_ns": report[name + "_p99_ns"]})
    total_mean = report["sq_predecessor_wait_mean_ns"] + report["sq_publisher_wait_mean_ns"]
    stages.append({**stage(context, "sq_ready_to_db", "mixed_sqe", samples, total_mean * samples),
                   "p50_ns": report["sq_ready_to_db_p50_ns"], "p99_ns": report["sq_ready_to_db_p99_ns"]})
    if len({int(p["service_block"]) for p in placements}) != len(placements):
        raise ValueError("async service placement contains duplicate block IDs")
    shared = set.intersection(*(set(p["sm_id"] for p in placements if p["role"] == role)
                                for role in ("sq", "cq")))
    roles = []
    for role in ("sq", "cq"):
        sms = {int(p["sm_id"]) for p in placements if p["role"] == role}
        count = sum(p["role"] == role for p in placements)
        if not sms or count != int(layout[f"{role}_blocks"]):
            raise ValueError(f"async {role} service placement missing")
        width = context["block_threads"]
        roles.append({**context, "role": role, "blocks": count, "service_lanes": context["qps"],
                      "launched_warps": count * (width // 32), "entry_sms": len(sms),
                      "entry_sm_ids": ";".join(map(str, sorted(sms))), "shared_sq_cq_entry_sms": len(shared),
                      "app_blocks": layout["app_blocks"], **resources})
    return stages, roles


def summarize(args, runs):
    by_point = {}
    for row in runs:
        if row["phase"] == "throughput" and row["status"] == "ok":
            key = tuple(row[k] for k in ("implementation", "io_bytes", "threads", "window"))
            by_point.setdefault(key, []).append(row)
    summary = []
    for (impl, size, threads, window), rows in sorted(by_point.items()):
        if len(rows) != args.repeats:
            continue
        rates = [r["logical_iops"] for r in rows]
        summary.append(dict(geometry(args, impl, size, threads, window), runs=len(rows),
                            median_logical_iops=statistics.median(rates), min_logical_iops=min(rates),
                            max_logical_iops=max(rates),
                            median_physical_iops=statistics.median(r["physical_iops"] for r in rows)))
    peaks = []
    for impl, size, window in sorted({(r["implementation"], r["io_bytes"], r["window"]) for r in summary}):
        rows = [r for r in summary if (r["implementation"], r["io_bytes"], r["window"]) == (impl, size, window)]
        top, knee, threshold = async_bench.pick_peak(rows, 0.95)
        _, knee99, _ = async_bench.pick_peak(rows, 0.99)
        peaks.append(dict(first_99pct_threads=knee99["threads"], implementation=impl, io_bytes=size, qps=args.qps, queue_depth=args.queue_depth,
                          window=window, peak_threads=top["threads"], peak_iops=top["median_logical_iops"],
                          first_95pct_threads=knee["threads"], target_95pct_iops=threshold,
                          max_measured_threads=max(r["threads"] for r in rows),
                          peak_at_scan_edge=top["threads"] == max(r["threads"] for r in rows)))
    return summary, peaks


def provenance(binary, expected_profile, baseline):
    binary = binary.resolve(strict=True)
    if not os.access(binary, os.X_OK):
        raise ValueError(f"not an executable binary: {binary}")
    directory = binary.parent.parent
    cache = (directory / "CMakeCache.txt").read_text()
    expected = "ON" if expected_profile else "OFF"
    if not re.search(rf"^BAM_IO_PROFILE:BOOL={expected}$", cache, re.M):
        raise ValueError(f"expected BAM_IO_PROFILE={expected} in {directory / 'CMakeCache.txt'}")
    manifest = {}
    if baseline:
        manifest = json.loads((directory / "benchmark.json").read_text())
        if manifest.get("fault_poll_spins") != 4096:
            raise ValueError(f"{binary}: expected the historical 4096-spin build")
    return dict(binary=str(binary), sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
                cmake_cache=str(directory / "CMakeCache.txt"), build=manifest)


def run(args):
    if args.dry_run:
        print(f"Requires SwarmIO io_unit_shift={IO_UNIT_SHIFTS[args.io_bytes]} for {args.io_bytes} B.")
        for point in points(args):
            cmd = (baseline_command(args, point, None) if point["implementation"] == "baseline"
                   else async_command(args, point, False))
            print(f"{args.repeats}x {shlex.join(cmd)}")
        if args.throughput_only:
            return
        print(f"Stage runs select {args.profile_point} from successful uninstrumented points.")
        return

    if os.geteuid() != 0:
        raise ValueError("run the collector with sudo to open the existing SwarmIO device")
    args.device = args.device.resolve(strict=True)
    args.out = args.out.resolve()
    params = check_study_instance(args)
    build_files = dict(baseline=provenance(args.baseline, False, True),
                       async_binary=provenance(args.async_binary, False, False))
    checks = []
    if not args.throughput_only:
        build_files["baseline_profile"] = provenance(args.baseline_profile, True, True)
        if build_files["baseline"]["build"]["bam_revision"] != build_files["baseline_profile"]["build"]["bam_revision"]:
            raise ValueError("baseline throughput and profile binaries must come from the same BaM commit")
        checks.extend([("baseline_profile", "--io_profile_sq_lock"), ("async_binary", "--stage-profile-stride")])
    for key, info in build_files.items():
        setattr(args, key, Path(info["binary"]))
    if args.controller_extra_threshold:
        checks.append(("async_binary", "--controller-extra-threshold"))
    for key, flag in checks:
        help_run = subprocess.run([str(getattr(args, key)), "--help"], capture_output=True, text=True, check=False)
        if flag.lstrip("-") not in help_run.stdout + help_run.stderr:
            raise ValueError(f"{getattr(args, key)}: missing {flag}, rebuild the instrumented revision")
    args.out.mkdir(parents=True, exist_ok=False)
    for key, info in build_files.items():
        (args.out / f"{key}-CMakeCache.txt").write_text(Path(info["cmake_cache"]).read_text())
    head = subprocess.check_output(["git", "-C", str(ROOT / "bam"), "rev-parse", "HEAD"], text=True).strip()
    (args.out / "manifest.json").write_text(json.dumps(dict(config=vars(args), device_parameters=params,
                                                            binaries=build_files, bam_checkout=head,
                                                            kernel=os.uname().release), indent=2, default=str) + "\n")
    runs, stages, locks, resources = [], [], [], []

    def save():
        summary, peaks = summarize(args, runs)
        reference = {(r["implementation"], r["io_bytes"], r["threads"], r["window"], r["block_threads"]):
                     r["median_logical_iops"] for r in summary}
        for row in runs:
            if row["phase"] == "profile" and row["status"] == "ok":
                key = tuple(row[k] for k in ("implementation", "io_bytes", "threads", "window", "block_threads"))
                if key in reference:
                    row["throughput_reference_iops"] = reference[key]
                    row["profile_overhead_pct"] = 100 * (row["logical_iops"] / reference[key] - 1)
        for name, rows in (("runs", runs), ("throughput", summary), ("peak", peaks),
                           ("stages", stages), ("sq-lock", locks), ("resources", resources)):
            if rows:
                async_bench.write_csv(args.out / f"{name}.csv", rows)
        return peaks

    def trial(point, profile, repeat):
        impl, size, threads, window, block = (point[k] for k in
            ("implementation", "io_bytes", "threads", "window", "block_threads"))
        phase = "profile" if profile else "throughput"
        ops = args.ops[size] // threads * threads
        folder = args.out / "raw" / f"{phase}-{impl}-{size}-t{threads}-w{window}-b{block}-r{repeat}"
        folder.mkdir(parents=True)
        log = folder / "benchmark.log"
        row = dict(point, phase=phase, repeat=repeat, logical_ops=ops,
                   log=str(log.relative_to(args.out)), status="failed")
        runs.append(row)
        if impl == "baseline" and threads > args.baseline_cache_mib * 2**20 // size:
            row.update(status="capacity", reason="baseline DMA pages fewer than application threads")
            return
        if check_study_instance(args) != params:
            raise RuntimeError("SwarmIO settings changed during collection")
        print(folder.name, flush=True)
        prefix = folder / "profile"
        cmd = (baseline_command(args, point, prefix if profile else None) if impl == "baseline"
               else async_command(args, point, profile))
        (folder / "command.json").write_text(json.dumps(cmd, indent=2) + "\n")
        code = run_benchmark(cmd, log)
        contents = log.read_text(errors="replace")
        if code == 77 and impl == "async":
            row.update(status="capacity", reason=next((s for s in contents.splitlines()
                                                       if s.startswith("CAPACITY ")), "cooperative launch limit"))
            return
        if code:
            raise RuntimeError(f"benchmark exited with {code}, see {log}")
        context = dict(point, repeat=repeat, log=row["log"])
        if impl == "baseline":
            elapsed, logical, extra = benchmark_result(log, "author", args.qps, args.queue_depth, ops)
            row.update(kernel_us=elapsed, logical_iops=logical, extra_reads=extra,
                       physical_iops=(ops + extra) * 1e6 / elapsed)
            if profile:
                trial_stages, trial_locks = baseline_profile(prefix, context)
                stages.extend(trial_stages)
                locks.extend(trial_locks)
        else:
            report = async_bench.rows_from_log(contents, size, args.qps, args.queue_depth, threads, ops,
                                              1 << (args.ops[size] - 1).bit_length(), args.extra_batch,
                                              args.extra_wait_us, sq_publish_breakdown=profile,
                                              controller_extra_threshold=args.controller_extra_threshold)
            match = re.search(r"^completed=.*? app_queries=(\d+)", contents, re.M)
            if not match:
                raise ValueError("missing app_queries")
            queries = int(match[1])
            # Cold throughput has exactly one terminal query per accepted handle.
            if queries < ops:
                raise ValueError("fewer application queries than completed cold reads")
            row.update(busy_per_read=report["busy"] / ops, pending_per_read=(queries - ops) / ops)
            row.update(report)
            if profile:
                trial_stages, trial_resources = async_profile(contents, report, context)
                stages.extend(trial_stages)
                resources.extend(trial_resources)
        row["status"] = "ok"

    try:
        for point in points(args):
            for repeat in range(1, args.repeats + 1):
                trial(point, False, repeat)
                if runs[-1]["status"] == "capacity":
                    break
            save()
        peaks = save()
        expected = {(impl, args.io_bytes, w) for impl in ("baseline", "async")
                    for w in ([1] if impl == "baseline" else args.windows)}
        if {(p["implementation"], p["io_bytes"], p["window"]) for p in peaks} != expected:
            raise RuntimeError("one or more requested scans had no complete throughput point")
        if args.throughput_only:
            print(f"Results in {args.out}")
            return
        for peak in peaks:
            impl, size, window = (peak[k] for k in ("implementation", "io_bytes", "window"))
            thread_counts = []
            if args.profile_point in ("peak", "both"):
                thread_counts.append(peak["peak_threads"])
            if args.profile_point in ("knee", "both") and peak["first_95pct_threads"] not in thread_counts:
                thread_counts.append(peak["first_95pct_threads"])
            for threads in thread_counts:
                layouts = [64]
                if impl == "async" and threads == peak["peak_threads"]:
                    layouts = sorted({64, *args.layout_block_threads})
                for block in layouts:
                    for repeat in range(1, args.profile_repeats + 1):
                        trial(geometry(args, impl, size, threads, window, block), True, repeat)
                        if runs[-1]["status"] == "capacity":
                            break
                    save()
    finally:
        save()
    print(f"Results in {args.out}")


if __name__ == "__main__":
    try:
        run(parse_args())
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, KeyError, ValueError, RuntimeError) as error:
        sys.exit(str(error))
