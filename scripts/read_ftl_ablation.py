#!/usr/bin/env python3
"""从实验机配置生成只读 FTL 消融对照组。只写新文件，不操作设备。"""
import argparse
import configparser
from pathlib import Path


def variants():
    # Keep a materialized table across all comparisons, even with the cache off.
    base = dict(mapping_mode="table", ftl_timing_engine="event_driven",
                channel_schedule_policy="fcfs", enable_channel_backfill="0",
                enable_pending_merge="0", enable_output_coalescing="0",
                page_buffer_slots="1", enable_nand_pipeline="0", nand_command_ns="0",
                enable_dram_cache="0", enable_l2p_cache="0", enable_dram_fill_merge="0",
                enable_dram_timing="0", enable_dram_contention="0",
                ftl_metadata_backend="system_ram", event_engine="global",
                event_channel_assignment="static", event_workers="0",
                enable_single_page_fastpath="0", enable_event_batch="0",
                event_batch_size="128", enable_pcie_batch="0",
                event_pcie_batch_size="32", event_profile="0")
    ready = dict(channel_schedule_policy="ready_first")
    backfill = dict(ready, enable_channel_backfill="1")
    slots = dict(page_buffer_slots="2")
    pipeline = dict(slots, enable_nand_pipeline="1")
    pending = dict(enable_pending_merge="1")
    output = dict(enable_output_coalescing="1")
    stage2 = {**backfill, **pipeline, **pending, **output}
    data = dict(enable_dram_cache="1")
    mapping = dict(enable_l2p_cache="1")
    both = {**data, **mapping}
    merge = dict(both, enable_dram_fill_merge="1")
    timing = dict(both, enable_dram_timing="1")
    contention = dict(timing, enable_dram_contention="1")
    fastpath = dict(enable_single_page_fastpath="1")
    batch = dict(enable_event_batch="1")
    pcie_batch = dict(enable_pcie_batch="1")
    local1 = dict(event_engine="channel_local", event_workers="1")
    local4 = dict(event_engine="channel_local", event_workers="4")
    groups = {
        "legacy": dict(ftl_timing_engine="legacy"), "event": {},
        "ready": ready, "backfill": backfill, "slots": slots, "pipeline": pipeline,
        "pending": pending, "output": output, "stage2": stage2,
        "data": data, "mapping": mapping, "both": both, "fill_merge": merge,
        "dram_timing": timing, "dram_contention": contention,
        "combined": {**stage2, **merge, **contention},
        "fastpath": fastpath, "event_batch": batch, "pcie_batch": pcie_batch,
        "local1": local1, "local4": local4,
        "local1_stage2": {**local1, **stage2},
        "local4_stage2": {**local4, **stage2},
        "local4_fastpath": {**local4, **fastpath},
        "local4_batch": {**local4, **batch},
        "local4_pcie_batch": {**local4, **pcie_batch},
        "local4_all": {**local4, **fastpath, **batch, **pcie_batch,
                        **stage2},
    }
    for name, changes in groups.items():
        yield name, {**base, **changes}


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--base", type=Path, required=True, help="已核对的 read_ftl 配置")
    cli.add_argument("--out", type=Path, required=True, help="新目录，已有目录会被拒绝")
    args = cli.parse_args()
    config = configparser.ConfigParser(interpolation=None)
    try:
        with args.base.open(encoding="utf-8") as src:
            config.read_file(src)
        if config.get("load", "model_type", fallback="") != "read_ftl" or "build" not in config:
            cli.error("需要含 [build] 和 [load] 的 read_ftl 配置")
        if config["load"].get("preload") == "pattern":
            print("注意，继承了 preload=pattern，实际加载时将覆盖指定数据区。")
        args.out.mkdir(parents=True, exist_ok=False)
        for name, changes in variants():
            config["load"].update(changes)
            path = args.out / f"{name}.conf"
            with path.open("x", encoding="utf-8") as out:
                config.write(out, space_around_delimiters=False)
            print(path)
    except (OSError, configparser.Error) as error:
        cli.error(str(error))


if __name__ == "__main__":
    main()
