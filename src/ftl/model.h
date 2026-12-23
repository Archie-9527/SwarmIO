/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SWARMIO_FTL_MODEL_H
#define SWARMIO_FTL_MODEL_H

#ifdef __KERNEL__
#include <linux/spinlock.h>
#include <linux/types.h>
#else
#include "ftl_test_compat.h"
#endif

#define RFTL_SECTOR 512U
#define RFTL_MAX_IO (128U * 1024)
#define RFTL_MAX_CHANNELS 256U

struct rftl_geometry {
	u32 num_channels, luns_per_channel, planes_per_lun;
	u32 blocks_per_plane, flash_pages_per_block;
	u32 logical_page_bytes, flash_page_bytes;
	u32 nand_read_ns, controller_and_mapping_ns;
	u64 channel_bytes_per_sec, pcie_bytes_per_sec;
	bool enable_page_coalescing, enable_page_buffer, enable_inflight_merge;
};

struct rftl_ppa {
	u64 key; /* Linear flash page number, excludes subpage. */
	u32 channel, lun, plane, block, page, subpage;
};

struct rftl_buffer {
	bool valid;
	u64 key, array_ready;
};

struct rftl_stats {
	u64 fragments, groups, misses, hits, inflight, output_bytes;
};

struct rftl_channel {
	spinlock_t lock;
	u64 next_free;
	struct rftl_stats stats;
};

struct read_ftl {
	struct rftl_geometry g;
	u64 capacity, valid_bytes;
	u64 *l2p; /* NULL for arithmetic striping. Immutable after preload. */
	struct rftl_channel *channels;
	u64 *lun_free;
	struct rftl_buffer *buffers;
	spinlock_t pcie_lock;
	u64 pcie_free, host_reads, host_bytes;
	struct rftl_batch *batches;
};

struct rftl_reference {
	u64 sched, latency;
};

int rftl_init(struct read_ftl *ftl, const struct rftl_geometry *g, u64 storage,
	      u64 valid_bytes, bool table, u32 dispatchers);
void rftl_destroy(struct read_ftl *ftl);
void rftl_reset(struct read_ftl *ftl);
struct rftl_ppa rftl_lookup(const struct read_ftl *ftl, u64 lpn);
struct rftl_reference rftl_reference(const struct rftl_geometry *g, u32 bytes);
enum rftl_result { RFTL_OK, RFTL_TOO_LARGE, RFTL_RANGE, RFTL_UNWRITTEN };
enum rftl_result rftl_validate(const struct read_ftl *ftl, u64 slba, u32 bytes);

/* Only validated reads. A dispatcher owns one batch until finish. */
void rftl_add(struct read_ftl *ftl, u32 dispatcher, u64 slba, u32 bytes,
	     u64 arrival, u64 *target);
void rftl_finish(struct read_ftl *ftl, u32 dispatcher, u64 arrival);

#endif
