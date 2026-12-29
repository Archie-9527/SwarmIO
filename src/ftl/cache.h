/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SWARMIO_FTL_CACHE_H
#define SWARMIO_FTL_CACHE_H
#include "event.h"

struct cache_line {
	u64 tag, mask, stamp;
};

struct timing_cache {
	struct cache_line *line;
	u64 clock, random_state;
	u32 sets, ways, bytes;
	enum rftl_replace policy;
};

struct cache_model {
	struct timing_cache data, map;
	u64 *inverse;
	u64 bus_free;
};

int rftl_cache_config(struct cache_model *m, const struct rftl_options *o,
		      const struct rftl_geometry *g, bool table);
u64 rftl_cache_probe(struct timing_cache *c, u64 key, u64 mask);
void rftl_cache_insert(struct timing_cache *c, u64 key, u64 mask, u64 *evictions);
u64 rftl_dram(struct cache_model *m, const struct rftl_options *o, struct rftl_event_stats *s,
	      u64 now, u32 bytes, bool write);
u64 rftl_data_access(struct timing_cache *c, const struct rftl_geometry *g,
		     struct rftl_event_stats *s, u64 lpn, u64 mask, bool fill);
void rftl_fill_page(struct cache_model *m, const struct read_ftl *ftl, struct rftl_event_stats *s,
		    u64 page, u64 sectors);
#endif
