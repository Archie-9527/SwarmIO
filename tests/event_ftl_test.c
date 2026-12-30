// SPDX-License-Identifier: GPL-2.0-only
#include "cache.h"
#include <assert.h>
#include <stdio.h>

static const struct rftl_geometry geometry = { .num_channels = 1,
					       .luns_per_channel = 2,
					       .planes_per_lun = 1,
					       .blocks_per_plane = 8,
					       .flash_pages_per_block = 256,
					       .logical_page_bytes = 4096,
					       .flash_page_bytes = 16384,
					       .nand_read_ns = 4000,
					       .controller_and_mapping_ns = 500,
					       .channel_bytes_per_sec = 2048000000ULL,
					       .pcie_bytes_per_sec = 64000000000ULL,
					       .enable_page_coalescing = true,
					       .enable_page_buffer = true,
					       .enable_inflight_merge = true,
					       .mapping_seed = 42,
					       .nand_output_granularity_bytes = 512 };

static struct rftl_options defaults(void)
{
	struct rftl_options o = RFTL_OPTIONS_DEFAULT;

	o.event_driven = true;
	o.event_pool_entries = 256;
	o.dram_cache_capacity_mb = 1;
	o.l2p_cache_capacity_kb = 32;
	return o;
}

static void init(struct read_ftl *f, struct rftl_options o)
{
	assert(!rftl_init(f, &geometry, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(f, &o, 0, 0));
}

static struct rftl_event_stats stats(struct read_ftl *f)
{
	struct rftl_event_stats s;
	rftl_event_snapshot(f, &s);
	return s;
}

static void submit(struct read_ftl *f, u64 lba, u64 arrival, u64 *target)
{
	assert(rftl_submit(f, 0, lba, 512, arrival, target));
	assert(!*target);
}

static void scheduling(void)
{
	struct read_ftl f;
	struct rftl_options o = defaults();
	u64 a, b, c;
	int i;

	init(&f, o);
	submit(&f, 0, 0, &a);
	rftl_advance(&f, 4749);
	assert(!a && !f.host_reads);
	rftl_advance(&f, 4750);
	assert(a == 4758 && f.host_reads == 1);
	submit(&f, 1, 5000, &b);
	rftl_advance(&f, 6000);
	assert(b == 5758 && f.channels->stats.hits == 1);
	rftl_reset(&f);
	assert(!stats(&f).submitted && !f.host_reads);
	assert(rftl_submit(&f, 0, 31, 1024, 0, &a));
	rftl_advance(&f, 4750);
	assert(!a);
	rftl_advance(&f, 5000);
	assert(a == 5016 && f.host_reads == 1 && f.channels->stats.misses == 2);
	rftl_destroy(&f);

	for (i = 0; i < 4; i++) {
		o.ready_first = i != 0;
		o.enable_channel_backfill = i == 3;
		init(&f, o);
		submit(&f, 32, 0, &a);
		rftl_advance(&f, 5000);
		submit(&f, 0, 5000, &b);
		submit(&f, 32, i >= 2 ? 5100 : 5000, &c);
		rftl_advance(&f, 20000);
		assert(a == 4758 && b == 9758);
		assert(c == (i == 1 ? 5758 : i == 3 ? 5858 : 10008));
		assert(stats(&f).backfills == (i == 3));
		assert(stats(&f).bypasses == (i == 1 || i == 3));
		rftl_destroy(&f);
	}

	/* An 8 us transfer cannot backfill a 3.9 us gap. */
	init(&f, o);
	submit(&f, 32, 0, &a);
	submit(&f, 0, 5000, &b);
	assert(rftl_submit(&f, 0, 32, 16384, 5100, &c));
	rftl_advance(&f, 20000);
	assert(a == 4758 && b == 9758 && c == 18006);
	assert(!stats(&f).backfills);
	rftl_destroy(&f);
}

static void merging(void)
{
	struct read_ftl f;
	struct rftl_options o = defaults();
	u64 a, b, c;
	int i;

	init(&f, o);
	submit(&f, 0, 0, &a);
	submit(&f, 0, 0, &b);
	rftl_batch_lock(&f);
	rftl_barrier_locked(&f);
	rftl_batch_unlock(&f);
	submit(&f, 0, 0, &c);
	rftl_advance(&f, 10000);
	assert(stats(&f).batch_merges == 1 && f.channels->stats.inflight == 1);
	assert(a == 4758 && b == 4766 && c == 5008);
	rftl_reset(&f);
	submit(&f, 0, 0, &a);
	submit(&f, 0, 0, &b);
	submit(&f, 0, 0, &c);
	rftl_advance(&f, 10000);
	assert(a == 4758 && b == 4766 && c == 4774);
	rftl_destroy(&f);

	for (i = 0; i < 2; i++) {
		o.enable_pending_merge = i;
		init(&f, o);
		submit(&f, 0, 0, &a);
		submit(&f, 64, 10, &b);
		submit(&f, 64, 20, &c);
		rftl_advance(&f, 20000);
		assert(stats(&f).pending_merges == i);
		assert(b == 9008 && c == (i ? 9016 : 9258));
		assert(!stats(&f).pending && !stats(&f).active);
		rftl_destroy(&f);

		o.enable_output_coalescing = i;
		init(&f, o);
		submit(&f, 0, 0, &a);
		rftl_advance(&f, 1000);
		submit(&f, 0, 1000, &b);
		submit(&f, 0, 4100, &c); /* during output, never change A's mask */
		rftl_advance(&f, 10000);
		assert(stats(&f).output_merges == i);
		assert(a == 4758 && b == (i ? 4766 : 5008) && c == (i ? 5008 : 5258));
		assert(f.channels->stats.fragments == 3);
		rftl_destroy(&f);
	}
}

static void pipeline(void)
{
	struct read_ftl f;
	struct rftl_options o = defaults();
	u64 a, b;
	int i;

	o.page_buffer_slots = 2;
	for (i = 0; i < 2; i++) {
		o.enable_nand_pipeline = i;
		init(&f, o);
		submit(&f, 0, 0, &a);
		submit(&f, 64, 0, &b);
		rftl_advance(&f, 10000);
		assert(a == 4758 && b == (i ? 8758 : 9008));
		assert(stats(&f).pipeline_reads == i && stats(&f).overlap_ns == i * 250);
		rftl_destroy(&f);
	}
	o.nand_command_ns = 100;
	init(&f, o);
	submit(&f, 0, 0, &a);
	submit(&f, 32, 0, &b);
	rftl_advance(&f, 10000);
	assert(a == 4858 && b == 5108 && stats(&f).command_ns == 200);
	rftl_destroy(&f);
}

static void caches(void)
{
	struct read_ftl f;
	struct rftl_options o = defaults();
	u64 a, b, c;
	int i;

	o.enable_dram_cache = true;
	for (i = 0; i < 3; i++) {
		o.fill = i;
		init(&f, o);
		submit(&f, 0, 0, &a);
		rftl_advance(&f, 20000);
		assert(a == (i == 0 ? 4758 : i == 1 ? 6508 : 12508));
		assert(stats(&f).fill_bytes == (i == 0 ? 512 : i == 1 ? 4096 : 16384));
		submit(&f, 1, 20000, &b);
		submit(&f, 8, 20000, &c);
		rftl_advance(&f, 40000);
		assert((b == 20608) == (i >= 1));
		assert((c <= 20616) == (i == 2));
		assert(stats(&f).data_hits == i);
		rftl_reset(&f);
		submit(&f, 0, 0, &a);
		rftl_advance(&f, 20000);
		assert(stats(&f).data_hits == 0 && stats(&f).data_misses == 1);
		rftl_destroy(&f);
	}

	o.fill = RFTL_SECTORS;
	o.enable_dram_fill_merge = true;
	o.enable_l2p_cache = true;
	init(&f, o);
	submit(&f, 0, 0, &a);
	submit(&f, 0, 6000, &b);
	rftl_advance(&f, 8749);
	assert(!a && !b && stats(&f).fill_merges == 1);
	rftl_advance(&f, 8750);
	assert(a == 8758 && b == 8766);
	submit(&f, 0, 9000, &a);
	submit(&f, 32, 9000, &c);
	rftl_advance(&f, 16000);
	assert(a == 9608 && c == 13808);
	assert(stats(&f).map_hits == 1 && stats(&f).map_misses == 1);
	assert(stats(&f).map_penalty_ns == 4000 && stats(&f).data_hits == 1);
	rftl_destroy(&f);

	o.enable_l2p_cache = false;
	o.enable_dram_timing = true;
	o.enable_dram_contention = true;
	o.dram_bandwidth_bytes_per_sec = 512000000;
	init(&f, o);
	submit(&f, 0, 0, &a);
	rftl_advance(&f, 6000);
	assert(a == 5838);
	submit(&f, 0, 6000, &b);
	submit(&f, 0, 6000, &c);
	rftl_advance(&f, 10000);
	assert(b == 7588 && c == 8588 && stats(&f).dram_wait_ns == 1000);
	assert(stats(&f).dram_read_bytes == 1024 && stats(&f).dram_write_bytes == 512);
	rftl_reset(&f);
	submit(&f, 0, 0, &a);
	submit(&f, 0, 5329, &b); /* lookup one ns before fill */
	submit(&f, 0, 5330, &c); /* lookup at fill time */
	rftl_advance(&f, 10000);
	assert(a == 5838 && b == 5846 && c == 6918);
	assert(stats(&f).data_hits == 1 && stats(&f).fill_merges == 1);
	rftl_destroy(&f);

	o.enable_dram_timing = o.enable_dram_contention = false;
	o.dram_cache_hit_ns = 3000;
	init(&f, o);
	submit(&f, 0, 0, &a);
	assert(rftl_submit(&f, 0, 0, 1024, 5000, &b));
	submit(&f, 2, 6000, &c);
	rftl_advance(&f, 8000);
	assert(!b && c == 6758); /* partial hit must wait without blocking PCIe */
	rftl_advance(&f, 9000);
	assert(b == 8516);
	rftl_destroy(&f);
}

static void replacement(void)
{
	struct cache_line lines[2];
	int i;

	for (i = 0; i < 3; i++) {
		struct timing_cache c = { .line = lines, .sets = 1, .ways = 2, .policy = i };
		u64 evictions = 0;

		memset(lines, 0, sizeof(lines));
		rftl_cache_insert(&c, 1, 1, &evictions);
		rftl_cache_insert(&c, 2, 1, &evictions);
		assert(rftl_cache_probe(&c, 1, 1));
		rftl_cache_insert(&c, 3, 1, &evictions);
		assert(evictions == 1 && rftl_cache_probe(&c, 3, 1));
		if (i != RFTL_RANDOM_WAY)
			assert(rftl_cache_probe(&c, 1, 1) == (i == RFTL_LRU));
	}
}

static void pressure(void)
{
	struct read_ftl f;
	struct rftl_options o = defaults();
	u64 t[257], i;

	init(&f, o);
	for (i = 0; i < 256; i++)
		submit(&f, i * 32, i, t + i);
	assert(rftl_backpressured(&f) && stats(&f).pressure_stops == 1);
	t[256] = 77;
	assert(!rftl_submit(&f, 0, 0, 512, 300, t + 256));
	assert(t[256] == 77 && stats(&f).retries == 1);
	rftl_advance(&f, 2000000);
	assert(!rftl_backpressured(&f));
	assert(f.host_reads == 256 && stats(&f).completed == 256);
	for (i = 0; i < 256; i++)
		assert(t[i] >= i + 4758);
	submit(&f, 0, 1, t + 256);
	assert(stats(&f).late_admissions == 1);
	assert(stats(&f).admission_delay_ns == 2000000 - 501);
	rftl_advance(&f, 2000000);
	assert(stats(&f).late_admissions == 1 && stats(&f).max_admission_delay_ns == 1999499);
	rftl_reset(&f);
	rftl_advance(&f, 5000000);
	assert(t[256] == 0 && !f.host_reads);
	rftl_destroy(&f);
}

static void reserved_and_random(void)
{
	struct read_ftl f;
	struct rftl_geometry g = geometry;
	struct rftl_options o = defaults();
	void *memory = calloc(1, 4 << 20);
	u64 t, i, other = 0;

	assert(memory);
	g.layout = RFTL_RANDOM;
	o.reserved = true;
	o.enable_dram_cache = true;
	o.fill = RFTL_PHYSICAL;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 2));
	assert(rftl_event_init(&f, &o, (uintptr_t)memory, 16) == -ENOSPC);
	assert(!rftl_event_init(&f, &o, (uintptr_t)memory, 4 << 20));
	for (i = 1; i < f.capacity / 4096; i++)
		if (rftl_lookup(&f, i).key == rftl_lookup(&f, 0).key) {
			other = i;
			break;
		}
	assert(other);
	rftl_reset(&f);
	submit(&f, 0, 0, &t);
	rftl_advance(&f, 20000);
	submit(&f, other * 8, 20000, &t);
	rftl_advance(&f, 30000);
	assert(t == 20608 && stats(&f).data_hits == 1);
	rftl_destroy(&f);
	free(memory);
}

static void invalid_options(void)
{
	struct read_ftl f;
	struct rftl_options o = defaults();

	assert(!rftl_init(&f, &geometry, 1ULL << 30, 0, false, 1));
	o.enable_channel_backfill = true;
	assert(rftl_event_init(&f, &o, 0, 0) == -EINVAL);
	o.ready_first = true;
	o.enable_nand_pipeline = true;
	assert(rftl_event_init(&f, &o, 0, 0) == -EINVAL);
	o.page_buffer_slots = 2;
	o.enable_l2p_cache = true;
	assert(rftl_event_init(&f, &o, 0, 0) == -EINVAL);
	o.enable_l2p_cache = false;
	o.enable_dram_contention = true;
	assert(rftl_event_init(&f, &o, 0, 0) == -EINVAL);
	o.enable_dram_timing = o.enable_dram_cache = true;
	o.dram_cache_line_bytes = 0;
	assert(rftl_event_init(&f, &o, 0, 0) == -EINVAL);
	o.dram_cache_line_bytes = 4096;
	o.event_driven = false;
	assert(rftl_event_init(&f, &o, 0, 0) == -EINVAL);
	assert(!f.engine);
	rftl_destroy(&f);
}

static void edge_cases(void)
{
	struct read_ftl f;
	struct rftl_options o = defaults();
	struct rftl_geometry g = geometry;
	u64 t, t2;

	o.enable_dram_cache = true;
	o.dram_cache_line_bytes = 512;
	init(&f, o);
	submit(&f, 0, 0, &t);
	rftl_advance(&f, 5000);
	assert(rftl_submit(&f, 0, 0, 1024, 5000, &t));
	rftl_advance(&f, 10000);
	assert(t == 5766 && f.channels->stats.output_bytes == 1024);
	assert(stats(&f).data_hits == 1 && stats(&f).data_misses == 2);
	rftl_destroy(&f);

	g.flash_page_bytes = g.logical_page_bytes = 32768;
	g.nand_output_granularity_bytes = 32768;
	o.fill = RFTL_LOGICAL;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, false, 1));
	assert(!rftl_event_init(&f, &o, 0, 0));
	submit(&f, 63, 0, &t);
	rftl_advance(&f, 25000);
	submit(&f, 0, 25000, &t2);
	rftl_advance(&f, 30000);
	assert(t == 20508 && t2 == 25608 && stats(&f).fill_bytes == 32768);
	rftl_destroy(&f);

	/* A 128 KiB command consumes the entire pool at 512 B/LPN. */
	g.logical_page_bytes = 512;
	o.enable_dram_cache = false;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, false, 1));
	assert(!rftl_event_init(&f, &o, 0, 0));
	assert(rftl_submit(&f, 0, 1, RFTL_MAX_IO, 0, &t));
	assert(!rftl_submit(&f, 0, 2, 512, 1, &t2));
	rftl_advance(&f, 2000000);
	assert(t > 0 && f.channels->stats.groups == 5 && f.host_reads == 1);
	rftl_destroy(&f);
}

static void replay(void)
{
	/* Incremental polling and one large time jump must agree for a fixed
	 * trace. Exercise collisions, partial hits, backfill and command timers. */
	unsigned mode, i, k;
	for (mode = 0; mode < 48; mode++) {
		struct read_ftl a, b;
		struct rftl_options o = defaults();
		struct rftl_geometry g = geometry;
		u64 t[64], u[64];
		g.num_channels = 2;
		g.planes_per_lun = 2;
		g.enable_page_coalescing = mode & 1;
		g.enable_inflight_merge = mode & 2;
		g.enable_page_buffer = mode & 4;
		g.layout = mode % 4;
		o.ready_first = mode & 1;
		o.enable_channel_backfill = o.ready_first && (mode & 2);
		o.enable_pending_merge = mode & 4;
		o.enable_output_coalescing = mode & 8;
		o.enable_nand_pipeline = mode & 16;
		o.page_buffer_slots = 2;
		o.nand_command_ns = mode % 3 ? 200 : 0;
		o.enable_dram_cache = mode & 32;
		o.enable_l2p_cache = mode & 8;
		o.enable_dram_fill_merge = o.enable_dram_cache && (mode & 4);
		o.enable_dram_contention = o.enable_dram_timing = o.enable_dram_cache;
		o.fill = mode % 3;
		assert(!rftl_init(&a, &g, 1ULL << 30, 0, true, 4));
		assert(!rftl_init(&b, &g, 1ULL << 30, 0, true, 4));
		assert(!rftl_event_init(&a, &o, 0, 0));
		assert(!rftl_event_init(&b, &o, 0, 0));
		for (i = 0; i < 64; i++) {
			u32 bytes = i % 2 ? 512 : 8192;
			u64 lba = (i * 13 + mode) % 128;
			u64 arrival = (i / 4) * 1100;
			assert(rftl_submit(&a, 0, lba, bytes, arrival, t + i));
			assert(rftl_submit(&b, 0, lba, bytes, arrival, u + i));
			if (i % 4 == 3)
				rftl_advance(&a, arrival + 1000);
		}
		rftl_advance(&a, 10000000);
		rftl_advance(&b, 10000000);
		assert(!memcmp(t, u, sizeof(t)) && a.host_reads == 64 && b.host_reads == 64);
		for (k = 0; k < 64; k++)
			assert(t[k] > (k / 4) * 1100);
		assert(stats(&a).completed == 64 && !stats(&a).pending && !stats(&a).active);
		rftl_destroy(&a);
		rftl_destroy(&b);
	}
}

struct producer {
	struct read_ftl *f;
	u32 id;
	u64 targets[100];
};

static void *produce(void *ptr)
{
	struct producer *p = ptr;
	u32 i;

	for (i = 0; i < 100; i++) {
		while (!rftl_submit(p->f, p->id, (i * 7) % 256, 512, i * 20, p->targets + i))
			rftl_poll(p->f, 1000000);
		rftl_poll(p->f, i * 200);
	}
	return NULL;
}

static void concurrent(void)
{
	struct read_ftl f;
	struct rftl_options o = defaults();
	struct producer p[4];
	pthread_t threads[4];
	u32 i, j;

	o.enable_dram_cache = o.enable_l2p_cache = o.enable_dram_fill_merge = true;
	o.enable_output_coalescing = o.ready_first = o.enable_channel_backfill = true;
	o.event_pool_entries = 256;
	init(&f, o);
	for (i = 0; i < 4; i++) {
		p[i].f = &f;
		p[i].id = i;
		assert(!pthread_create(threads + i, NULL, produce, p + i));
	}
	for (i = 0; i < 4; i++)
		pthread_join(threads[i], NULL);
	rftl_advance(&f, 10000000);
	for (i = 0; i < 4; i++)
		for (j = 0; j < 100; j++)
			assert(p[i].targets[j] > j * 20);
	assert(f.host_reads == 400 && stats(&f).submitted == 400);
	rftl_destroy(&f);
}

static void *poll_many(void *arg)
{
	struct read_ftl *f = arg;
	u32 i;

	for (i = 0; i < 512; i++)
		rftl_poll(f, 100000000);
	return NULL;
}

/* Same set of arrivals for a serial clock and four competing workers. */
static void parallel_replay(void)
{
	enum { N = 4096 };
	struct read_ftl a, b;
	struct rftl_geometry g = geometry;
	struct rftl_options o = defaults();
	struct rftl_event_stats s;
	pthread_t threads[4];
	u64 t[N], u[N];
	u32 i;

	g.num_channels = g.luns_per_channel = 8;
	g.planes_per_lun = 2;
	g.blocks_per_plane = 1;
	o.event_pool_entries = N;
	o.ready_first = o.enable_channel_backfill = true;
	o.parallel_channels = o.pool_backpressure = false;
	assert(!rftl_init(&a, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&a, &o, 0, 0));
	o.parallel_channels = o.pool_backpressure = o.measure_runtime = true;
	assert(!rftl_init(&b, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&b, &o, 0, 0));
	for (i = 0; i < N; i++) {
		u64 lba = ((i * 97) % 8192) * 32;
		assert(rftl_submit(&a, i % 4, lba, 512, i / 128, t + i));
		assert(rftl_submit(&b, i % 4, lba, 512, i / 128, u + i));
	}
	assert(!rftl_backpressured(&a) && rftl_backpressured(&b));
	rftl_advance(&a, 100000000);
	rftl_poll(&b, 100000000);
	assert(stats(&b).completed < N); /* bounded catch-up */
	for (i = 0; i < 4; i++)
		assert(!pthread_create(&threads[i], NULL, poll_many, &b));
	for (i = 0; i < 4; i++)
		pthread_join(threads[i], NULL);
	s = stats(&b);
	assert(!rftl_backpressured(&b) && s.completed == N && !s.pending && !s.active);
	assert(s.advance_ns >= s.max_advance_ns && s.max_advance_ns && s.detach_ns <= s.advance_ns);
	assert(!stats(&a).advance_ns && !stats(&a).assisted_runs);
	assert(s.issue_checks < 4 * N && s.assisted_runs <= s.channel_runs);
	assert(s.events == stats(&a).events && s.backfills == stats(&a).backfills);
	assert(!memcmp(t, u, sizeof(t)));
	for (i = 0; i < 8; i++)
		assert(!memcmp(&a.channels[i].stats, &b.channels[i].stats, sizeof(struct rftl_stats)));
	rftl_destroy(&a);
	rftl_destroy(&b);
}

int main(void)
{
	invalid_options();
	edge_cases();
	replay();
	concurrent();
	parallel_replay();
	scheduling();
	merging();
	pipeline();
	caches();
	replacement();
	pressure();
	reserved_and_random();
	puts("event_ftl: checks passed");
}
