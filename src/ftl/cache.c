// SPDX-License-Identifier: GPL-2.0-only
/* Timing tags only. The LBA/PRP payload path never consults these arrays. */
#include "cache.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/bitops.h>
#endif

static int configure(struct timing_cache *c, u64 capacity, u32 bytes, u32 ways,
		     enum rftl_replace policy)
{
	if (!bytes || !ways || ways > 64 || !capacity || capacity % ((u64)bytes * ways) ||
	    capacity / bytes > 0xffffffffU || (u32)policy > RFTL_RANDOM_WAY)
		return -EINVAL;
	c->sets = capacity / bytes / ways;
	c->ways = ways;
	c->bytes = bytes;
	c->policy = policy;
	c->random_state = 42;
	return 0;
}

int rftl_cache_config(struct cache_model *m, const struct rftl_options *o,
		      const struct rftl_geometry *g, bool table)
{
	if ((o->enable_dram_fill_merge && !o->enable_dram_cache) ||
	    (o->enable_dram_contention && !o->enable_dram_timing) ||
	    (o->enable_dram_timing &&
	     (!o->dram_bandwidth_bytes_per_sec || (!o->enable_l2p_cache && !o->enable_dram_cache))))
		return -EINVAL;
	if (o->enable_dram_cache &&
	    ((u32)o->fill > RFTL_PHYSICAL || o->dram_cache_line_bytes < 512 ||
	     o->dram_cache_line_bytes % 512 || g->logical_page_bytes % o->dram_cache_line_bytes ||
	     configure(&m->data, (u64)o->dram_cache_capacity_mb << 20, o->dram_cache_line_bytes,
		       o->dram_cache_ways, o->data_policy)))
		return -EINVAL;
	if (o->enable_l2p_cache &&
	    (!table || o->l2p_cache_line_bytes % sizeof(u64) || o->l2p_cache_line_bytes > 1048576 ||
	     configure(&m->map, (u64)o->l2p_cache_capacity_kb << 10, o->l2p_cache_line_bytes,
		       o->l2p_cache_ways, o->map_policy)))
		return -EINVAL;
	return 0;
}

u64 rftl_cache_probe(struct timing_cache *c, u64 key, u64 mask)
{
	struct cache_line *p = c->line + (key % c->sets) * c->ways;
	u32 i;

	for (i = 0; i < c->ways; i++, p++)
		if (p->tag == key && (p->mask & mask)) {
			if (c->policy == RFTL_LRU)
				p->stamp = ++c->clock;
			return p->mask & mask;
		}
	return 0;
}

/* A fill becomes visible only at the fill-complete event. */
void rftl_cache_insert(struct timing_cache *c, u64 key, u64 mask, u64 *evictions)
{
	struct cache_line *set = c->line + (key % c->sets) * c->ways;
	struct cache_line *victim = set;
	u32 i;

	for (i = 0; i < c->ways; i++) {
		struct cache_line *p = set + i;

		if (p->mask && p->tag == key) {
			p->mask |= mask;
			if (c->policy == RFTL_LRU)
				p->stamp = ++c->clock;
			return;
		}
		if (p->stamp < victim->stamp)
			victim = p;
	}
	if (victim->mask) {
		(*evictions)++;
		if (c->policy == RFTL_RANDOM_WAY) {
			c->random_state = c->random_state * 6364136223846793005ULL + 1;
			victim = set + ((c->random_state >> 32) % c->ways);
		}
	}
	*victim = (struct cache_line){ key, mask, ++c->clock };
}

u64 rftl_dram(struct cache_model *m, const struct rftl_options *o, struct rftl_event_stats *s,
	      u64 now, u32 bytes, bool write)
{
	u64 length, start;

	if (write)
		s->dram_write_bytes += bytes;
	else
		s->dram_read_bytes += bytes;
	if (!o->enable_dram_timing)
		return now;
	start = o->enable_dram_contention && m->bus_free > now ? m->bus_free : now;
	length = 1 + ((u64)bytes * 1000000000ULL - 1) / o->dram_bandwidth_bytes_per_sec;
	s->dram_busy_ns += length;
	s->dram_wait_ns += start - now;
	m->bus_free = start + length;
	return m->bus_free + (write ? o->dram_write_latency_ns : o->dram_read_latency_ns);
}

/* Cache masks are relative to a logical page. A lookup can hit only part of it. */
u64 rftl_data_access(struct timing_cache *c, const struct rftl_geometry *g,
		     struct rftl_event_stats *s, u64 lpn, u64 mask, bool fill)
{
	u32 n = g->logical_page_bytes / c->bytes, i;
	u32 width = c->bytes / RFTL_SECTOR;
	u64 hit = 0, bits = ~0ULL >> (64 - width);

	for (i = 0; i < n; i++) {
		u64 key = lpn * n + i, part = mask & (bits << (i * width));

		if (!part)
			continue;
		if (fill) {
			rftl_cache_insert(c, key, part, &s->data_evictions);
		} else {
			u64 valid = rftl_cache_probe(c, key, part);

			hit |= valid;
			if (valid == part)
				s->data_hits++;
			else
				s->data_misses++;
		}
	}
	return hit;
}

void rftl_fill_page(struct cache_model *m, const struct read_ftl *ftl, struct rftl_event_stats *s,
		    u64 page, u64 sectors)
{
	const struct rftl_geometry *g = &ftl->g;
	u32 n = g->flash_page_bytes / g->logical_page_bytes;
	u32 width = g->logical_page_bytes / RFTL_SECTOR, i;
	u64 bits = ~0ULL >> (64 - width);

	for (i = 0; i < n; i++) {
		u64 slot = page * n + i;
		u64 part = (sectors >> (width * i)) & bits;
		u64 lpn = m->inverse ? m->inverse[slot] : slot;

		if (part)
			rftl_data_access(&m->data, g, s, lpn, part, true);
	}
}
