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
                event_pcie_batch_size="32", event_profile="0",
                completion_mode="shared_sort", bulk_reclaim="0",
                lookup_ordered_append="0", local_accounting="0",
                generation_fast_poll="0", pcie_cross_ready_batch="0",
                enable_owner_lookup_flush="0",
                enable_direct_channel_dispatch="0",
                enable_dedicated_nand_workers="0", nand_workers="0",
                enable_dedicated_coordinator="0")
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
    local4_all = {**local4, **fastpath, **batch, **pcie_batch, **stage2}
    private_sort = dict(completion_mode="private_sort")
    private_merge = dict(completion_mode="private_merge")
    bulk_reclaim = dict(bulk_reclaim="1")
    lookup_ordered = dict(lookup_ordered_append="1")
    local_accounting = dict(local_accounting="1")
    fast_poll = dict(generation_fast_poll="1")
    pcie_cross = dict(pcie_cross_ready_batch="1")
    owner_flush = dict(enable_owner_lookup_flush="1")
    direct = dict(enable_direct_channel_dispatch="1")
    nand4 = dict(enable_dedicated_nand_workers="1", nand_workers="4")
    nand8 = dict(enable_dedicated_nand_workers="1", nand_workers="8",
                 event_workers="8")
    coord = dict(enable_dedicated_coordinator="1")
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
        "local4_all": local4_all,
        "local4_opt3_private_sort": {**local4_all, **private_sort},
        "local4_opt3_private_merge": {**local4_all, **private_merge},
        "local4_opt3_bulk_reclaim": {**local4_all, **bulk_reclaim},
        "local4_opt3_lookup_ordered": {**local4_all, **lookup_ordered},
        "local4_opt3_local_accounting": {**local4_all, **local_accounting},
        "local4_opt3_fast_poll": {**local4_all, **fast_poll},
        "local4_opt3_pcie_cross": {**local4_all, **pcie_cross},
        "local4_opt3_all": {**local4_all, **private_merge, **bulk_reclaim,
                            **lookup_ordered, **local_accounting, **fast_poll,
                            **pcie_cross},
        "local4_opt4_owner_flush": {**local4_all, **private_merge,
                                    **bulk_reclaim, **lookup_ordered,
                                    **local_accounting, **fast_poll,
                                    **pcie_cross, **owner_flush},
        "local4_opt4_direct": {**local4_all, **private_merge,
                               **bulk_reclaim, **lookup_ordered,
                               **local_accounting, **fast_poll,
                               **pcie_cross, **owner_flush, **direct},
        "local4_opt4_c": {**local4_all, **private_merge, **bulk_reclaim,
                          **lookup_ordered, **local_accounting, **fast_poll,
                          **pcie_cross, **owner_flush, **direct, **coord},
        "local4_opt4_n4": {**local4_all, **private_merge, **bulk_reclaim,
                           **lookup_ordered, **local_accounting, **fast_poll,
                           **pcie_cross, **owner_flush, **direct, **nand4},
        "local4_opt4_n4_c": {**local4_all, **private_merge, **bulk_reclaim,
                             **lookup_ordered, **local_accounting,
                             **fast_poll, **pcie_cross, **owner_flush,
                             **direct, **nand4, **coord},
        "local4_opt4_n8_c": {**local4_all, **private_merge, **bulk_reclaim,
                             **lookup_ordered, **local_accounting,
                             **fast_poll, **pcie_cross, **owner_flush,
                             **direct, **nand8, **coord},
        "local4_opt4_n8_incoming": {**local4_all, **private_merge,
                                    **bulk_reclaim, **lookup_ordered,
                                    **local_accounting, **fast_poll,
                                    **pcie_cross, **owner_flush, **nand8,
                                    **coord},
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
