// SPDX-License-Identifier: GPL-2.0-only
/* Read-only analogue of NVMeVirt conv_ftl's flash-page grouping and
 * ssd_advance_nand(). All timestamps are absolute monotonic nanoseconds.
 */
#include "model.h"
#ifdef __KERNEL__
#include <linux/bitops.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sort.h>
#endif

#define RFTL_HASH_BITS 10
#define RFTL_MAX_FRAGS (1U << RFTL_HASH_BITS)

struct page_group {
	u64 key, sectors, done;
	u32 lun, plane;
	u16 owner, fragments, hash_next, channel_next;
};

struct host_read {
	u64 *target;
	u64 tx;
	u16 order;
};

struct rftl_batch {
	u64 bytes;
	u16 reads, groups, fragments;
	u16 hash[RFTL_MAX_FRAGS];
	u16 first[RFTL_MAX_CHANNELS], last[RFTL_MAX_CHANNELS];
	/* Index zero terminates both the hash chains and the channel lists. */
	struct page_group group[RFTL_MAX_FRAGS + 1];
	struct host_read read[RFTL_MAX_FRAGS];
	struct {
		u16 read, group;
	} ref[RFTL_MAX_FRAGS];
};

static u64 tx_ns(u64 bytes, u64 bandwidth)
{
	u64 work = bytes * 1000000000ULL;

	return 1 + (work - 1) / bandwidth;
}

static u64 later(u64 a, u64 b)
{
	return a > b ? a : b;
}

struct rftl_reference rftl_reference(const struct rftl_geometry *g, u32 bytes)
{
	u64 ch = tx_ns(bytes, g->channel_bytes_per_sec);
	u64 service = g->nand_read_ns + ch;
	u64 lun = 1 + (service - 1) / g->luns_per_channel;
	u64 bus = tx_ns((u64)g->num_channels * bytes, g->pcie_bytes_per_sec);

	return (struct rftl_reference) {
		.sched = later(later(lun, ch), bus),
		.latency = g->controller_and_mapping_ns + service +
			   tx_ns(bytes, g->pcie_bytes_per_sec),
	};
}

void rftl_destroy(struct read_ftl *ftl)
{
	kvfree(ftl->batches);
	kvfree(ftl->l2p);
	kvfree(ftl->buffers);
	kvfree(ftl->lun_free);
	kvfree(ftl->channels);
	memset(ftl, 0, sizeof(*ftl));
}

int rftl_init(struct read_ftl *ftl, const struct rftl_geometry *g, u64 storage,
	      u64 valid_bytes, bool table, u32 dispatchers)
{
	u64 luns, planes, pages, i;

	if (!dispatchers || !g->num_channels || g->num_channels > RFTL_MAX_CHANNELS ||
	    !g->luns_per_channel || g->luns_per_channel > 256 ||
	    !g->planes_per_lun || g->planes_per_lun > 16 ||
	    !g->blocks_per_plane || !g->flash_pages_per_block ||
	    !g->logical_page_bytes || g->logical_page_bytes % RFTL_SECTOR ||
	    !g->flash_page_bytes || g->flash_page_bytes % g->logical_page_bytes ||
	    g->flash_page_bytes > 64 * RFTL_SECTOR ||
	    !g->channel_bytes_per_sec || !g->pcie_bytes_per_sec || !g->nand_read_ns)
		return -EINVAL;

	luns = (u64)g->num_channels * g->luns_per_channel;
	planes = luns * g->planes_per_lun;
	pages = (u64)g->blocks_per_plane * g->flash_pages_per_block;
	if (pages > storage / g->flash_page_bytes / planes)
		return -ERANGE;

	memset(ftl, 0, sizeof(*ftl));
	ftl->g = *g;
	ftl->capacity = pages * planes * g->flash_page_bytes;
	ftl->valid_bytes = valid_bytes ? valid_bytes : ftl->capacity;
	if (ftl->valid_bytes > ftl->capacity || ftl->valid_bytes % RFTL_SECTOR)
		return -EINVAL;

	ftl->channels = kvcalloc(g->num_channels, sizeof(*ftl->channels), GFP_KERNEL);
	ftl->lun_free = kvcalloc(luns, sizeof(*ftl->lun_free), GFP_KERNEL);
	ftl->buffers = kvcalloc(planes, sizeof(*ftl->buffers), GFP_KERNEL);
	ftl->batches = kvcalloc(dispatchers, sizeof(*ftl->batches), GFP_KERNEL);
	if (!ftl->channels || !ftl->lun_free || !ftl->buffers || !ftl->batches)
		goto fail;

	spin_lock_init(&ftl->pcie_lock);
	for (i = 0; i < g->num_channels; i++)
		spin_lock_init(&ftl->channels[i].lock);
	if (table) {
		u64 entries = ftl->capacity / g->logical_page_bytes;

		ftl->l2p = kvcalloc(entries, sizeof(*ftl->l2p), GFP_KERNEL);
		if (!ftl->l2p)
			goto fail;
		/* Materialize the same stripe layout for table lookup experiments. */
		for (i = 0; i < entries; i++) {
			ftl->l2p[i] = i;
			if (!(i & 0xffff))
				cond_resched();
		}
	}
	return 0;
fail:
	rftl_destroy(ftl);
	return -ENOMEM;
}

/* Called with dispatchers quiesced. Locks also protect proc snapshots. */
void rftl_reset(struct read_ftl *ftl)
{
	const struct rftl_geometry *g = &ftl->g;
	u32 c, d = g->luns_per_channel, p = g->planes_per_lun;

	for (c = 0; c < g->num_channels; c++) {
		struct rftl_channel *ch = &ftl->channels[c];

		spin_lock(&ch->lock);
		ch->next_free = 0;
		memset(&ch->stats, 0, sizeof(ch->stats));
		memset(ftl->lun_free + c * d, 0, d * sizeof(*ftl->lun_free));
		memset(ftl->buffers + c * d * p, 0, d * p * sizeof(*ftl->buffers));
		spin_unlock(&ch->lock);
	}
	spin_lock(&ftl->pcie_lock);
	ftl->pcie_free = ftl->host_reads = ftl->host_bytes = 0;
	spin_unlock(&ftl->pcie_lock);
}

enum rftl_result rftl_validate(const struct read_ftl *ftl, u64 slba, u32 bytes)
{
	if (!bytes || bytes % RFTL_SECTOR || bytes > RFTL_MAX_IO)
		return RFTL_TOO_LARGE;
	if (bytes > ftl->capacity || slba > (ftl->capacity - bytes) / RFTL_SECTOR)
		return RFTL_RANGE;
	if (slba * RFTL_SECTOR + bytes > ftl->valid_bytes)
		return RFTL_UNWRITTEN;
	return RFTL_OK;
}

struct rftl_ppa rftl_lookup(const struct read_ftl *ftl, u64 lpn)
{
	const struct rftl_geometry *g = &ftl->g;
	u32 k = g->flash_page_bytes / g->logical_page_bytes;
	u64 q = ftl->l2p ? ftl->l2p[lpn] : lpn;
	struct rftl_ppa a;

	a.subpage = q % k;
	q /= k;
	a.key = q;
	a.channel = q % g->num_channels;
	q /= g->num_channels;
	a.lun = q % g->luns_per_channel;
	q /= g->luns_per_channel;
	a.plane = q % g->planes_per_lun;
	q /= g->planes_per_lun;
	a.page = q % g->flash_pages_per_block;
	a.block = q / g->flash_pages_per_block;
	return a;
}

static u32 group_slot(u64 key, u16 owner, bool merge)
{
	/* Mix the command index too when repeated pages must remain separate. */
	u32 hash = (u32)(key ^ (key >> 32)) ^ (merge ? 0 : owner * 0x85ebca6bU);

	return (hash * 2654435761U) >> (32 - RFTL_HASH_BITS);
}

static u16 group_for(struct rftl_batch *b, struct rftl_ppa a, bool merge)
{
	u32 slot = group_slot(a.key, b->reads, merge);
	u16 id;

	for (id = b->hash[slot]; id; id = b->group[id].hash_next)
		if (b->group[id].key == a.key &&
		    (merge || b->group[id].owner == b->reads))
			return id;

	id = ++b->groups;
	b->group[id] = (struct page_group) {
		.key = a.key, .lun = a.lun, .plane = a.plane,
		.owner = b->reads, .hash_next = b->hash[slot],
	};
	b->hash[slot] = id;
	if (b->first[a.channel])
		b->group[b->last[a.channel]].channel_next = id;
	else
		b->first[a.channel] = id;
	b->last[a.channel] = id;
	return id;
}

void rftl_add(struct read_ftl *ftl, u32 dispatcher, u64 slba, u32 bytes,
	     u64 arrival, u64 *target)
{
	struct rftl_batch *b = &ftl->batches[dispatcher];
	const struct rftl_geometry *g = &ftl->g;
	u32 logical = g->logical_page_bytes / RFTL_SECTOR;
	u32 offset = slba % logical, left = bytes / RFTL_SECTOR;
	u64 lpn = slba / logical;

	/* Split only between commands. One MDTS read fits even at 512 B/LPN. */
	if (b->fragments + (offset + left + logical - 1) / logical > RFTL_MAX_FRAGS)
		rftl_finish(ftl, dispatcher, arrival);

	*target = arrival;
	b->read[b->reads] = (struct host_read) {
		.target = target, .order = b->reads,
		.tx = tx_ns(bytes, g->pcie_bytes_per_sec),
	};
	while (left) {
		struct rftl_ppa a = rftl_lookup(ftl, lpn++);
		u16 id = group_for(b, a, g->enable_page_coalescing);
		u32 count = left < logical - offset ? left : logical - offset;
		u64 mask = (~0ULL >> (64 - count)) << (a.subpage * logical + offset);

		b->group[id].sectors |= mask;
		b->group[id].fragments++;
		b->ref[b->fragments].group = id;
		b->ref[b->fragments++].read = b->reads;
		offset = 0;
		left -= count;
	}
	b->reads++;
	b->bytes += bytes;
}

/* The channel lock protects its LUN clocks and all their plane tags. */
static void reserve_page(struct read_ftl *ftl, u32 c, struct page_group *op, u64 t)
{
	const struct rftl_geometry *g = &ftl->g;
	struct rftl_channel *ch = &ftl->channels[c];
	u32 lun = c * g->luns_per_channel + op->lun;
	u64 *free_at = &ftl->lun_free[lun];
	struct rftl_buffer *buf = &ftl->buffers[lun * g->planes_per_lun + op->plane];
	bool same = buf->valid && buf->key == op->key;
	u32 bytes = hweight64(op->sectors) * RFTL_SECTOR;
	u64 ready;

	if (same && t < buf->array_ready && g->enable_inflight_merge) {
		ready = buf->array_ready;
		ch->stats.inflight++;
	} else if (same && t >= buf->array_ready && g->enable_page_buffer) {
		ready = t;
		ch->stats.hits++;
	} else {
		/* NAND command issue is free. Other LUNs may start immediately. */
		ready = later(t, *free_at) + g->nand_read_ns;
		buf->valid = true;
		buf->key = op->key;
		buf->array_ready = ready;
		ch->stats.misses++;
	}
	op->done = later(later(ready, *free_at), ch->next_free) +
		   tx_ns(bytes, g->channel_bytes_per_sec);
	*free_at = ch->next_free = op->done;
	ch->stats.fragments += op->fragments;
	ch->stats.groups++;
	ch->stats.output_bytes += bytes;
}

static int by_media_ready(const void *a, const void *b)
{
	const struct host_read *x = a, *y = b;

	if (*x->target == *y->target)
		return (int)x->order - (int)y->order;
	return *x->target < *y->target ? -1 : 1;
}

void rftl_finish(struct read_ftl *ftl, u32 dispatcher, u64 arrival)
{
	struct rftl_batch *b = &ftl->batches[dispatcher];
	u64 t = arrival + ftl->g.controller_and_mapping_ns;
	u32 i;
	bool ordered = true;

	if (!b->reads)
		return;
	for (i = 0; i < ftl->g.num_channels; i++) {
		u16 id = b->first[i];

		if (!id)
			continue;
		spin_lock(&ftl->channels[i].lock);
		for (; id; id = b->group[id].channel_next)
			reserve_page(ftl, i, &b->group[id], t);
		spin_unlock(&ftl->channels[i].lock);
		b->first[i] = 0;
	}

	for (i = 0; i < b->fragments; i++) {
		u64 *target = b->read[b->ref[i].read].target;

		*target = later(*target, b->group[b->ref[i].group].done);
	}
	for (i = 1; i < b->reads; i++)
		if (*b->read[i - 1].target > *b->read[i].target) {
			ordered = false;
			break;
		}
	if (!ordered)
		sort(b->read, b->reads, sizeof(*b->read), by_media_ready, NULL);

	/* Across batches PCIe reservations follow lock acquisition order. */
	spin_lock(&ftl->pcie_lock);
	for (i = 0; i < b->reads; i++) {
		struct host_read *read = &b->read[i];

		ftl->pcie_free = later(ftl->pcie_free, *read->target) + read->tx;
		*read->target = ftl->pcie_free;
	}
	ftl->host_reads += b->reads;
	ftl->host_bytes += b->bytes;
	spin_unlock(&ftl->pcie_lock);

	if (b->groups < 128) {
		for (i = 1; i <= b->groups; i++) {
			const struct page_group *op = &b->group[i];

			b->hash[group_slot(op->key, op->owner, ftl->g.enable_page_coalescing)] = 0;
		}
	} else {
		memset(b->hash, 0, sizeof(b->hash));
	}
	b->reads = b->groups = b->fragments = 0;
	b->bytes = 0;
}
