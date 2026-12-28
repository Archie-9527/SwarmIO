/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SWARMIO_FTL_PROFILE_H
#define SWARMIO_FTL_PROFILE_H

#include "model.h"

/* Exact 0..15 ns, then eight equal-width buckets per octave. */
#define RFTL_BINS (16 + 60 * 8)
enum rftl_metric {
	RFTL_MODEL, RFTL_ACTUAL, RFTL_LATE, RFTL_COPY, RFTL_BATCH, RFTL_METRICS
};

struct rftl_hist {
	u64 bins[RFTL_BINS];
	u64 count, sum, peak;
};

struct rftl_profile {
	spinlock_t lock;
	u32 interval;
	struct rftl_hist hist[RFTL_METRICS];
};

static inline void rftl_observe(struct rftl_hist *h, u64 ns)
{
	u32 bin = ns;

	if (ns >= 16) {
		u32 shift = 60 - __builtin_clzll(ns);

		bin = 8 * shift + (ns >> shift);
	}
	h->bins[bin]++;
	h->count++;
	h->sum += ns;
	if (ns > h->peak)
		h->peak = ns;
}

/* Nearest-rank upper bound, clamped to the observed maximum. */
static inline u64 rftl_percentile(const struct rftl_hist *h, u32 per_mille)
{
	u64 rank = (h->count * per_mille + 999) / 1000;
	u32 i;

	for (i = 0; i < RFTL_BINS && rank; i++) {
		if (rank <= h->bins[i]) {
			u32 shift = i < 16 ? 0 : i / 8 - 1;
			u64 high = ((u64)(i - 8 * shift + 1) << shift) - 1;

			return high < h->peak ? high : h->peak;
		}
		rank -= h->bins[i];
	}
	return 0;
}

/* Private countdown per producer. No shared atomic on unsampled I/O. */
static inline bool rftl_sample(struct read_ftl *ftl, u32 *remaining)
{
	if (!ftl || !ftl->profile)
		return false;
	if (*remaining) {
		--*remaining;
		return false;
	}
	*remaining = ftl->profile->interval - 1;
	return true;
}

static inline void rftl_completion(struct read_ftl *ftl, u32 *remaining,
				   u64 start, u64 target, u64 issued, u64 copied, u64 end)
{
	struct rftl_profile *p;

	/* Flush and rejected commands have target == start. */
	if (target <= start || !rftl_sample(ftl, remaining))
		return;
	p = ftl->profile;
	spin_lock(&p->lock);
	rftl_observe(&p->hist[RFTL_MODEL], target - start);
	rftl_observe(&p->hist[RFTL_ACTUAL], end - start);
	rftl_observe(&p->hist[RFTL_LATE], end > target ? end - target : 0);
	if (copied >= issued)
		rftl_observe(&p->hist[RFTL_COPY], copied - issued);
	spin_unlock(&p->lock);
}
#endif
