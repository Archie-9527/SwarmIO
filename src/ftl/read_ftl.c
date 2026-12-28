// SPDX-License-Identifier: GPL-2.0-only
#include <linux/ktime.h>
#include <linux/moduleparam.h>
#include <linux/seq_file.h>
#include "read_ftl.h"
#include "model.h"
#include "profile.h"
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

int read_ftl_configure(struct swarmio_cfg *cfg, bool *enabled)
{
	*enabled = false;
	if (!strcmp(model_type, "simple") || !strcmp(model_type, "simple_timing_model"))
		return 0;
	if (strcmp(model_type, "read_ftl") ||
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
		if (statuses[i] || cmd->common.opcode == nvme_cmd_flush) {
			rftl_finish(ftl, id, arrival);
			targets[i] = arrival;
			continue;
		}
		rftl_add(ftl, id, le64_to_cpu(cmd->rw.slba),
			 (le16_to_cpu(cmd->rw.length) + 1) * LBA_SIZE, arrival, &targets[i]);
	}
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
	show_profile(out, ftl->profile);
}
