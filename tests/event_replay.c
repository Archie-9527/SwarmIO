// SPDX-License-Identifier: GPL-2.0-only
/* Build this driver against both revisions with scripts/check_event_replay.py. */
#include "event.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>

enum { N = 131072 };
static u64 targets[N];
static const struct rftl_geometry geo = {
	.num_channels = 8, .luns_per_channel = 8, .planes_per_lun = 2,
	.blocks_per_plane = 40, .flash_pages_per_block = 256,
	.logical_page_bytes = 4096, .flash_page_bytes = 16384,
	.nand_read_ns = 4000, .controller_and_mapping_ns = 500,
	.channel_bytes_per_sec = 2048000000ULL, .pcie_bytes_per_sec = 64000000000ULL,
	.enable_page_coalescing = true, .enable_page_buffer = true, .enable_inflight_merge = true,
	.layout = RFTL_CHANNEL_FIRST, .mapping_seed = 42, .nand_output_granularity_bytes = 512,
};

static u32 draw(u32 *r)
{
	u32 a = *r;
	a ^= a << 13;
	a ^= a >> 17;
	a ^= a << 5;
	return *r = a;
}

static double seconds(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void opt3_options(struct rftl_options *o)
{
#ifdef OPT2_HAVE_OPTIONS
#ifdef OPT3_COMPLETION_PRIVATE_SORT
	o->completion_mode = RFTL_COMPLETION_PRIVATE_SORT;
#endif
#ifdef OPT3_COMPLETION_PRIVATE_MERGE
	o->completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
#endif
#ifdef OPT3_BULK_RECLAIM
	o->bulk_reclaim = true;
#endif
#ifdef OPT3_LOOKUP_ORDERED
	o->lookup_ordered_append = true;
#endif
#ifdef OPT3_LOCAL_ACCOUNTING
	o->local_accounting = true;
#endif
#ifdef OPT3_FAST_POLL
	o->generation_fast_poll = true;
#endif
#ifdef OPT3_PCIE_CROSS
	o->pcie_cross_ready_batch = true;
#endif
#else
	(void)o;
#endif
}

static void record(FILE *out, struct read_ftl *f, u32 n,
		   struct rftl_event_stats *s)
{
	u32 i;
	u64 host[] = { f->host_bytes,	    f->pcie_free,
		       f->pcie_wait_ns,	    f->pcie_busy_ns,
		       f->model_latency_ns, f->max_model_latency_ns };

	assert(s->submitted == n && s->completed == n && f->host_reads == n);
	assert(!s->retries && !s->pending && !s->active);
	for (i = 0; i < n; i++)
		assert(targets[i]);
#ifdef OPT2_IGNORE_PEAKS
	/* Partitioned clocks commit per-Channel pending/active counters at
	 * different wall points. The aggregate peak is instrumentation, not a
	 * request deadline or a progress counter, so exact replay masks it. */
	s->peak_pending = s->peak_active = 0;
#endif
	assert(fwrite(targets, sizeof(*targets), n, out) == n);
	assert(fwrite(host, sizeof(host), 1, out) == 1);
	/* The common prefix contains only u64 counters. Pool sizes differ. */
	assert(fwrite(s, offsetof(struct rftl_event_stats, metadata_bytes), 1,
		      out) == 1);
	for (i = 0; i < f->g.num_channels; i++)
		assert(fwrite(&f->channels[i].stats, sizeof(struct rftl_stats),
			      1, out) == 1);
}

static void random_read(FILE *out, u32 mode, u32 limit)
{
	struct rftl_options o = RFTL_OPTIONS_DEFAULT;
	struct read_ftl f;
	struct rftl_event_stats s;
	u32 r = 42, n = 0, batch = 0;
	u64 now = 0;
	double start, elapsed;

	o.event_driven = true;
	opt3_options(&o);
#ifdef OPT2_FASTPATH
#ifdef OPT2_HAVE_OPTIONS
	o.single_page_fastpath = true;
#endif
#endif
#ifdef OPT2_BATCH
#ifdef OPT2_HAVE_OPTIONS
	o.event_batch = true;
#endif
#endif
#ifdef OPT2_PCIE_BATCH
#ifdef OPT2_HAVE_OPTIONS
	o.pcie_batch = true;
#endif
#endif
#ifdef OPT2_LOCAL
#ifdef OPT2_HAVE_OPTIONS
	o.channel_local = true;
	o.worker_count = 1;
#endif
#endif
	o.ready_first = mode > 0;
	o.enable_channel_backfill = mode == 2;
	assert(!rftl_init(&f, &geo, 20ULL << 30, 256ULL << 20, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	start = seconds();
	while (f.host_reads < N) {
		u32 stop = f.host_reads + limit;

		while (n < N && n < stop) {
			rftl_batch_lock(&f);
			for (int i = 0; i < 32 && n < N && n < stop; i++) {
				assert(rftl_submit_locked(
					&f, batch % 4, draw(&r) % 262144, 512,
					now + batch % 128, &targets[n]));
				n++;
			}
			rftl_batch_unlock(&f);
			batch++;
		}
		now += 2000;
		rftl_advance(&f, now);
		assert(now < 1000000000);
	}
	elapsed = seconds() - start;
	rftl_event_snapshot(&f, &s);
	record(out, &f, N, &s);
	printf("%s,%u,%.4f,%.4f",
	       (const char *[]){ "event", "ready", "backfill" }[mode], limit,
	       1000.0 * N / f.pcie_free, N / 1e6 / elapsed);
#ifdef OPT_STATS
	printf(",%.3f,%.3f,%.3f", (double)s.issue_checks / N,
	       (double)s.ready_checks / N, (double)s.gap_checks / N);
#endif
#ifdef OPT2_HAVE_OPTIONS
	printf(",%.3f,%.3f,%.3f", (double)s.fastpath_lookups / N,
	       (double)s.lookup_batch_items / N,
	       (double)s.max_lookup_depth);
#endif
	puts("");
	rftl_destroy(&f);
}

static void mixed(FILE *out, u32 seed)
{
	struct rftl_options o = RFTL_OPTIONS_DEFAULT;
	struct rftl_geometry g = geo;
	struct read_ftl f;
	struct rftl_event_stats s;
	u32 r = seed + 1, i, flags = draw(&r);
	g.num_channels = 4;
	g.blocks_per_plane = 1;
	g.enable_page_coalescing = flags & 1;
	g.enable_page_buffer = flags & 2;
	g.enable_inflight_merge = flags & 4;
	g.layout = seed % 4;
	g.nand_output_granularity_bytes = 512 << (seed % 6);
	o.event_driven = true;
	opt3_options(&o);
	o.ready_first = seed % 3 != 0;
	o.enable_channel_backfill = seed % 3 == 2;
	o.enable_nand_pipeline = flags & 8;
	o.page_buffer_slots = 2;
	o.nand_command_ns = flags & 16 ? 0 : 125;
	o.enable_pending_merge = flags & 32;
	o.enable_output_coalescing = flags & 64;
	o.enable_dram_cache = flags & 128;
	o.enable_l2p_cache = flags & 256;
	o.enable_dram_fill_merge = o.enable_dram_cache && (flags & 512);
	o.enable_dram_timing = o.enable_dram_cache && (flags & 1024);
	o.enable_dram_contention = o.enable_dram_timing && (flags & 2048);
#ifdef OPT2_LOCAL
	/* The channel-local engine intentionally supports the no-Stage4 case.
	 * Disable cache feedback identically in the control and new builds. */
	o.enable_dram_cache = false;
	o.enable_l2p_cache = false;
	o.enable_dram_fill_merge = false;
	o.enable_dram_timing = false;
	o.enable_dram_contention = false;
#endif
#ifdef OPT2_FASTPATH
#ifdef OPT2_HAVE_OPTIONS
	o.single_page_fastpath = true;
#endif
#endif
#ifdef OPT2_BATCH
#ifdef OPT2_HAVE_OPTIONS
	o.event_batch = true;
#endif
#endif
#ifdef OPT2_PCIE_BATCH
#ifdef OPT2_HAVE_OPTIONS
	o.pcie_batch = true;
#endif
#endif
#ifdef OPT2_LOCAL
#ifdef OPT2_HAVE_OPTIONS
	o.channel_local = true;
	o.worker_count = 1;
#endif
#endif
	o.dram_cache_capacity_mb = 1;
	o.l2p_cache_capacity_kb = 32;
	o.fill = (seed / 3) % 3;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 512; i++) {
		u64 lba = draw(&r) % (i % 3 ? 256 : 32768);
		u32 bytes = 512 << (draw(&r) % 6);
		u64 t = (i / 16) * 750;
		assert(rftl_submit(&f, i / 8 % 4, lba, bytes, t, targets + i));
		if (i % 16 == 15)
			rftl_advance(&f, t + 600);
	}
	rftl_advance(&f, 100000000);
	rftl_event_snapshot(&f, &s);
	record(out, &f, 512, &s);
	rftl_destroy(&f);
}

int main(int argc, char **argv)
{
	FILE *out;
	assert(argc == 2);
	out = fopen(argv[1], "wb");
	assert(out);
	for (u32 mode = 0; mode < 3; mode++)
		for (u32 limit = 256; limit <= 4096; limit *= 4)
			random_read(out, mode, limit);
#ifndef OPT2_ONLY_RANDOM
	for (u32 seed = 0; seed < 192; seed++)
		mixed(out, seed);
#endif
	assert(!fclose(out));
	return 0;
}
