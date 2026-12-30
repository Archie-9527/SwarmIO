// SPDX-License-Identifier: GPL-2.0-only
#include <linux/ktime.h>
#include <linux/moduleparam.h>
#include <linux/seq_file.h>
#include "read_ftl.h"
#include "model.h"
#include "profile.h"
#include "event.h"
#include "dispatcher.h"
#include "nvmev/nvme_vdev.h"

static char model_type[24] = "simple";
static char mapping_policy[16] = "striped";
static char mapping_mode[16] = "auto";
static bool table_mapping;
static unsigned int stats_sample_rate;
static char preload[16] = "existing";
static unsigned long long valid_bytes;
module_param_string(model_type, model_type, sizeof(model_type), 0444);
module_param_string(mapping_policy, mapping_policy, sizeof(mapping_policy), 0444);
module_param_string(mapping_mode, mapping_mode, sizeof(mapping_mode), 0444);
module_param_string(preload, preload, sizeof(preload), 0444);
module_param(valid_bytes, ullong, 0444);
module_param(stats_sample_rate, uint, 0444);
MODULE_PARM_DESC(stats_sample_rate, "Sample one in N reads and batches (requires profile_req, 0 disables)");
MODULE_PARM_DESC(mapping_seed, "Seed for random LPN placement");
MODULE_PARM_DESC(nand_output_granularity_bytes, "Minimum aligned channel output in bytes");
MODULE_PARM_DESC(model_type, "simple (default) or read_ftl");
MODULE_PARM_DESC(mapping_policy, "striped/channel_first, lun_first, plane_first, random, legacy table");
MODULE_PARM_DESC(mapping_mode, "auto, arithmetic, table");
MODULE_PARM_DESC(preload, "existing or pattern (overwrite valid range)");
MODULE_PARM_DESC(valid_bytes, "Prepared prefix in bytes, 0 means full namespace");

static struct rftl_geometry geometry = {
	.num_channels = 8, .luns_per_channel = 8, .planes_per_lun = 2,
	.blocks_per_plane = 40, .flash_pages_per_block = 256,
	.mapping_seed = 42, .nand_output_granularity_bytes = RFTL_SECTOR,
	.logical_page_bytes = 4096, .flash_page_bytes = 16384,
	.nand_read_ns = 4000, .controller_and_mapping_ns = 500,
	.channel_bytes_per_sec = 2048000000ULL, .pcie_bytes_per_sec = 64000000000ULL,
	.enable_page_coalescing = true, .enable_page_buffer = true,
	.enable_inflight_merge = true,
};

#define GEOMETRY_PARAM(field, type) module_param_named(field, geometry.field, type, 0444)
GEOMETRY_PARAM(mapping_seed, uint);
GEOMETRY_PARAM(nand_output_granularity_bytes, uint);
GEOMETRY_PARAM(num_channels, uint);
GEOMETRY_PARAM(luns_per_channel, uint);
GEOMETRY_PARAM(planes_per_lun, uint);
GEOMETRY_PARAM(blocks_per_plane, uint);
GEOMETRY_PARAM(flash_pages_per_block, uint);
GEOMETRY_PARAM(logical_page_bytes, uint);
GEOMETRY_PARAM(flash_page_bytes, uint);
GEOMETRY_PARAM(nand_read_ns, uint);
GEOMETRY_PARAM(controller_and_mapping_ns, uint);
GEOMETRY_PARAM(channel_bytes_per_sec, ullong);
GEOMETRY_PARAM(pcie_bytes_per_sec, ullong);
GEOMETRY_PARAM(enable_page_coalescing, bool);
GEOMETRY_PARAM(enable_page_buffer, bool);
GEOMETRY_PARAM(enable_inflight_merge, bool);

static struct rftl_options options = RFTL_OPTIONS_DEFAULT;
#define EVENT_STRING(key, value) \
	static char key[24] = value; \
	module_param_string(key, key, sizeof(key), 0444)
#define EVENT_PARAM(field, type) module_param_named(field, options.field, type, 0444)
EVENT_STRING(ftl_timing_engine, "legacy");
EVENT_STRING(channel_schedule_policy, "fcfs");
EVENT_STRING(dram_cache_policy, "lru");
EVENT_STRING(dram_cache_fill_policy, "sector");
EVENT_STRING(l2p_cache_policy, "lru");
EVENT_STRING(l2p_miss_model, "fixed");
EVENT_STRING(ftl_metadata_backend, "system_ram");
EVENT_STRING(event_engine, "global");
EVENT_STRING(event_channel_assignment, "static");
EVENT_STRING(completion_mode, "shared_sort");
EVENT_PARAM(enable_channel_backfill, bool);
EVENT_PARAM(enable_pending_merge, bool);
EVENT_PARAM(enable_output_coalescing, bool);
EVENT_PARAM(enable_nand_pipeline, bool);
EVENT_PARAM(page_buffer_slots, uint);
EVENT_PARAM(nand_command_ns, uint);
EVENT_PARAM(event_pool_entries, uint);
module_param_named(event_parallel_channels, options.parallel_channels, bool, 0444);
module_param_named(event_pool_backpressure, options.pool_backpressure, bool, 0444);
module_param_named(event_measure_runtime, options.measure_runtime, bool, 0444);
module_param_named(enable_single_page_fastpath, options.single_page_fastpath, bool, 0444);
module_param_named(enable_event_batch, options.event_batch, bool, 0444);
module_param_named(event_batch_size, options.event_batch_size, uint, 0444);
module_param_named(enable_pcie_batch, options.pcie_batch, bool, 0444);
module_param_named(event_pcie_batch_size, options.pcie_batch_size, uint, 0444);
module_param_named(event_profile, options.profile_events, bool, 0444);
module_param_named(event_workers, options.worker_count, uint, 0444);
module_param_named(bulk_reclaim, options.bulk_reclaim, bool, 0444);
module_param_named(lookup_ordered_append, options.lookup_ordered_append, bool, 0444);
module_param_named(local_accounting, options.local_accounting, bool, 0444);
module_param_named(generation_fast_poll, options.generation_fast_poll, bool, 0444);
module_param_named(pcie_cross_ready_batch, options.pcie_cross_ready_batch, bool, 0444);
module_param_named(enable_owner_lookup_flush, options.owner_lookup_flush, bool, 0444);
module_param_named(enable_direct_channel_dispatch, options.direct_channel_dispatch, bool, 0444);
module_param_named(enable_dedicated_nand_workers, options.dedicated_nand_workers, bool, 0444);
module_param_named(nand_workers, options.nand_workers, uint, 0444);
module_param_named(enable_dedicated_coordinator, options.dedicated_coordinator, bool, 0444);
EVENT_PARAM(direct_batch_size, uint);
EVENT_PARAM(coordinator_batch_limit, uint);
EVENT_PARAM(coordinator_max_wait_ns, uint);
EVENT_PARAM(event_active_poll, bool);
EVENT_PARAM(direct_retry_filter, bool);
EVENT_PARAM(enable_dram_cache, bool);
EVENT_PARAM(dram_cache_capacity_mb, uint);
EVENT_PARAM(dram_cache_line_bytes, uint);
EVENT_PARAM(dram_cache_ways, uint);
EVENT_PARAM(dram_cache_hit_ns, uint);
EVENT_PARAM(enable_dram_fill_merge, bool);
EVENT_PARAM(enable_l2p_cache, bool);
EVENT_PARAM(l2p_cache_capacity_kb, uint);
EVENT_PARAM(l2p_cache_line_bytes, uint);
EVENT_PARAM(l2p_cache_ways, uint);
EVENT_PARAM(l2p_cache_hit_ns, uint);
EVENT_PARAM(l2p_cache_miss_penalty_ns, uint);
EVENT_PARAM(enable_dram_timing, bool);
EVENT_PARAM(enable_dram_contention, bool);
EVENT_PARAM(dram_read_latency_ns, uint);
EVENT_PARAM(dram_write_latency_ns, uint);
EVENT_PARAM(dram_bandwidth_bytes_per_sec, ullong);

static int parse_replace(const char *name, enum rftl_replace *policy)
{
	if (!strcmp(name, "lru"))
		*policy = RFTL_LRU;
	else if (!strcmp(name, "fifo"))
		*policy = RFTL_FIFO;
	else if (!strcmp(name, "random"))
		*policy = RFTL_RANDOM_WAY;
	else
		return -EINVAL;
	return 0;
}

static int parse_event_options(void)
{
	options.event_driven = !strcmp(ftl_timing_engine, "event_driven");
	options.channel_local = !strcmp(event_engine, "channel_local");
	options.ready_first = !strcmp(channel_schedule_policy, "ready_first");
	options.reserved = !strcmp(ftl_metadata_backend, "reserved_memory");
	if ((!options.event_driven && strcmp(ftl_timing_engine, "legacy")) ||
	    (strcmp(event_engine, "global") && strcmp(event_engine, "channel_local")) ||
	    strcmp(event_channel_assignment, "static") ||
	    (!options.ready_first && strcmp(channel_schedule_policy, "fcfs")) ||
	    (!options.reserved && strcmp(ftl_metadata_backend, "system_ram")) ||
	    strcmp(l2p_miss_model, "fixed") ||
	    parse_replace(dram_cache_policy, &options.data_policy) ||
	    parse_replace(l2p_cache_policy, &options.map_policy))
		return -EINVAL;
	if (!strcmp(dram_cache_fill_policy, "sector"))
		options.fill = RFTL_SECTORS;
	else if (!strcmp(dram_cache_fill_policy, "logical_page"))
		options.fill = RFTL_LOGICAL;
	else if (!strcmp(dram_cache_fill_policy, "physical_page"))
		options.fill = RFTL_PHYSICAL;
	else
		return -EINVAL;
	if (!strcmp(completion_mode, "shared_sort"))
		options.completion_mode = RFTL_COMPLETION_SHARED_SORT;
	else if (!strcmp(completion_mode, "private_sort"))
		options.completion_mode = RFTL_COMPLETION_PRIVATE_SORT;
	else if (!strcmp(completion_mode, "private_merge"))
		options.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	else
		return -EINVAL;
	return 0;
}

int read_ftl_configure(struct swarmio_cfg *cfg, bool *enabled)
{
	*enabled = false;
	if (!strcmp(model_type, "simple") || !strcmp(model_type, "simple_timing_model"))
		return 0;
	if (strcmp(model_type, "read_ftl") || parse_event_options() ||
	    rftl_parse_mapping(mapping_policy, mapping_mode, &geometry.layout, &table_mapping) ||
	    (strcmp(preload, "existing") && strcmp(preload, "pattern")))
		return -EINVAL;
#ifndef CONFIG_SWARMIO_PROFILE_REQ
	if (stats_sample_rate) {
		SWARMIO_ERROR("stats_sample_rate requires a profile_req=1 build\n");
		return -EINVAL;
	}
#endif
#ifdef CONFIG_SWARMIO_WORKER_SKIP_IO
	SWARMIO_ERROR("read_ftl requires skip_io=0\n");
	return -EINVAL;
#endif
	*enabled = true;
	cfg->num_sched_insts = geometry.num_channels;
	return 0;
}

static u16 read_status(const struct read_ftl *ftl, const struct nvme_command *cmd)
{
	u32 nsid = le32_to_cpu(cmd->common.nsid);

	if (nsid != 1 && !(cmd->common.opcode == nvme_cmd_flush && nsid == U32_MAX))
		return NVME_SC_INVALID_NS | NVME_SC_DNR;

	switch (cmd->common.opcode) {
	case nvme_cmd_flush:
		return NVME_SC_SUCCESS;
	case nvme_cmd_write:
	case nvme_cmd_write_zeroes:
	case nvme_cmd_write_uncor:
	case nvme_cmd_dsm:
		return NVME_SC_NS_WRITE_PROTECTED | NVME_SC_DNR;
	case nvme_cmd_read:
		if (cmd->common.flags & (NVME_CMD_FUSE_FIRST | NVME_CMD_FUSE_SECOND |
					 NVME_CMD_SGL_ALL))
			return NVME_SC_INVALID_FIELD | NVME_SC_DNR;
		switch (rftl_validate(ftl, le64_to_cpu(cmd->rw.slba),
				     (le16_to_cpu(cmd->rw.length) + 1) * LBA_SIZE)) {
		case RFTL_OK:
			return NVME_SC_SUCCESS;
		case RFTL_RANGE:
			return NVME_SC_LBA_RANGE | NVME_SC_DNR;
		case RFTL_UNWRITTEN:
			return NVME_SC_UNWRITTEN_BLOCK | NVME_SC_DNR;
		default:
			return NVME_SC_INVALID_FIELD | NVME_SC_DNR;
		}
	default:
		return NVME_SC_INVALID_OPCODE | NVME_SC_DNR;
	}
}

/* Results live in the SQ slots, never in a worker queue that might be full. */
static void schedule_reads(struct read_ftl *ftl, u32 id, struct nvme_command *cmds,
			   int count, u64 arrival, u64 *targets, u16 *statuses)
{
	int i;

	for (i = 0; i < count; i++) {
		struct nvme_command *cmd = &cmds[i];

		statuses[i] = read_status(ftl, cmd);
		if (ftl->engine) {
			/* Preserve arrival until a persistent worker slot is available. */
			targets[i] = arrival;
			continue;
		}
		if (statuses[i] || cmd->common.opcode == nvme_cmd_flush) {
			rftl_finish(ftl, id, arrival);
			targets[i] = arrival;
			continue;
		}
		rftl_add(ftl, id, le64_to_cpu(cmd->rw.slba),
			 (le16_to_cpu(cmd->rw.length) + 1) * LBA_SIZE, arrival, &targets[i]);
	}
	if (!ftl->engine)
		rftl_finish(ftl, id, arrival);
}

static void schedule_profiled(struct read_ftl *ftl, struct swarmio_dispatcher *dispatcher,
			      struct nvme_command *cmds, int count, u64 arrival,
			      u64 *targets, u16 *statuses)
{
#ifdef CONFIG_SWARMIO_PROFILE_REQ
	bool sample = rftl_sample(ftl, &dispatcher->ftl_sample_remaining);
	u64 start = sample ? ktime_get_ns() : 0;
#endif

	schedule_reads(ftl, dispatcher->id, cmds, count, arrival, targets, statuses);
#ifdef CONFIG_SWARMIO_PROFILE_REQ
	if (sample) {
		u64 elapsed = ktime_get_ns() - start;

		spin_lock(&ftl->profile->lock);
		rftl_observe(&ftl->profile->hist[RFTL_BATCH], elapsed);
		spin_unlock(&ftl->profile->lock);
	}
#endif
}

static bool read_single(struct swarmio_nvme_ns *ns, struct nvme_sched_info *info)
{
	u16 status;

	schedule_profiled(ns->ftl, info->dispatcher, info->cmd, 1,
			  info->nsecs_start, &info->nsecs_target, &status);
	info->status = status;
	return true;
}

#ifdef CONFIG_SWARMIO_AGGREGATED_TIMING_UPDATE
static void read_batch(struct swarmio_nvme_ns *ns, struct nvme_command *cmds,
		       u64 arrival,
#ifdef CONFIG_SWARMIO_PROFILE_REQ
		       u64 *starts,
#endif
		       u64 *targets, u16 *statuses, int count,
		       struct swarmio_dispatcher *dispatcher)
{
#ifdef CONFIG_SWARMIO_PROFILE_REQ
	int i;

	for (i = 0; i < count; i++)
		starts[i] = arrival;
#endif
	schedule_profiled(ns->ftl, dispatcher, cmds, count, arrival, targets, statuses);
}
#endif

int read_ftl_init_namespace(struct swarmio_nvme_ns *ns, struct nvme_vdev *dev)
{
	struct read_ftl *ftl = kzalloc(sizeof(*ftl), GFP_KERNEL);
	const struct swarmio_cfg *cfg = &dev->config;
	u64 start = 0, space = 0;
	int ret;

	BUILD_BUG_ON(LBA_SIZE != RFTL_SECTOR || (4096U << MDTS) != RFTL_MAX_IO);
	if (!ftl)
		return -ENOMEM;
	ret = rftl_init(ftl, &geometry, dev->config.storage_size, valid_bytes,
			table_mapping, dev->config.num_service_units);
	if (ret) {
		SWARMIO_ERROR("read_ftl initialization failed (%d), storage=%lu bytes\n",
			      ret, dev->config.storage_size);
		kfree(ftl);
		return ret;
	}
	options.worker_count_requested = options.worker_count;
	if (options.channel_local) {
		if (options.dedicated_nand_workers) {
			u32 limit = geometry.num_channels < 64 ?
					    geometry.num_channels : 64;

			if (!options.nand_workers || options.nand_workers > limit) {
				SWARMIO_ERROR("nand_workers=%u must be 1..%u\n",
					      options.nand_workers, limit);
				rftl_destroy(ftl);
				kfree(ftl);
				return -EINVAL;
			}
			if (options.worker_count &&
			    options.worker_count != options.nand_workers) {
				SWARMIO_ERROR("event_workers=%u must match nand_workers=%u or be 0\n",
					      options.worker_count,
					      options.nand_workers);
				rftl_destroy(ftl);
				kfree(ftl);
				return -EINVAL;
			}
			/* The independent N threads are the actual event owners. */
			options.worker_count = options.nand_workers;
		} else if (options.nand_workers) {
			SWARMIO_ERROR("nand_workers requires enable_dedicated_nand_workers=1\n");
			rftl_destroy(ftl);
			kfree(ftl);
			return -EINVAL;
		} else if (!options.worker_count) {
			options.worker_count = cfg->num_workers;
		}
		if (!options.dedicated_nand_workers &&
		    (!options.worker_count ||
		     options.worker_count > cfg->num_workers)) {
			SWARMIO_ERROR("event_workers=%u is invalid for %u workers\n",
				      options.worker_count, cfg->num_workers);
			rftl_destroy(ftl);
			kfree(ftl);
			return -EINVAL;
		}
	}
	if (!options.channel_local &&
	    (cpumask_weight(cfg->nand_cpu_mask) || cfg->coordinator_cpu >= 0)) {
		SWARMIO_ERROR("NAND/coordinator CPU lists require channel_local\n");
		rftl_destroy(ftl);
		kfree(ftl);
		return -EINVAL;
	}
	if (options.dedicated_nand_workers) {
		if (cpumask_weight(cfg->nand_cpu_mask) != options.nand_workers) {
			SWARMIO_ERROR("nand_worker_cpus has %u CPUs, expected %u\n",
				      cpumask_weight(cfg->nand_cpu_mask),
				      options.nand_workers);
			rftl_destroy(ftl);
			kfree(ftl);
			return -EINVAL;
		}
	} else if (cpumask_weight(cfg->nand_cpu_mask)) {
		SWARMIO_ERROR("nand_worker_cpus requires enable_dedicated_nand_workers=1\n");
		rftl_destroy(ftl);
		kfree(ftl);
		return -EINVAL;
	}
	if (options.dedicated_coordinator) {
		if (cfg->coordinator_cpu < 0) {
			SWARMIO_ERROR("enable_dedicated_coordinator requires coordinator_cpu\n");
			rftl_destroy(ftl);
			kfree(ftl);
			return -EINVAL;
		}
	} else if (cfg->coordinator_cpu >= 0) {
		SWARMIO_ERROR("coordinator_cpu requires enable_dedicated_coordinator=1\n");
		rftl_destroy(ftl);
		kfree(ftl);
		return -EINVAL;
	}
	if (options.reserved && cfg->storage_start > cfg->cmd_buffer_start &&
	    cfg->cmd_buffer_size < cfg->storage_start - cfg->cmd_buffer_start) {
		/* Reserve only the aligned tail after all SQ buffers. */
		space = round_down(cfg->storage_start - cfg->cmd_buffer_start -
				   cfg->cmd_buffer_size, PAGE_SIZE);
		start = cfg->storage_start - space;
	}
	options.dispatcher_count = cfg->num_service_units;
	ret = rftl_event_init(ftl, &options, start, space);
	if (ret) {
		SWARMIO_ERROR("invalid FTL engine/cache settings or insufficient metadata space (%d)\n", ret);
		rftl_destroy(ftl);
		kfree(ftl);
		return ret;
	}
	if (stats_sample_rate) {
		ftl->profile = kvcalloc(1, sizeof(*ftl->profile), GFP_KERNEL);
		if (!ftl->profile) {
			rftl_destroy(ftl);
			kfree(ftl);
			return -ENOMEM;
		}
		spin_lock_init(&ftl->profile->lock);
		ftl->profile->interval = stats_sample_rate;
	}
	if (!strcmp(preload, "pattern")) {
		__le64 *data = dev->storage_mapped;
		u64 i;

		for (i = 0; i < ftl->valid_bytes / sizeof(*data); i++) {
			data[i] = cpu_to_le64(i);
			if (!(i & 0x1ffff))
				cond_resched();
		}
		wmb();
	}
	ns->ftl = ftl;
	ns->csi = NVME_CSI_NVM;
	ns->size = ftl->capacity;
	ns->mapped = dev->storage_mapped;
	ns->sched_nvme_cmd = read_single;
#ifdef CONFIG_SWARMIO_AGGREGATED_TIMING_UPDATE
	ns->sched_nvme_cmd_aggregated = read_batch;
#endif
	SWARMIO_INFO("read_ftl: %u channels, %u LUNs/channel, %u planes/LUN, capacity=%llu valid=%llu preload=%s\n",
		     geometry.num_channels, geometry.luns_per_channel, geometry.planes_per_lun,
		     ftl->capacity, ftl->valid_bytes, preload);
	return 0;
}

void read_ftl_remove_namespace(struct swarmio_nvme_ns *ns)
{
	rftl_destroy(ns->ftl);
	kfree(ns->ftl);
	ns->ftl = NULL;
}

static void show_profile(struct seq_file *out, struct rftl_profile *p)
{
	static const char * const names[] = {
		"model", "actual", "lateness", "copy", "schedule_batch"
	};
	struct rftl_hist *h;
	u32 i;

	seq_printf(out, "stats_sample_rate=%u\n", p ? p->interval : 0);
	if (!p)
		return;
	h = kmalloc(sizeof(*h), GFP_KERNEL);
	if (!h) {
		seq_puts(out, "profile_error=ENOMEM\n");
		return;
	}
	for (i = 0; i < RFTL_METRICS; i++) {
		spin_lock(&p->lock);
		*h = p->hist[i];
		spin_unlock(&p->lock);
		seq_printf(out, "metric=%s samples=%llu sum_ns=%llu max_ns=%llu "
			   "p50_ns=%llu p95_ns=%llu p99_ns=%llu p999_ns=%llu\n",
			   names[i], h->count, h->sum, h->peak, rftl_percentile(h, 500),
			   rftl_percentile(h, 950), rftl_percentile(h, 990),
			   rftl_percentile(h, 999));
	}
	kfree(h);
}

static void show_events(struct seq_file *out, struct read_ftl *ftl)
{
	struct rftl_event_stats s;
	const struct rftl_options *o = &options;

	seq_printf(out, "ftl_timing_engine=%s\n", ftl->engine ? "event_driven" : "legacy");
	if (!ftl->engine)
		return;
	rftl_event_snapshot(ftl, &s);
	seq_printf(out, "channel_schedule_policy=%s enable_channel_backfill=%u enable_pending_merge=%u "
		   "enable_output_coalescing=%u enable_nand_pipeline=%u page_buffer_slots=%u "
		   "nand_command_ns=%u event_pool_entries=%u ftl_metadata_backend=%s "
		   "event_parallel_channels=%u event_pool_backpressure=%u event_measure_runtime=%u\n",
		   channel_schedule_policy, o->enable_channel_backfill, o->enable_pending_merge,
		   o->enable_output_coalescing, o->enable_nand_pipeline, o->page_buffer_slots,
		   o->nand_command_ns, o->event_pool_entries, ftl_metadata_backend,
		   o->parallel_channels, o->pool_backpressure, o->measure_runtime);
	seq_printf(out, "event_engine=%s event_channel_assignment=static event_workers=%u "
		   "event_workers_requested=%u "
		   "enable_single_page_fastpath=%u enable_event_batch=%u event_batch_size=%u "
		   "enable_pcie_batch=%u event_pcie_batch_size=%u event_profile=%u\n",
		   o->channel_local ? "channel_local" : "global", o->worker_count,
		   o->worker_count_requested,
		   o->single_page_fastpath, o->event_batch, o->event_batch_size,
		   o->pcie_batch, o->pcie_batch_size, o->profile_events);
	seq_printf(out, "completion_mode=%s bulk_reclaim=%u lookup_ordered_append=%u "
		   "local_accounting=%u generation_fast_poll=%u pcie_cross_ready_batch=%u\n",
		   completion_mode, o->bulk_reclaim, o->lookup_ordered_append,
		   o->local_accounting, o->generation_fast_poll,
		   o->pcie_cross_ready_batch);
	seq_printf(out, "window_open_ns=%llu window_owners_ns=%llu "
		   "window_merge_publish_ns=%llu window_close_ns=%llu\n",
		   s.window_open_ns, s.window_owners_ns,
		   s.window_merge_publish_ns, s.window_close_ns);
	seq_printf(out, "direct_retry_filter=%u direct_retry_skips=%llu "
		   "direct_batch_attempts=%llu direct_empty_batches=%llu "
		   "direct_batch_prepared=%llu direct_batch_accepted=%llu\n",
		   o->direct_retry_filter, s.direct_retry_skips, s.direct_batch_attempts,
		   s.direct_empty_batches, s.direct_batch_prepared, s.direct_batch_accepted);
	seq_printf(out, "direct_batch_size=%u coordinator_batch_limit=%u "
		   "coordinator_max_wait_ns=%u event_active_poll=%u\n",
		   o->direct_batch_size, o->coordinator_batch_limit,
		   o->coordinator_max_wait_ns, o->event_active_poll);
	seq_printf(out, "coordinator_pressure_opens=%llu coordinator_timeout_opens=%llu "
		   "coordinator_hold_ns=%llu\n", s.coordinator_pressure_opens,
		   s.coordinator_timeout_opens, s.coordinator_hold_ns);
	seq_printf(out, "enable_owner_lookup_flush=%u lookup_owner_flushes=%llu\n",
		   o->owner_lookup_flush, s.lookup_owner_flushes);
	seq_printf(out, "enable_direct_channel_dispatch=%u direct_dispatchers=%u "
		   "direct_queue_capacity=%u direct_queues=%u direct_commits=%llu "
		   "direct_requests=%llu direct_entries=%llu direct_owner_entries=%llu "
		   "direct_retries=%llu direct_queue_full=%llu direct_pending_fragments=%llu "
		   "direct_peak_queue=%llu\n",
		   o->direct_channel_dispatch, o->direct_channel_dispatch ? o->dispatcher_count : 0,
		   o->direct_channel_dispatch ? RFTL_DIRECT_QUEUE_ENTRIES : 0,
		   o->direct_channel_dispatch ? o->dispatcher_count * ftl->g.num_channels : 0,
		   s.direct_commits, s.direct_requests, s.direct_entries,
		   s.direct_owner_entries, s.direct_retries, s.direct_queue_full,
		   s.direct_pending_fragments, s.direct_peak_queue);
	seq_printf(out, "direct_prepare_ns=%llu direct_lock_wait_ns=%llu "
		   "direct_hold_ns=%llu direct_prepare_calls=%llu "
		   "direct_lock_calls=%llu\n",
		   s.direct_prepare_ns, s.direct_lock_wait_ns, s.direct_hold_ns,
		   s.direct_prepare_calls, s.direct_lock_calls);
	seq_printf(out, "enable_dedicated_nand_workers=%u nand_workers=%u "
		   "enable_dedicated_coordinator=%u coordinator_polls=%llu "
		   "coordinator_batch_waits=%llu coordinator_batch_items=%llu "
		   "event_owner_threads=%u nand_threads=%u coordinator_threads=%u\n",
		   o->dedicated_nand_workers, o->nand_workers,
		   o->dedicated_coordinator, s.coordinator_polls,
		   s.coordinator_batch_waits, s.coordinator_batch_items,
		   o->dedicated_nand_workers ? o->nand_workers : o->worker_count,
		   o->dedicated_nand_workers ? o->nand_workers : 0,
		   o->dedicated_coordinator ? 1 : 0);
#ifdef __KERNEL__
	swarmio_show_role_cpus(out);
#endif
	if (o->channel_local) {
		u32 ch;

		seq_puts(out, "channel_owners=");
		for (ch = 0; ch < ftl->g.num_channels; ch++)
			seq_printf(out, "%s%u", ch ? "," : "",
				   (ch * o->worker_count) / ftl->g.num_channels);
		seq_puts(out, "\n");
	}
	seq_printf(out, "enable_dram_cache=%u dram_cache_capacity_mb=%u dram_cache_line_bytes=%u "
		   "dram_cache_ways=%u dram_cache_policy=%s dram_cache_fill_policy=%s "
		   "dram_cache_hit_ns=%u enable_dram_fill_merge=%u\n",
		   o->enable_dram_cache, o->dram_cache_capacity_mb, o->dram_cache_line_bytes,
		   o->dram_cache_ways, dram_cache_policy, dram_cache_fill_policy,
		   o->dram_cache_hit_ns, o->enable_dram_fill_merge);
	seq_printf(out, "enable_l2p_cache=%u l2p_cache_capacity_kb=%u l2p_cache_line_bytes=%u "
		   "l2p_cache_ways=%u l2p_cache_policy=%s l2p_miss_model=fixed "
		   "l2p_cache_hit_ns=%u l2p_cache_miss_penalty_ns=%u\n",
		   o->enable_l2p_cache, o->l2p_cache_capacity_kb, o->l2p_cache_line_bytes,
		   o->l2p_cache_ways, l2p_cache_policy, o->l2p_cache_hit_ns, o->l2p_cache_miss_penalty_ns);
	seq_printf(out, "enable_dram_timing=%u enable_dram_contention=%u dram_read_latency_ns=%u "
		   "dram_write_latency_ns=%u dram_bandwidth_bytes_per_sec=%llu\n",
		   o->enable_dram_timing, o->enable_dram_contention, o->dram_read_latency_ns,
		   o->dram_write_latency_ns, o->dram_bandwidth_bytes_per_sec);
	seq_printf(out, "pending=%llu peak_pending=%llu active=%llu peak_active=%llu metadata_bytes=%llu "
		   "max_admission_delay_ns=%llu max_advance_ns=%llu\n",
		   s.pending, s.peak_pending, s.active, s.peak_active, s.metadata_bytes,
		   s.max_admission_delay_ns, s.max_advance_ns);
	seq_printf(out, "issue_checks=%llu ready_checks=%llu gap_checks=%llu channel_runs=%llu "
		   "assisted_runs=%llu pressure_stops=%llu admission_delay_ns=%llu "
		   "advance_calls=%llu advance_ns=%llu detach_ns=%llu\n",
		   s.issue_checks, s.ready_checks, s.gap_checks, s.channel_runs, s.assisted_runs,
		   s.pressure_stops, s.admission_delay_ns, s.advance_calls, s.advance_ns, s.detach_ns);
	seq_printf(out, "submitted=%llu completed=%llu retries=%llu late_admissions=%llu events=%llu "
		   "pending_wait_ns=%llu batch_merges=%llu pending_merges=%llu output_merges=%llu "
		   "backfills=%llu bypasses=%llu pipeline_reads=%llu overlap_ns=%llu "
		   "command_ns=%llu buffer_evictions=%llu\n",
		   s.submitted, s.completed, s.retries, s.late_admissions, s.events, s.pending_wait_ns,
		   s.batch_merges, s.pending_merges, s.output_merges, s.backfills, s.bypasses,
		   s.pipeline_reads, s.overlap_ns, s.command_ns, s.buffer_evictions);
	seq_printf(out, "timestamps=%llu budget_exhausted=%llu max_heap_depth=%llu "
		   "lookup_batches=%llu lookup_batch_items=%llu lookup_heap_saved=%llu "
		   "max_lookup_depth=%llu fastpath_reads=%llu fastpath_lookups=%llu "
		   "local_windows=%llu local_worker_polls=%llu pcie_batches=%llu "
		   "pcie_hosts=%llu pcie_max_batch=%llu\n",
		   s.timestamps, s.budget_exhausted, s.max_heap_depth, s.lookup_batches,
		   s.lookup_batch_items, s.lookup_heap_saved, s.max_lookup_depth,
		   s.fastpath_reads, s.fastpath_lookups, s.local_windows,
		   s.local_worker_polls, s.pcie_batches, s.pcie_hosts, s.pcie_max_batch);
	seq_printf(out, "profile_admit_ns=%llu profile_heap_push_ns=%llu profile_heap_pop_ns=%llu "
		   "profile_transition_ns=%llu profile_arbitrate_ns=%llu profile_commit_ns=%llu "
		   "profile_publish_ns=%llu profile_release_ns=%llu profile_wait_ns=%llu "
		   "profile_merge_ns=%llu\n",
		   s.profile_admit_ns, s.profile_heap_push_ns, s.profile_heap_pop_ns,
		   s.profile_transition_ns, s.profile_arbitrate_ns, s.profile_commit_ns,
		   s.profile_publish_ns, s.profile_release_ns, s.profile_wait_ns,
		   s.profile_merge_ns);
	seq_printf(out, "profile_admit_calls=%llu profile_heap_push_calls=%llu "
		   "profile_heap_pop_calls=%llu profile_transition_calls=%llu "
		   "profile_arbitrate_calls=%llu profile_commit_calls=%llu "
		   "profile_publish_calls=%llu profile_release_calls=%llu "
		   "profile_wait_calls=%llu profile_merge_calls=%llu\n",
		   s.profile_admit_calls, s.profile_heap_push_calls, s.profile_heap_pop_calls,
		   s.profile_transition_calls, s.profile_arbitrate_calls,
		   s.profile_commit_calls, s.profile_publish_calls, s.profile_release_calls,
		   s.profile_wait_calls, s.profile_merge_calls);
	seq_printf(out, "peak_pending_at_boundary=%llu peak_active_at_boundary=%llu\n",
		   s.peak_pending_at_boundary, s.peak_active_at_boundary);
	seq_printf(out, "completion_lock_calls=%llu completion_records_shared=%llu "
		   "completion_records_private=%llu completion_records_slow=%llu "
		   "completion_sort_comparisons=%llu completion_merge_comparisons=%llu "
		   "lookup_sort_comparisons=%llu lookup_ordered_appends=%llu "
		   "lookup_fallback_sorts=%llu ppa_lookups=%llu reclaim_jobs=%llu "
		   "bulk_reclaims=%llu pcie_lock_calls=%llu "
		   "window_start_skew_max_ns=%llu window_owner_span_max_ns=%llu "
		   "poll_idle=%llu poll_opening=%llu poll_duplicate=%llu "
		   "poll_participated=%llu poll_claim=%llu coordinator_wait_spins=%llu "
		   "heap_overflow=%llu\n",
		   s.completion_lock_calls, s.completion_records_shared,
		   s.completion_records_private, s.completion_records_slow,
		   s.completion_sort_comparisons, s.completion_merge_comparisons,
		   s.lookup_sort_comparisons, s.lookup_ordered_appends,
		   s.lookup_fallback_sorts, s.ppa_lookups, s.reclaim_jobs,
		   s.bulk_reclaims, s.pcie_lock_calls, s.window_start_skew_max_ns,
		   s.window_owner_span_max_ns, s.poll_idle, s.poll_opening,
		   s.poll_duplicate, s.poll_participated, s.poll_claim,
		   s.poll_coordinator_wait, s.heap_overflow);
	seq_printf(out, "lookup_direct_batches=%llu lookup_direct_items=%llu "
		   "lookup_merge_only_batches=%llu lookup_merge_only_items=%llu "
		   "lookup_sort_then_merge_batches=%llu "
		   "lookup_sort_then_merge_items=%llu window_io_completed=%llu "
		   "window_io_max=%llu\n",
		   s.lookup_direct_batches, s.lookup_direct_items,
		   s.lookup_merge_only_batches, s.lookup_merge_only_items,
		   s.lookup_sort_then_merge_batches,
		   s.lookup_sort_then_merge_items, s.window_io_completed,
		   s.window_io_max);
	seq_printf(out, "data_hits=%llu data_misses=%llu data_evictions=%llu fill_merges=%llu "
		   "fill_bytes=%llu map_hits=%llu map_misses=%llu map_evictions=%llu map_penalty_ns=%llu "
		   "dram_read_bytes=%llu dram_write_bytes=%llu dram_wait_ns=%llu dram_busy_ns=%llu\n",
		   s.data_hits, s.data_misses, s.data_evictions, s.fill_merges, s.fill_bytes,
		   s.map_hits, s.map_misses, s.map_evictions, s.map_penalty_ns,
		   s.dram_read_bytes, s.dram_write_bytes, s.dram_wait_ns, s.dram_busy_ns);
}

void read_ftl_show(struct seq_file *out, struct read_ftl *ftl)
{
	const struct rftl_geometry *g = &ftl->g;
	struct rftl_stats total = {};
	u64 reads, bytes, busy, wait_ns, latency, peak;
	u32 i;

	seq_printf(out, "model_type=read_ftl mapping_policy=%s preload=%s capacity=%llu valid_bytes=%llu max_io_bytes=%u\n",
		   mapping_policy, preload, ftl->capacity, ftl->valid_bytes, RFTL_MAX_IO);
	seq_printf(out, "mapping_mode=%s mapping_seed=%u nand_output_granularity_bytes=%u l2p_bytes=%llu\n",
		   ftl->l2p ? "table" : "arithmetic", g->mapping_seed,
		   g->nand_output_granularity_bytes,
		   ftl->l2p ? (ftl->capacity / g->logical_page_bytes) * (u64)sizeof(u64) : 0ULL);
	seq_printf(out, "num_channels=%u luns_per_channel=%u planes_per_lun=%u blocks_per_plane=%u flash_pages_per_block=%u logical_page_bytes=%u flash_page_bytes=%u\n",
		   g->num_channels, g->luns_per_channel, g->planes_per_lun,
		   g->blocks_per_plane, g->flash_pages_per_block,
		   g->logical_page_bytes, g->flash_page_bytes);
	seq_printf(out, "nand_read_ns=%u controller_and_mapping_ns=%u channel_bytes_per_sec=%llu pcie_bytes_per_sec=%llu\n",
		   g->nand_read_ns, g->controller_and_mapping_ns,
		   g->channel_bytes_per_sec, g->pcie_bytes_per_sec);
	seq_printf(out, "enable_page_coalescing=%u enable_page_buffer=%u enable_inflight_merge=%u\n",
		   g->enable_page_coalescing, g->enable_page_buffer, g->enable_inflight_merge);
	for (i = 512; i <= 4096 && i <= g->flash_page_bytes; i *= 8) {
		struct rftl_reference ref = rftl_reference(g, i);

		seq_printf(out, "ref_bytes=%u sched_delay_ns=%llu min_model_latency_ns=%llu ",
			   i, ref.sched, ref.latency);
		if (ref.sched <= ref.latency)
			seq_printf(out, "min_delay_ns=%llu\n", ref.latency - ref.sched);
		else
			seq_puts(out, "min_delay_ns=unrepresentable\n");
	}
	for (i = 0; i < g->num_channels; i++) {
		struct rftl_channel *ch = &ftl->channels[i];
		struct rftl_stats s;

		spin_lock(&ch->lock);
		s = ch->stats;
		spin_unlock(&ch->lock);
		seq_printf(out, "channel=%u groups=%llu array_reads=%llu output_bytes=%llu "
			   "requested_bytes=%llu channel_busy_ns=%llu array_busy_ns=%llu "
			   "lun_wait_ns=%llu channel_wait_ns=%llu hits=%llu inflight=%llu\n",
			   i, s.groups, s.misses, s.output_bytes, s.requested_bytes,
			   s.channel_busy_ns, s.array_busy_ns, s.lun_wait_ns,
			   s.channel_wait_ns, s.hits, s.inflight);
		total.fragments += s.fragments;
		total.groups += s.groups;
		total.misses += s.misses;
		total.hits += s.hits;
		total.inflight += s.inflight;
		total.output_bytes += s.output_bytes;
		total.requested_bytes += s.requested_bytes;
		total.channel_busy_ns += s.channel_busy_ns;
		total.array_busy_ns += s.array_busy_ns;
		total.lun_wait_ns += s.lun_wait_ns;
		total.channel_wait_ns += s.channel_wait_ns;
	}
	spin_lock(&ftl->pcie_lock);
	reads = ftl->host_reads;
	bytes = ftl->host_bytes;
	busy = ftl->pcie_busy_ns;
	wait_ns = ftl->pcie_wait_ns;
	latency = ftl->model_latency_ns;
	peak = ftl->max_model_latency_ns;
	spin_unlock(&ftl->pcie_lock);
	seq_printf(out, "host_reads=%llu host_bytes=%llu fragments=%llu groups=%llu array_reads=%llu hits=%llu inflight=%llu channel_bytes=%llu\n",
		   reads, bytes, total.fragments, total.groups, total.misses,
		   total.hits, total.inflight, total.output_bytes);
	seq_printf(out, "array_bytes=%llu requested_bytes=%llu array_busy_ns=%llu channel_busy_ns=%llu "
		   "lun_wait_ns=%llu channel_wait_ns=%llu pcie_busy_ns=%llu pcie_wait_ns=%llu "
		   "model_latency_ns=%llu max_model_latency_ns=%llu\n",
		   total.misses * g->flash_page_bytes, total.requested_bytes,
		   total.array_busy_ns, total.channel_busy_ns, total.lun_wait_ns,
		   total.channel_wait_ns, busy, wait_ns, latency, peak);
	show_events(out, ftl);
	show_profile(out, ftl->profile);
}
