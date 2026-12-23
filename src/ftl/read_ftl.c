// SPDX-License-Identifier: GPL-2.0-only
#include <linux/moduleparam.h>
#include <linux/seq_file.h>
#include "read_ftl.h"
#include "model.h"
#include "dispatcher.h"
#include "nvmev/nvme_vdev.h"

static char model_type[24] = "simple";
static char mapping_policy[16] = "striped";
static char preload[16] = "existing";
static unsigned long long valid_bytes;
module_param_string(model_type, model_type, sizeof(model_type), 0444);
module_param_string(mapping_policy, mapping_policy, sizeof(mapping_policy), 0444);
module_param_string(preload, preload, sizeof(preload), 0444);
module_param(valid_bytes, ullong, 0444);
MODULE_PARM_DESC(model_type, "simple (default) or read_ftl");
MODULE_PARM_DESC(mapping_policy, "striped or table (materialized stripes)");
MODULE_PARM_DESC(preload, "existing or pattern (overwrite valid range)");
MODULE_PARM_DESC(valid_bytes, "Prepared prefix in bytes, 0 means full namespace");

static struct rftl_geometry geometry = {
	.num_channels = 8, .luns_per_channel = 8, .planes_per_lun = 2,
	.blocks_per_plane = 40, .flash_pages_per_block = 256,
	.logical_page_bytes = 4096, .flash_page_bytes = 16384,
	.nand_read_ns = 4000, .controller_and_mapping_ns = 500,
	.channel_bytes_per_sec = 2048000000ULL, .pcie_bytes_per_sec = 64000000000ULL,
	.enable_page_coalescing = true, .enable_page_buffer = true,
	.enable_inflight_merge = true,
};

#define GEOMETRY_PARAM(field, type) module_param_named(field, geometry.field, type, 0444)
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
	    (strcmp(mapping_policy, "striped") && strcmp(mapping_policy, "table")) ||
	    (strcmp(preload, "existing") && strcmp(preload, "pattern")))
		return -EINVAL;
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

static bool read_single(struct swarmio_nvme_ns *ns, struct nvme_sched_info *info)
{
	u16 status;

	schedule_reads(ns->ftl, info->dispatcher->id, info->cmd, 1,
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
	schedule_reads(ns->ftl, dispatcher->id, cmds, count, arrival, targets, statuses);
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
			!strcmp(mapping_policy, "table"), dev->config.num_service_units);
	if (ret) {
		SWARMIO_ERROR("read_ftl initialization failed (%d), storage=%lu bytes\n",
			      ret, dev->config.storage_size);
		kfree(ftl);
		return ret;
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

void read_ftl_show(struct seq_file *out, struct read_ftl *ftl)
{
	const struct rftl_geometry *g = &ftl->g;
	struct rftl_stats total = {};
	u64 reads, bytes;
	u32 i;

	seq_printf(out, "model_type=read_ftl mapping_policy=%s preload=%s capacity=%llu valid_bytes=%llu max_io_bytes=%u\n",
		   mapping_policy, preload, ftl->capacity, ftl->valid_bytes, RFTL_MAX_IO);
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
		seq_printf(out, "channel=%u groups=%llu array_reads=%llu output_bytes=%llu\n",
			   i, s.groups, s.misses, s.output_bytes);
		total.fragments += s.fragments;
		total.groups += s.groups;
		total.misses += s.misses;
		total.hits += s.hits;
		total.inflight += s.inflight;
		total.output_bytes += s.output_bytes;
	}
	spin_lock(&ftl->pcie_lock);
	reads = ftl->host_reads;
	bytes = ftl->host_bytes;
	spin_unlock(&ftl->pcie_lock);
	seq_printf(out, "host_reads=%llu host_bytes=%llu fragments=%llu groups=%llu array_reads=%llu hits=%llu inflight=%llu channel_bytes=%llu\n",
		   reads, bytes, total.fragments, total.groups, total.misses,
		   total.hits, total.inflight, total.output_bytes);
}
