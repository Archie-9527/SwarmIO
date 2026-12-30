#!/bin/bash

set -e

script_dir=$(dirname $(realpath $0))
cd "${script_dir}/.."
# Only used by the isolated branch runner, which rewrites modprobe to insmod.
module_path="${script_dir}/../swarmio.ko"

usage()     {
    echo "Usage: $0 [OPTIONS]"
    echo ""
    echo "Options:"
    echo "  -i, --input-config FILE        Read options from config file"
    echo "  --model-type NAME              simple (default) or read_ftl, overrides config"
    echo "  -L, --target-latency NUM       Target latency in nsec (default: 25000)"
    echo "  -T, --target-miops NUM         Target MIOPS (default: 2.5)"
    echo "  -l, --block-size NUM           I/O block size (default: 4096)"
    echo "  -m, --num-sched-insts NUM      Number of scheduling instances (default: 1)"
    echo "  -u, --unload                   Unload module"
    echo "  --prepare-unload              Stop and drain I/O, then keep the module loaded"
    echo "  --memmap-start NUM             Reserved mem start address (default: 132G)"
    echo "  --memmap-size NUM              Reserved mem size (default: 124G)"
    echo "  --num-service-units NUM        Number of service units (default: 1)"
    echo "  --num-workers-per-service-unit NUM Number of workers in each service unit (default: 4)"
    echo "  --cpus NUM                     CPU list (default: 48-95)"
    echo "  --use-disp-dma                 Use dispatcher DMA"
    echo "  --use-worker-dma               Use worker DMA"
    echo "  --dsa-num-devs NUM             Number of DSA devices (default: 1)"
    echo "  --dsa-num-grps-per-dev NUM     Number of DSA groups per device (default: 4)"
    echo "  --dsa-num-wqs-per-grp NUM      Number of DSA WQs per group (default: 2)"
    echo "  --dsa-num-engs-per-grp NUM     Number of DSA engines per group (default: 1)"
    echo "  --dsa-wq-sizes LIST            DSA WQ sizes list (default: 16,16)"
    echo "  --dsa-wq-priorities LIST       DSA WQ priorities list (default: 1,1)"
    echo "  --dma-batch-size NUM           DMA batch size (default: 32)"
    echo "  --num-dma-descs-per-worker     NUM Number of DMA descriptors per worker (default: 2)"
    echo "  -h, --help                     Display this help message"
    exit 1
}

OPTIONS="i:L:T:l:m:uh"
LONGOPTS="input-config:,model-type:,target-latency:,target-miops:,unload,prepare-unload,\
memmap-start:,memmap-size:,num-service-units:,num-workers-per-service-unit:,cpus:,use-disp-dma,use-worker-dma,\
dsa-num-devs:,dsa-num-grps-per-dev:,dsa-num-wqs-per-grp:,dsa-num-engs-per-grp:,\
dsa-wq-sizes:,dsa-wq-priorities:,dma-batch-size:,num-dma-descs-per-worker:,help,\
block-size:,num-sched-insts:"

PARSED_ARGS=$(getopt -o $OPTIONS --long "$LONGOPTS" --name "$0" -- "$@")
if [[ $? -ne 0 ]]; then exit 1; fi
eval set -- "$PARSED_ARGS"

model_type=simple
model_override=
ftl_args=()
target_latency=25000
target_miops=2.5
memmap_start=132G
memmap_size=124G
block_size=4096
num_sched_insts=1
num_service_units=1
num_workers_per_service_unit=4
cpus="48-95"
use_disp_dma=0
use_worker_dma=0
dsa_num_devs=1
dsa_num_grps_per_dev=4
dsa_num_wqs_per_grp=2
dsa_num_engs_per_grp=1
dsa_wq_sizes="16,16"
dsa_wq_priorities="1,1"
dma_batch_size=32
num_dma_descs_per_worker=2
unload=0
prepare_unload=0

parse_config() {
    local config_file=$1
    local section_match=false

    if [[ ! -f "$config_file" ]]; then
        echo "Error: '$config_file' not found." >&2
        exit 1
    fi

    echo "--> Loading config from $config_file"

    while IFS='=' read -r k v || [[ -n $k ]]; do
        [[ -z "$k" || "$k" =~ ^# ]] && continue
        k=$(echo "$k" | xargs); v=$(echo "$v" | xargs)

        if [[ "$k" =~ ^\[(.*)\]$ ]]; then
            [[ "${BASH_REMATCH[1]}" == "load" ]] && section_match=true || section_match=false
            continue
        fi

        if $section_match; then
            case "$k" in
                model_type)           model_type="$v" ;;
                mapping_policy|mapping_mode|mapping_seed|stats_sample_rate|nand_output_granularity_bytes|\
                preload|valid_bytes|num_channels|luns_per_channel|planes_per_lun|\
                blocks_per_plane|flash_pages_per_block|logical_page_bytes|flash_page_bytes|\
                nand_read_ns|controller_and_mapping_ns|channel_bytes_per_sec|pcie_bytes_per_sec|\
                ftl_timing_engine|channel_schedule_policy|enable_channel_backfill|\
                enable_pending_merge|enable_output_coalescing|enable_nand_pipeline|\
                page_buffer_slots|nand_command_ns|event_pool_entries|\
                event_parallel_channels|event_pool_backpressure|event_measure_runtime|\
                event_engine|event_channel_assignment|event_workers|\
                enable_single_page_fastpath|enable_event_batch|event_batch_size|\
                enable_pcie_batch|event_pcie_batch_size|event_profile|\
                completion_mode|bulk_reclaim|lookup_ordered_append|\
                local_accounting|generation_fast_poll|pcie_cross_ready_batch|\
                direct_retry_filter|direct_batch_size|coordinator_batch_limit|coordinator_max_wait_ns|event_active_poll|\
                enable_owner_lookup_flush|\
                enable_direct_channel_dispatch|\
                enable_dedicated_nand_workers|nand_workers|\
                enable_dedicated_coordinator|\
                dispatcher_cpus|dma_worker_cpus|nand_worker_cpus|coordinator_cpu|\
                enable_dram_cache|dram_cache_capacity_mb|dram_cache_line_bytes|\
                dram_cache_ways|dram_cache_policy|dram_cache_fill_policy|\
                dram_cache_hit_ns|enable_dram_fill_merge|enable_l2p_cache|\
                l2p_cache_capacity_kb|l2p_cache_line_bytes|l2p_cache_ways|\
                l2p_cache_policy|l2p_miss_model|l2p_cache_hit_ns|\
                l2p_cache_miss_penalty_ns|enable_dram_timing|enable_dram_contention|\
                dram_read_latency_ns|dram_write_latency_ns|dram_bandwidth_bytes_per_sec|\
                ftl_metadata_backend|\
                enable_page_coalescing|enable_page_buffer|enable_inflight_merge)
                    ftl_args+=("$k=$v") ;;
                target_latency)       target_latency="$v" ;;
                target_miops)         target_miops="$v" ;;
                block_size)           block_size="$v" ;;
                num_sched_insts)       num_sched_insts="$v" ;;
                memmap_start)         memmap_start="$v" ;;
                memmap_size)          memmap_size="$v" ;;
                num_service_units)       num_service_units="$v" ;;
                num_workers_per_service_unit) num_workers_per_service_unit="$v" ;;
                cpus)                 cpus="$v" ;;
                use_disp_dma)         [[ $v -eq 1 ]] && use_disp_dma=1 || use_disp_dma=0 ;;
                use_worker_dma)       [[ $v -eq 1 ]] && use_worker_dma=1 || use_worker_dma=0 ;;
                dsa_num_devs)          dsa_num_devs="$v" ;;
                dsa_num_grps_per_dev)  dsa_num_grps_per_dev="$v" ;;
                dsa_num_wqs_per_grp)   dsa_num_wqs_per_grp="$v" ;;
                dsa_num_engs_per_grp)  dsa_num_engs_per_grp="$v" ;;
                dsa_wq_sizes)         dsa_wq_sizes="$v" ;;
                dsa_wq_priorities)    dsa_wq_priorities="$v" ;;
                dma_batch_size)       dma_batch_size="$v" ;;
                num_dma_descs_per_worker) num_dma_descs_per_worker="$v" ;;
                unload)               [[ $v -eq 1 ]] && unload=1 || unload=0 ;;
            esac
        fi
    done < "$config_file"
}

while true; do
    case "$1" in
        --model-type)             model_override="$2"; shift 2 ;;
        -i|--input-config)        parse_config "$2"; shift 2 ;;
        -L|--target-latency)      target_latency="$2"; shift 2 ;;
        -l|--block-size)          block_size="$2"; shift 2 ;;
        -m|--num-sched-insts)      num_sched_insts="$2"; shift 2 ;;
        -T|--target-miops)        target_miops="$2"; shift 2 ;;
        -u|--unload)              unload=1; shift ;;
        --prepare-unload)         prepare_unload=1; shift ;;
        --memmap-start)           memmap_start="$2"; shift 2 ;;
        --memmap-size)            memmap_size="$2"; shift 2 ;;
        --num-service-units)         num_service_units="$2"; shift 2 ;;
        --num-workers-per-service-unit) num_workers_per_service_unit="$2"; shift 2 ;;
        --cpus)                   cpus="$2"; shift 2 ;;
        --use-disp-dma)           use_disp_dma=1; shift ;;
        --use-worker-dma)         use_worker_dma=1; shift ;;
        --dsa-num-devs)           dsa_num_devs="$2"; shift 2 ;;
        --dsa-num-grps-per-dev)   dsa_num_grps_per_dev="$2"; shift 2 ;;
        --dsa-num-wqs-per-grp)    dsa_num_wqs_per_grp="$2"; shift 2 ;;
        --dsa-num-engs-per-grp)   dsa_num_engs_per_grp="$2"; shift 2 ;;
        --dsa-wq-sizes)           dsa_wq_sizes="$2"; shift 2 ;;
        --dsa-wq-priorities)      dsa_wq_priorities="$2"; shift 2 ;;
        --dma-batch-size)         dma_batch_size="$2"; shift 2 ;;
        --num-dma-descs-per-worker) num_dma_descs_per_worker="$2"; shift 2 ;;
        -h|--help)                usage ;;

        --) shift; break ;;
        *) echo "Error: Internal error"; exit 1 ;;
    esac
done

if (( unload || prepare_unload )); then
    unload_param=/sys/module/swarmio/parameters/prepare_unload
    if [[ -d /sys/module/swarmio ]]; then
        if [[ ! -e "$unload_param" ]]; then
            echo "Loaded swarmio has no prepare_unload interface. Verify the module version." >&2
            exit 1
        fi
        echo "Stopping and draining SwarmIO I/O..."
        printf '1\n' | sudo tee "$unload_param" > /dev/null
    fi
fi

if (( unload )); then
    echo "Unloading swarmio..."
    sudo modprobe -r swarmio
    exit 0
fi
if (( prepare_unload )); then
    exit 0
fi

model_type="${model_override:-$model_type}"
case "$model_type" in
    read_ftl)
        model_args=(model_type=read_ftl "${ftl_args[@]}")
        ;;
    simple|simple_timing_model)
        if (( num_sched_insts <= 0 || (num_sched_insts & (num_sched_insts - 1)) != 0 )); then
            echo "Error: num-sched-insts ($num_sched_insts) must be a power of 2." >&2
            exit 1
        fi

        read_sched_delay=$(awk "BEGIN {printf \"%d\", ((1000 / $target_miops * $num_sched_insts))}")
        write_sched_delay=$read_sched_delay
        read_min_delay=$(awk "BEGIN {printf \"%d\", $target_latency - $read_sched_delay}")
        write_min_delay=$read_min_delay
        io_unit_shift=$(echo "l($block_size)/l(2)" | bc -l | xargs printf "%.0f")

        model_args=(model_type=simple num_sched_insts="$num_sched_insts" io_unit_shift="$io_unit_shift"
                    read_min_delay="$read_min_delay" write_min_delay="$write_min_delay"
                    read_sched_delay="$read_sched_delay" write_sched_delay="$write_sched_delay")
        ;;
    *) echo "Unknown model_type: $model_type" >&2; exit 1 ;;
esac

if [[ -d /sys/module/swarmio ]]; then
    echo "SwarmIO is already loaded. Drain I/O and unload it before changing the model or configuration." >&2
    exit 1
fi

if ! modinfo swarmio > /dev/null 2>&1; then
    echo "Error: swarmio module is not registered in kernel. Make install first."
    exit 1
fi

set -x

sudo modprobe swarmio \
    memmap_start="$memmap_start" \
    memmap_size="$memmap_size" \
    "${model_args[@]}" \
    num_service_units="$num_service_units" \
    num_workers_per_service_unit="$num_workers_per_service_unit" \
    cpus="$cpus" \
    disp_using_dma="$use_disp_dma" \
    worker_using_dma="$use_worker_dma" \
    dsa_num_devs="$dsa_num_devs" \
    dsa_num_grps_per_dev="$dsa_num_grps_per_dev" \
    dsa_num_wqs_per_grp="$dsa_num_wqs_per_grp" \
    dsa_num_engs_per_grp="$dsa_num_engs_per_grp" \
    dsa_wq_sizes="$dsa_wq_sizes" \
    dsa_wq_priorities="$dsa_wq_priorities" \
    num_dma_descs_per_worker="$num_dma_descs_per_worker" \
    dma_batch_size="$dma_batch_size"

set +x
