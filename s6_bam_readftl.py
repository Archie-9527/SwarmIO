#!/usr/bin/env python3
"""Run from ~/SwarmIO on s6. Only 'bind' calls load_bam.sh. Never (re)loads SwarmIO."""
import argparse
import csv
from datetime import datetime
from pathlib import Path
import re
import shlex
import statistics
import subprocess
import sys

ROOT = Path.cwd()
sys.path.insert(0, str(ROOT / "script/baseline"))
if not (ROOT / "script/baseline/benchmark.py").is_file():
    sys.exit("请在 v2-readftl 的 SwarmIO 根目录运行。")
from benchmark import benchmark_result
from common import bar1_bytes, mapped_bytes, BAR1_RESERVE, CUDA_BDF_QUERY

PCI = Path("/sys/bus/pci/devices")
DEVICE = PCI / "0001:10:00.0"
PARAM = Path("/sys/module/swarmio/parameters")
DSA = Path("/sys/bus/dsa/devices/dsa0")
PROC = Path("/proc/swarmio/read_ftl")
MISC = Path("/sys/class/misc")
BUILD = ROOT / "bam/build-study-baseline-off"
BENCH = BUILD / "bin/nvm-block-bench"
KO = ROOT / "bam/Release/module/libnvm.ko"
MIB = 1024**2

def require(ok, msg):
    if not ok:
        raise ValueError(msg)

def output(*cmd):
    return subprocess.check_output(cmd, text=True).strip()

def fields(line):
    return dict(x.split("=", 1) for x in line.split() if "=" in x)

def runtime():
    keys = ("model_type", "num_service_units", "num_workers_per_service_unit",
            "cpus", "dsa_num_devs", "disp_using_dma", "worker_using_dma",
            "dsa_num_grps_per_dev", "dsa_num_wqs_per_grp", "dsa_num_engs_per_grp",
            "dma_batch_size", "num_dma_descs_per_worker", "dsa_wq_sizes",
            "trace_first_io", "memmap_size")
    return {k: (PARAM / k).read_text().strip() for k in keys if (PARAM / k).is_file()}

def dsa_info(info):
    lines = []
    for dev in range(int(info.get("dsa_num_devs", "1"))):
        root = Path("/sys/bus/dsa/devices") / f"dsa{dev}"
        if not root.is_dir():
            lines.append(f"dsa{dev} 未在 /sys/bus/dsa/devices 中找到")
            continue
        driver = (root / "driver").resolve().name if (root / "driver").is_symlink() else "unbound"
        lines.append(f"dsa{dev}.driver={driver}")
        for key in ("state", "cmd_status", "max_groups", "max_work_queues",
                    "max_engines", "max_work_queues_size"):
            path = root / key
            if path.is_file():
                lines.append(f"dsa{dev}.{key}={path.read_text().strip()}")
        cap = root / "max_work_queues_size"
        if cap.is_file() and info.get("dsa_wq_sizes") and info.get("dsa_num_grps_per_dev"):
            total = int(info["dsa_num_grps_per_dev"]) * sum(map(int,info["dsa_wq_sizes"].split(",")))
            limit = int(cap.read_text())
            lines.append(f"dsa{dev}.requested_total_wq_size={total} limit={limit}")
            if total > limit:
                lines.append("请求的 WQ 总深度超过该 DSA 上限，请调整 WQ 大小和 Worker 描述符数。")
    return lines

def require_dma(info):
    require(all(info.get(k) == "Y" for k in ("disp_using_dma", "worker_using_dma")),
            "本轮要求两条 DMA 路径均开启。请先检查 DSA 绑定和 WQ 配置。")

def snapshot(folder, args):
    folder.mkdir(parents=True, exist_ok=True)
    if PROC.exists():
        (folder / "ftl.txt").write_text(PROC.read_text())
    info = runtime()
    lines = [f"{k}={v}" for k,v in info.items()]
    lines.extend(dsa_info(info))
    for name in ("main", "worker", "dispatcher"):
        f = ROOT / "build" / "src" / f".{name}.o.cmd"
        if f.is_file():
            flags = sorted(set(re.findall(r"-DCONFIG_SWARMIO_\w+", f.read_text(errors="replace"))))
            lines.append(f"local_build_{name}=" + " ".join(flags))
    for cfg in [ROOT/"configs/read-ftl-test.conf", ROOT/"read-ftl-test.conf"]:
        if cfg.is_file():
            lines.append(f"local_config={cfg}")
            lines += [line for line in cfg.read_text().splitlines()
                      if re.match(r"^(use_\w+_dma|batch_worker_dma|coalesce_sqe|use_agg_timing_update|profile_req|num_service_units)\s*=",line)]
    (folder / "runtime.txt").write_text("\n".join(lines)+"\n")
    print("\n".join(lines),flush=True)
    if args.kernel_log:
        raw = output("sudo", "dmesg")
        subset = [x for x in raw.splitlines() if re.search(
            r"swarmio|idxd|\bdsa\b|nvidia_p2p|NVRM:.*Xid|libnvm|DMAR:.*fault", x, re.I)]
        (folder / "kernel-filtered.txt").write_text("\n".join(subset[-300:])+"\n")
    try:
        bdf = output(sys.executable, "-c", CUDA_BDF_QUERY, str(args.gpu))
        total, free = bar1_bytes(bdf)
        msg = f"GPU={bdf} BAR1_total_MiB={total/MIB:.1f} BAR1_free_MiB={free/MIB:.1f}"
    except (RuntimeError, subprocess.CalledProcessError, OSError) as ex:
        msg = f"BAR1 查询失败，{ex}"
        bdf = None
    print(msg,flush=True)
    (folder / "bar1.txt").write_text(msg+"\n")
    return bdf

def status():
    require(PROC.is_file(), "未找到 /proc/swarmio/read_ftl，请核对已加载的模块与 model_type。")
    snap = PROC.read_text()
    cfg = fields(snap.splitlines()[0])
    require(cfg["model_type"] == "read_ftl", "当前模型不是 read_ftl。")
    require((DEVICE / "vendor").read_text().strip() == "0x0c51" and
            (DEVICE / "device").read_text().strip() == "0x0110", "虚拟设备 PCI ID 不匹配。")
    active = runtime()
    driver = (DEVICE / "driver").resolve().name if (DEVICE / "driver").is_symlink() else "unbound"
    print(snap, end="")
    print(DEVICE.name, driver, active, flush=True)
    if active["worker_using_dma"] != "Y" or active["disp_using_dma"] != "Y":
        print("注意，至少一条 DMA 路径未启用，不能按全 DSA 结果报告。")
    require(BENCH.is_file(), f"缺少 {BENCH}")
    cache = (BUILD / "CMakeCache.txt").read_text()
    require(re.search(r"^BAM_IO_PROFILE:BOOL=OFF$", cache, re.M), "请核对 baseline-off 的编译选项。")
    libs = output("ldd", str(BENCH))
    print("\n".join(x for x in libs.splitlines() if "libnvm" in x or "not found" in x))
    require("not found" not in libs, "benchmark 有未找到的动态库。")
    return driver, int(cfg["valid_bytes"])

def unbound_check():
    for block in Path("/sys/class/block").glob("nvme*"):
        if DEVICE.resolve() not in block.resolve().parents:
            continue
        require(not any((block / "holders").iterdir()), f"{block.name} 正被其他块设备占用。")
        require(not output("lsblk", "-ndo", "MOUNTPOINTS", "/dev/"+block.name),
                f"{block.name} 仍有挂载点，停止接管。")
    for dev in PCI.iterdir():
        if dev != DEVICE and (dev / "class").read_text().strip() == "0x010802":
            require((dev / "driver").is_symlink(), f"另有未绑定的 NVMe 控制器 {dev.name}，停止接管。")
    require(not Path("/sys/module/libnvm").exists(), "libnvm 已加载但未找到对应节点，请核对绑定，勿强制卸载。")
    require(KO.is_file() and list(KO.parent.rglob("libnvm.ko")) == [KO],
            f"请确认只有一个模块文件 {KO}")
    require(output("modinfo", "-F", "vermagic", str(KO)).split()[0] == output("uname", "-r"),
            "libnvm.ko 与当前内核版本不符。")
    require("nvidia" in output("modinfo", "-F", "depends", str(KO)).split(","),
            "libnvm.ko 没有 nvidia 依赖。")

def find_ctrl():
    for entry in MISC.glob("libnvm[0-9]*"):
        link = entry / "device"
        node = Path("/dev") / entry.name
        if link.exists() and link.samefile(DEVICE) and node.is_char_device():
            return node
    return None

def plan(size, valid, hot, working_mib=128):
    # Reserve the final partial transfer for an unaligned random starting LBA.
    window = min(working_mib*MIB, valid - 4096 + 512)
    blocks = 1 if hot else (window // 4096 * 4096) // size
    require(blocks > 0 and blocks * size + size - 512 <= valid,
            "有效前缀不足以覆盖随机读范围，请核对 valid_bytes。")
    return blocks

def counters(before, after, n, size, extra):
    def read(snap):
        line = next((x for x in snap.splitlines() if x.startswith("host_reads=")), "")
        totals = {k: int(v) for k, v in fields(line).items()}
        detail = next((x for x in snap.splitlines() if x.startswith("array_bytes=")), "")
        totals.update({k: int(v) for k, v in fields(detail).items()
                       if k != "max_model_latency_ns"})
        for line in snap.splitlines():
            if line.startswith(("submitted=", "data_hits=", "issue_checks=",
                                "timestamps=", "profile_admit_ns=",
                                "profile_admit_calls=",
                                "completion_lock_calls=")):
                totals.update({k: int(v) for k, v in fields(line).items()})
        # Opt4 shares lines between configuration, gauges and counters.
        # Only cumulative values belong in the before/after subtraction.
        raw = fields(snap)
        for k in ("direct_commits", "direct_requests", "direct_entries", "direct_owner_entries",
                  "window_open_ns", "window_owners_ns", "window_merge_publish_ns", "window_close_ns",
                  "direct_retry_skips", "direct_batch_attempts", "direct_empty_batches",
                  "direct_batch_prepared", "direct_batch_accepted",
                  "direct_retries", "direct_queue_full", "direct_prepare_ns", "direct_hold_ns",
                  "direct_lock_wait_ns", "direct_prepare_calls", "direct_lock_calls",
                  "coordinator_polls", "coordinator_batch_waits", "coordinator_batch_items",
                  "coordinator_timeout_opens", "coordinator_pressure_opens", "coordinator_hold_ns",
                  "lookup_direct_items", "lookup_merge_only_items", "lookup_sort_then_merge_items",
                  "lookup_owner_flushes", "window_io_completed"):
            if k in raw:
                totals[k] = int(raw[k])
        return totals

    cfg = fields(" ".join(after.splitlines()))
    unit = int(cfg.get("nand_output_granularity_bytes", 512))
    a, b = read(before), read(after)
    require(a.keys() == b.keys(), "两次快照的统计字段不一致。")
    if b["host_reads"] == n + extra:
        s, mode = b, "post"
    elif b["host_reads"] - a["host_reads"] == n + extra:
        s, mode = {k: v - a[k] for k, v in b.items()}, "delta"
    else:
        raise ValueError("host_reads 与主读和补充读不匹配，请检查并发访问或复位。")
    peaks = next((x for x in after.splitlines()
                  if x.startswith("peak_pending_at_boundary=")), "")
    s.update({k: int(v) for k, v in fields(peaks).items()})
    for k in ("window_io_max", "direct_peak_queue", "direct_pending_fragments"):
        if k in cfg:
            s[k] = int(cfg[k])
    if cfg.get("enable_direct_channel_dispatch") == "1":
        require(s["direct_requests"] == s["completed"] and
                s["direct_entries"] == s["direct_owner_entries"] and
                not s["direct_pending_fragments"], "直投请求或片段未排空")
    if "direct_batch_attempts" in s:
        require(0 <= s["direct_empty_batches"] <= s["direct_batch_attempts"] and
                0 <= s["direct_batch_accepted"] <= s["direct_batch_prepared"] and
                s["direct_batch_accepted"] <= s["direct_requests"],
                "直投批次数或接受请求数异常")
    requested = s.get("requested_bytes", s["channel_bytes"])
    # A warm data cache may bypass the medium completely. Whole-page fills
    # can output more than one aligned unit per host sector.
    cached = cfg.get("enable_dram_cache") == "1"
    amplification = int(cfg["flash_page_bytes"]) if cached else unit
    require(all(v >= 0 for v in s.values()) and 0 <= extra <= n and
            s["host_bytes"] == n * size + extra * 512 and
            s["groups"] == s["array_reads"] + s["hits"] + s["inflight"] and
            0 <= s["groups"] <= s["fragments"] and
            (s["groups"] > 0 or (cached and requested == s["channel_bytes"] == 0 and
                                  s.get("data_hits", 0) > 0)) and
            0 <= requested <= s["host_bytes"] and unit >= 512 and
            s["channel_bytes"] % unit == 0 and
            requested <= s["channel_bytes"] <= (requested // 512) * amplification and
            (not s["groups"] or requested > 0) and s.get("completed", s["host_reads"]) == s["host_reads"],
            "FTL 统计与请求不一致，请检查本轮快照和日志。")
    s["channel_read_amp"] = s["channel_bytes"] / s["host_bytes"]
    if "array_bytes" in s:
        s["array_read_amp"] = s["array_bytes"] / s["host_bytes"]
        s["mean_model_ns"] = s["model_latency_ns"] / s["host_reads"]
    return s, mode

def run_one(folder, args, ctrl, valid, size, threads, queues, reqs, iteration):
    require(ctrl == find_ctrl(), "设备绑定已变化，停止测试。")
    if args.require_dsa:
        require_dma(runtime())
    blocks = plan(size, valid, args.action == "hot", args.working_mib)
    pages = max(threads, 64*MIB // size)
    p = folder / f"{size}B-t{threads}-q{queues}-r{iteration}"
    p.mkdir()
    total, free = bar1_bytes(args.bdf)
    needed = mapped_bytes(pages * size, queues, 512)
    info = (f"cache={pages*size/MIB:g} MiB, mapped_est={needed/MIB:g} MiB, "
            f"reserve={BAR1_RESERVE/MIB:g} MiB, BAR1_free={free/MIB:g}/{total/MIB:g} MiB")
    (p/"bar1.txt").write_text(info+"\n")
    if needed + BAR1_RESERVE > free:
        msg = f"跳过 {p.name}，按基线余量估算 BAR1 空间不足。{info}"
        print(msg,flush=True)
        (p/"SKIPPED.txt").write_text(msg+"\n")
        return None
    cmd = ["sudo", "env", "BAM_SWARMIO_FAULT_EXIT=1", str(BENCH),
           f"--ctrl={ctrl}", f"--gpu={args.gpu}", "--n_ctrls=1", "--blk_size=64",
           f"--threads={threads}", f"--reqs={reqs}", f"--pages={pages}", f"--num_blks={blocks}",
           f"--page_size={size}", f"--num_queues={queues}", "--queue_depth=512",
           "--random=true", "--access_type=0"]
    before = PROC.read_text()
    require(int(fields(before.splitlines()[0])["valid_bytes"]) == valid, "有效前缀发生变化。")
    (p/"before.txt").write_text(before)
    (p/"command.txt").write_text(shlex.join(cmd)+"\n")
    print(p, flush=True)
    with (p/"bam.log").open("w") as f:
        rc = subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT).returncode
    after = PROC.read_text()
    (p/"after.txt").write_text(after)
    require(rc == 0, f"BaM 退出码 {rc}，请检查 {p}/bam.log 和 dmesg。")
    n = threads * reqs
    us, rate, extra = benchmark_result(p/"bam.log", "author", queues, 512, n)
    s, mode = counters(before, after, n, size, extra)
    print(f"主读 {n}，额外读 {extra}，{rate/1e6:.4f} MIOPS，统计方式 {mode}，{s}", flush=True)
    config = {}
    for line in after.splitlines():
        if line.startswith(("model_type=", "mapping_mode=", "num_channels=", "nand_read_ns=",
                            "enable_page_coalescing=", "ftl_timing_engine=", "channel_schedule_policy=",
                            "enable_dram_cache=", "enable_l2p_cache=", "enable_dram_timing=",
                            "stats_sample_rate=", "pending=")):
            config.update(fields(line))
    return dict(io_bytes=size, threads=threads, qps=queues, repeat=iteration, working_bytes=blocks*size,
                main_ops=n, extra=extra, elapsed_us=us, main_miops=rate/1e6, nvme_miops=(n+extra)/us,
                counter_mode=mode, **config, **s)

def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("action", choices=["diagnose", "check", "bind", "smoke", "hot", "sweep", "probe"])
    cli.add_argument("--kernel-log", action="store_true", help="用 sudo dmesg 保存过滤后的内核日志")
    cli.add_argument("--require-dsa", action="store_true", help="仅在 Dispatcher 和 Worker 均启用 DMA 时继续绑定或测试")
    cli.add_argument("--working-mib", type=int, default=128, help="随机读工作集上限，自动受 valid_bytes 限制")
    cli.add_argument("--gpu", type=int, default=0)
    cli.add_argument("--qps", type=int, default=64, choices=[8,16,32,64,128,256], help="sweep / probe")
    cli.add_argument("--repeat", type=int, default=3, help="sweep only")
    args = cli.parse_args()
    require(args.gpu >= 0 and args.repeat > 0 and args.working_mib > 0, "GPU 编号或重复次数无效。")
    folder = ROOT / "results/readftl-s6" / (datetime.now().strftime("%Y%m%d-%H%M%S-%f")+"-"+args.action)
    if args.action == "diagnose":
        print(folder, flush=True)
        snapshot(folder, args)
        return
    driver, valid = status()
    if args.require_dsa:
        print("\n".join(dsa_info(runtime())), flush=True)
        require_dma(runtime())
    ctrl = find_ctrl()
    if not ctrl:
        require(driver in ("unbound", "nvme"), "控制器已有其他驱动，停止操作。")
        unbound_check()
        if args.action == "check":
            print("设备尚未接管，确认虚拟盘未挂载且无其他使用者后执行 bind。")
            return
        require(args.action == "bind", "尚未绑定 BaM，请先完成 bind。")
        subprocess.run(["bash", "scripts/load_bam.sh", DEVICE.name], check=True)
        subprocess.run(["udevadm", "settle", "--timeout=10"], check=True)
        ctrl = find_ctrl()
        require(ctrl, "未找到对应的字符设备，请检查 dmesg。")
    print(f"{DEVICE.name} -> {ctrl}")
    if args.action in ("check", "bind"):
        return
    require(subprocess.run(["pgrep","-x","nvm-block-bench"], stdout=subprocess.DEVNULL).returncode == 1,
            "请先确认没有其他 nvm-block-bench 进程。")
    print(folder, flush=True)
    args.bdf = snapshot(folder, args)
    require(args.bdf, "缺少 GPU BAR1 信息，请先检查 nvidia-smi 和 CUDA。")
    if args.action == "smoke":
        points = [(s,64,8,8) for s in (512,4096)]
    elif args.action == "hot":
        points = [(512,64,1,256)]
    elif args.action == "probe":
        points = [(size,8192,args.qps,16) for size in (512,4096)]
    else:
        points = [(s,t,args.qps,128) for s in (512,4096) for t in (4096,16384,65536)]
    with (folder/"summary.csv").open("w",newline="") as f:
        writer = None
        for point in points:
            rates = []
            for i in range(1,1+(args.repeat if args.action == "sweep" else 1)):
                row = run_one(folder, args, ctrl, valid, *point, i)
                if row is None:
                    break
                if writer is None:
                    writer = csv.DictWriter(f, fieldnames=list(row))
                    writer.writeheader()
                writer.writerow(row)
                f.flush()
                rates.append(row["main_miops"])
            if rates:
                print(f"{point[0]} B, {point[1]} threads, {point[2]} QP, 中位数 {statistics.median(rates):.4f} MIOPS")
        require(writer is not None, "本轮没有成功样本。")
    print("完成", folder/"summary.csv")

if __name__ == "__main__":
    try:
        main()
    except (OSError, KeyError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        sys.exit(f"停止运行，{exc}")
