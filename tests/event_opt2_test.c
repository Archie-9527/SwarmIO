// SPDX-License-Identifier: GPL-2.0-only
/* Opt2 tests: every optimization is compared with its disabled control path.
 * The channel-local engine intentionally supports the no-Stage4 case only. */
#define _POSIX_C_SOURCE 200809L
#include "event.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

enum { TRACE_N = 1024, MT_N = 2048 };
#define MAX_CHANNELS 8

struct run_result {
	u64 targets[MT_N];
	struct rftl_event_stats s;
	u64 pcie_free, host_reads, host_bytes;
	u64 pcie_busy_ns, pcie_wait_ns, model_latency_ns, max_model_latency_ns;
	struct rftl_stats cs[MAX_CHANNELS];
};

static struct run_result res[12];

static struct rftl_geometry geometry(u32 channels)
{
	struct rftl_geometry g = {
		.num_channels = channels, .luns_per_channel = 2, .planes_per_lun = 1,
		.blocks_per_plane = 8, .flash_pages_per_block = 256,
		.logical_page_bytes = 4096, .flash_page_bytes = 16384,
		.nand_read_ns = 4000, .controller_and_mapping_ns = 500,
		.channel_bytes_per_sec = 2048000000ULL,
		.pcie_bytes_per_sec = 64000000000ULL,
		.enable_page_coalescing = true, .enable_page_buffer = true,
		.enable_inflight_merge = true, .layout = RFTL_CHANNEL_FIRST,
		.mapping_seed = 42, .nand_output_granularity_bytes = 512,
	};

	return g;
}

static struct rftl_options base_options(void)
{
	struct rftl_options o = RFTL_OPTIONS_DEFAULT;

	o.event_driven = true;
	o.parallel_channels = false;
	o.event_pool_entries = 4096;
	o.dram_cache_capacity_mb = 1;
	o.l2p_cache_capacity_kb = 32;
	return o;
}

static struct rftl_options staged_options(void)
{
	struct rftl_options o = base_options();

	o.ready_first = true;
	o.enable_channel_backfill = true;
	o.enable_pending_merge = true;
	o.enable_output_coalescing = true;
	o.enable_nand_pipeline = true;
	o.page_buffer_slots = 2;
	o.nand_command_ns = 50;
	return o;
}

static struct rftl_options local_staged_options(void)
{
	struct rftl_options o = staged_options();

	o.channel_local = true;
	o.worker_count = 1;
	o.event_batch = true;
	o.single_page_fastpath = true;
	o.pcie_batch = true;
	o.pcie_batch_size = 2;
	return o;
}

static u32 draw(u32 *r)
{
	u32 a = *r;

	a ^= a << 13;
	a ^= a >> 17;
	a ^= a << 5;
	return *r = a;
}

static void copy_result(struct read_ftl *f, struct run_result *r)
{
	u32 i;

	rftl_event_snapshot(f, &r->s);
	r->pcie_free = f->pcie_free;
	r->host_reads = f->host_reads;
	r->host_bytes = f->host_bytes;
	r->pcie_busy_ns = f->pcie_busy_ns;
	r->pcie_wait_ns = f->pcie_wait_ns;
	r->model_latency_ns = f->model_latency_ns;
	r->max_model_latency_ns = f->max_model_latency_ns;
	memset(r->cs, 0, sizeof(r->cs));
	for (i = 0; i < f->g.num_channels; i++)
		r->cs[i] = f->channels[i].stats;
}

static void assert_drained(struct read_ftl *f, struct run_result *r, u32 n)
{
	u64 groups = 0;
	u32 i;

	for (i = 0; i < f->g.num_channels; i++)
		groups += r->cs[i].groups;
	assert(r->s.submitted == n && r->s.completed == n && r->host_reads == n);
	assert(!r->s.pending && !r->s.active && groups);
	for (i = 0; i < n; i++)
		assert(r->targets[i]);
}

static void submit_trace(struct read_ftl *f, u32 seed, int fixed_512, u64 *targets,
			 u32 n, int advance)
{
	u32 i, rng = seed + 1;

	for (i = 0; i < n; i++) {
		u64 lba = draw(&rng) % (i % 3 ? 4096 : 65536);
		u32 bytes = fixed_512 ? 512 : 512 << (draw(&rng) % 4);
		u64 t = (u64)(i / 16) * 750;

		assert(rftl_submit(f, i / 8 % 4, lba, bytes, t, &targets[i]));
		if (advance && i % 16 == 15)
			rftl_advance(f, t + 600);
	}
}

static void run_trace(struct read_ftl *f, const struct rftl_geometry *g,
		      struct rftl_options o, u32 seed, int fixed_512,
		      struct run_result *r)
{
	assert(!rftl_init(f, g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(f, &o, 0, 0));
	submit_trace(f, seed, fixed_512, r->targets, TRACE_N, 1);
	rftl_advance(f, 100000000ULL);
	copy_result(f, r);
	assert_drained(f, r, TRACE_N);
}

#define SAME(field) assert(a->s.field == b->s.field)
static void compare_core(const struct run_result *a, const struct run_result *b,
			 u32 channels, int peaks, u32 n)
{
	assert(!memcmp(a->targets, b->targets, n * sizeof(*a->targets)));
	assert(a->pcie_free == b->pcie_free);
	assert(a->host_reads == b->host_reads && a->host_bytes == b->host_bytes);
	assert(a->pcie_busy_ns == b->pcie_busy_ns);
	assert(a->pcie_wait_ns == b->pcie_wait_ns);
	assert(a->model_latency_ns == b->model_latency_ns);
	assert(a->max_model_latency_ns == b->max_model_latency_ns);
	SAME(submitted);
	SAME(completed);
	SAME(retries);
	SAME(late_admissions);
	SAME(events);
	SAME(pending);
	SAME(pending_wait_ns);
	SAME(active);
	SAME(batch_merges);
	SAME(pending_merges);
	SAME(output_merges);
	SAME(backfills);
	SAME(bypasses);
	SAME(pipeline_reads);
	SAME(overlap_ns);
	SAME(command_ns);
	SAME(buffer_evictions);
	SAME(data_hits);
	SAME(data_misses);
	SAME(data_evictions);
	SAME(fill_merges);
	SAME(fill_bytes);
	SAME(map_hits);
	SAME(map_misses);
	SAME(map_evictions);
	SAME(map_penalty_ns);
	SAME(dram_read_bytes);
	SAME(dram_write_bytes);
	SAME(dram_wait_ns);
	SAME(dram_busy_ns);
	SAME(issue_checks);
	SAME(ready_checks);
	SAME(gap_checks);
	SAME(channel_runs);
	SAME(assisted_runs);
	SAME(pressure_stops);
	SAME(admission_delay_ns);
	SAME(max_admission_delay_ns);
	if (peaks) {
		SAME(peak_pending);
		SAME(peak_active);
	}
	assert(!memcmp(a->cs, b->cs, channels * sizeof(*a->cs)));
}

static void test_fastpath(void)
{
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = staged_options();
	struct read_ftl f;

	run_trace(&f, &g, o, 21, 1, &res[0]);
	rftl_destroy(&f);
	o.single_page_fastpath = true;
	run_trace(&f, &g, o, 21, 1, &res[1]);
	rftl_destroy(&f);
	compare_core(&res[0], &res[1], g.num_channels, 1, TRACE_N);
	assert(res[1].s.fastpath_reads == TRACE_N);
	assert(res[1].s.fastpath_lookups == TRACE_N);
	assert(!res[0].s.fastpath_reads && !res[0].s.fastpath_lookups);
}

static void test_event_batch(void)
{
	struct rftl_geometry g = geometry(4);
	struct rftl_options o = staged_options();
	struct read_ftl f;

	run_trace(&f, &g, o, 31, 0, &res[0]);
	rftl_destroy(&f);
	o.event_batch = true;
	run_trace(&f, &g, o, 31, 0, &res[1]);
	rftl_destroy(&f);
	compare_core(&res[0], &res[1], g.num_channels, 1, TRACE_N);
	assert(res[1].s.lookup_batches > 0);
	assert(res[1].s.lookup_batch_items == res[1].s.lookup_heap_saved);
	assert(res[1].s.lookup_heap_saved >= res[1].s.submitted);
	assert(res[1].s.max_lookup_depth > 0);
}

static void test_poll_budget(void)
{
	struct rftl_geometry g = geometry(4);
	struct rftl_options o = base_options();
	struct read_ftl f;
	struct rftl_event_stats s;
	u64 target[64];
	u32 i;

	o.event_batch = true;
	o.event_batch_size = 17;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 64; i++)
		assert(rftl_submit(&f, 0, i, 512, (u64)i * 10000, &target[i]));
	rftl_poll(&f, 10000000ULL);
	rftl_event_snapshot(&f, &s);
	assert(s.timestamps == 17 && s.budget_exhausted == 1);
	rftl_advance(&f, 100000000ULL);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == 64 && s.completed == 64 && !s.pending && !s.active);
	rftl_destroy(&f);
}

static void test_profile(void)
{
	struct rftl_geometry g = geometry(4);
	struct rftl_options o = staged_options();
	struct read_ftl f;
	struct rftl_event_stats s;
	/* Accumulate across multiple ticks on coarse monotonic clocks. */
	enum { N = 512 };
	u64 targets[N];
	u32 i;

	o.profile_events = true;
	o.measure_runtime = true;
	o.event_batch = true;
	o.single_page_fastpath = true;
	o.pcie_batch = true;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < N; i++)
		assert(rftl_submit(&f, i % 4, i, 512, (u64)(i / 8) * 750,
				   &targets[i]));
	rftl_advance(&f, 100000000ULL);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == N && s.completed == N);
	assert(s.profile_admit_calls > 0 && s.profile_heap_push_calls > 0);
	assert(s.profile_heap_pop_calls > 0);
	assert(s.profile_transition_calls == s.events);
	assert(s.profile_arbitrate_calls > 0 && s.profile_commit_calls > 0);
	assert(s.profile_publish_calls > 0 && s.profile_release_calls > 0);
	assert(s.timestamps > 0);
	assert(s.profile_admit_ns + s.profile_transition_ns +
		       s.profile_heap_push_ns + s.profile_heap_pop_ns +
		       s.profile_arbitrate_ns + s.profile_commit_ns +
		       s.profile_publish_ns + s.profile_release_ns > 0);
	rftl_destroy(&f);

	o.profile_events = false;
	o.measure_runtime = false;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 8; i++)
		assert(rftl_submit(&f, 0, i, 512, 0, &targets[i]));
	rftl_advance(&f, 100000000ULL);
	rftl_event_snapshot(&f, &s);
	assert(!s.profile_admit_calls && !s.profile_heap_push_calls &&
	       !s.profile_heap_pop_calls && !s.profile_transition_calls &&
	       !s.profile_arbitrate_calls && !s.profile_commit_calls &&
	       !s.profile_publish_calls && !s.profile_release_calls);
	rftl_destroy(&f);
}

static void test_pcie_batch(void)
{
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = staged_options();
	struct read_ftl f;

	run_trace(&f, &g, o, 41, 0, &res[0]);
	rftl_destroy(&f);
	o.pcie_batch = true;
	o.pcie_batch_size = 2;
	run_trace(&f, &g, o, 41, 0, &res[1]);
	rftl_destroy(&f);
	compare_core(&res[0], &res[1], g.num_channels, 1, TRACE_N);
	assert(res[0].s.pcie_batches == res[0].s.completed);
	assert(res[0].s.pcie_max_batch == 0);
	assert(res[1].s.pcie_batches > 0 && res[1].s.pcie_hosts == res[1].s.completed);
	assert(res[1].s.pcie_max_batch <= 2);
	assert(res[1].s.pcie_batches < res[0].s.pcie_batches);
}

static void test_channel_local(void)
{
	struct rftl_geometry g = geometry(3);
	struct rftl_options o = staged_options();
	struct read_ftl f;

	run_trace(&f, &g, o, 51, 0, &res[2]);
	rftl_destroy(&f);
	o.channel_local = true;
	o.worker_count = 1;
	run_trace(&f, &g, o, 51, 0, &res[3]);
	rftl_destroy(&f);
	compare_core(&res[2], &res[3], g.num_channels, 0, TRACE_N);
	assert(res[3].s.local_windows > 0);

	o.event_batch = true;
	o.single_page_fastpath = true;
	o.pcie_batch = true;
	o.pcie_batch_size = 2;
	run_trace(&f, &g, o, 51, 0, &res[4]);
	rftl_destroy(&f);
	compare_core(&res[2], &res[4], g.num_channels, 0, TRACE_N);
	assert(res[4].s.lookup_heap_saved > 0);
	assert(res[4].s.fastpath_reads > 0);
}

struct mt_ctx {
	struct read_ftl *f;
	u32 id;
	u32 workers;
	atomic_int stop;
	atomic_ullong *clock;
	atomic_ullong *shared_now;
	u64 now;
};

static void *poll_worker(void *arg)
{
	struct mt_ctx *c = arg;

	while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
		u64 now = c->shared_now ?
				  atomic_load_explicit(c->shared_now, memory_order_acquire) :
				  (c->clock ?
					   atomic_fetch_add_explicit(c->clock, 1000000,
								     memory_order_relaxed) :
					   c->now);

		rftl_poll_worker(c->f, now, c->id, c->workers);
		sched_yield();
	}
	return NULL;
}

static void wait_completed(struct read_ftl *f, u64 n)
{
	struct rftl_event_stats s;
	u64 spins = 0;

	for (;;) {
		rftl_event_snapshot(f, &s);
		if (s.completed == n)
			return;
		assert(++spins < 100000000ULL);
		sched_yield();
	}
}

/* Submit all requests first, then let four static owners close one common
 * window. The control engine advances the same fixed input in one call. */
static void test_local_multi_exact(void)
{
	struct rftl_geometry g = geometry(5);
	struct rftl_options local_o = staged_options();
	struct rftl_options ctrl_o = staged_options();
	struct read_ftl f, ctrl;
	struct mt_ctx ctx[4];
	pthread_t th[4];
	u32 i;

	local_o.event_pool_entries = 8192;
	local_o.channel_local = true;
	local_o.worker_count = 4;
	local_o.event_batch = true;
	local_o.single_page_fastpath = true;
	local_o.pcie_batch = true;
	local_o.pcie_batch_size = 2;
	local_o.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	local_o.bulk_reclaim = true;
	local_o.lookup_ordered_append = true;
	local_o.local_accounting = true;
	local_o.generation_fast_poll = true;
	local_o.pcie_cross_ready_batch = true;
	ctrl_o.event_pool_entries = 8192;

	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &local_o, 0, 0));
	submit_trace(&f, 71, 1, res[1].targets, MT_N, 0);
	for (i = 0; i < 4; i++) {
		ctx[i] = (struct mt_ctx){ .f = &f, .id = i, .workers = 4,
					  .now = 100000000ULL };
		atomic_init(&ctx[i].stop, 0);
		assert(!pthread_create(&th[i], NULL, poll_worker, &ctx[i]));
	}
	wait_completed(&f, MT_N);
	for (i = 0; i < 4; i++)
		atomic_store_explicit(&ctx[i].stop, 1, memory_order_relaxed);
	for (i = 0; i < 4; i++)
		pthread_join(th[i], NULL);
	copy_result(&f, &res[1]);
	assert_drained(&f, &res[1], MT_N);
	rftl_destroy(&f);

	assert(!rftl_init(&ctrl, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&ctrl, &ctrl_o, 0, 0));
	submit_trace(&ctrl, 71, 1, res[0].targets, MT_N, 0);
	rftl_advance(&ctrl, 100000000ULL);
	copy_result(&ctrl, &res[0]);
	assert_drained(&ctrl, &res[0], MT_N);
	rftl_destroy(&ctrl);

	compare_core(&res[0], &res[1], g.num_channels, 0, MT_N);
}

static void test_local_free_competition(void)
{
	struct rftl_geometry g = geometry(5);
	struct rftl_options o = staged_options();
	struct read_ftl f;
	struct mt_ctx ctx[4];
	struct rftl_event_stats s;
	pthread_t th[4];
	atomic_ullong clock = 100000000ULL;
	u64 targets[4096];
	u32 i, submitted = 0;
	u64 spins = 0;

	o.channel_local = true;
	o.worker_count = 4;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 4; i++) {
		ctx[i] = (struct mt_ctx){ .f = &f, .id = i, .workers = 4,
					  .clock = &clock };
		atomic_init(&ctx[i].stop, 0);
		assert(!pthread_create(&th[i], NULL, poll_worker, &ctx[i]));
	}
	while (submitted < 4096) {
		if (rftl_submit(&f, submitted % 4, submitted % 4096, 512,
				(u64)(submitted / 16) * 750, &targets[submitted])) {
			submitted++;
		} else {
			assert(++spins < 100000000ULL);
			sched_yield();
		}
	}
	wait_completed(&f, submitted);
	for (i = 0; i < 4; i++)
		atomic_store_explicit(&ctx[i].stop, 1, memory_order_relaxed);
	for (i = 0; i < 4; i++)
		pthread_join(th[i], NULL);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == 4096 && s.completed == 4096);
	assert(f.host_reads == 4096 && !s.pending && !s.active);
	for (i = 0; i < 4096; i++)
		assert(targets[i]);
	rftl_reset(&f);
	rftl_event_snapshot(&f, &s);
	assert(!s.submitted && !s.completed && !s.pending && !s.active);
	rftl_destroy(&f);
}

static void test_completion_modes(void)
{
	struct rftl_geometry g = geometry(4);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;

	run_trace(&f, &g, o, 81, 0, &res[5]);
	rftl_destroy(&f);
	o.completion_mode = RFTL_COMPLETION_PRIVATE_SORT;
	run_trace(&f, &g, o, 81, 0, &res[6]);
	rftl_destroy(&f);
	o.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	run_trace(&f, &g, o, 81, 0, &res[7]);
	rftl_destroy(&f);
	compare_core(&res[5], &res[6], g.num_channels, 0, TRACE_N);
	compare_core(&res[5], &res[7], g.num_channels, 0, TRACE_N);
	assert(res[6].s.completion_records_private > 0);
	assert(res[7].s.completion_records_private > 0);
	assert(res[6].s.completion_lock_calls < res[5].s.completion_lock_calls);
	assert(res[7].s.completion_lock_calls < res[5].s.completion_lock_calls);

	/* All 512 B requests are single-fragment: private modes must not touch
	 * the shared completion lock at all. */
	o.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	o.event_batch = true;
	o.single_page_fastpath = true;
	run_trace(&f, &g, o, 82, 1, &res[6]);
	rftl_destroy(&f);
	assert(res[6].s.completion_lock_calls == 0);
	assert(res[6].s.completion_records_private == TRACE_N);
	assert(!res[6].s.completion_records_slow);
	assert(!res[6].s.completion_records_shared);
}

static void test_opt3_switches(void)
{
	struct rftl_geometry g = geometry(4);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;
	u64 base_locks;

	o.pcie_batch_size = 64;
	run_trace(&f, &g, o, 83, 0, &res[8]);
	rftl_destroy(&f);
	base_locks = res[8].s.pcie_lock_calls;
	assert(base_locks > 0);

	o.bulk_reclaim = true;
	run_trace(&f, &g, o, 83, 0, &res[9]);
	rftl_destroy(&f);
	compare_core(&res[8], &res[9], g.num_channels, 0, TRACE_N);
	assert(res[9].s.bulk_reclaims > 0 && res[9].s.reclaim_jobs > 0);
	o.bulk_reclaim = false;

	o.lookup_ordered_append = true;
	run_trace(&f, &g, o, 83, 0, &res[9]);
	rftl_destroy(&f);
	compare_core(&res[8], &res[9], g.num_channels, 0, TRACE_N);
	assert(res[9].s.lookup_ordered_appends > 0);
	o.lookup_ordered_append = false;

	o.local_accounting = true;
	run_trace(&f, &g, o, 83, 0, &res[9]);
	rftl_destroy(&f);
	compare_core(&res[8], &res[9], g.num_channels, 0, TRACE_N);
	assert(res[9].s.peak_pending_at_boundary > 0);
	o.local_accounting = false;

	o.pcie_cross_ready_batch = true;
	run_trace(&f, &g, o, 83, 0, &res[9]);
	rftl_destroy(&f);
	compare_core(&res[8], &res[9], g.num_channels, 0, TRACE_N);
	assert(res[9].s.pcie_lock_calls < base_locks);
	o.pcie_cross_ready_batch = false;
}

static void run_reverse_arrivals(struct read_ftl *f, const struct rftl_geometry *g,
				 struct rftl_options o, struct run_result *r)
{
	u32 i;

	assert(!rftl_init(f, g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(f, &o, 0, 0));
	for (i = 0; i < TRACE_N; i++) {
		u64 arrival = (u64)(TRACE_N - i) * 1000;

		assert(rftl_submit(f, 0, i, 512, arrival, &r->targets[i]));
	}
	rftl_advance(f, 100000000ULL);
	copy_result(f, r);
	assert_drained(f, r, TRACE_N);
}

static void test_lookup_unordered_fallback(void)
{
	struct rftl_geometry g = geometry(4);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;

	run_reverse_arrivals(&f, &g, o, &res[10]);
	rftl_destroy(&f);
	o.lookup_ordered_append = true;
	run_reverse_arrivals(&f, &g, o, &res[11]);
	rftl_destroy(&f);
	compare_core(&res[10], &res[11], g.num_channels, 0, TRACE_N);
	assert(res[11].s.lookup_fallback_sorts > 0);
	assert(res[11].s.lookup_sort_then_merge_batches > 0);
	assert(!res[10].s.lookup_ordered_appends);
}

static void test_heap_capacity(void)
{
	struct rftl_geometry g = geometry(1);
	struct rftl_options o = staged_options();
	struct read_ftl f;
	struct rftl_event_stats s;
	u64 target[256];
	u32 i;

	o.event_pool_entries = 256;
	o.channel_local = true;
	o.worker_count = 1;
	o.nand_command_ns = 100;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 256; i++)
		assert(rftl_submit(&f, 0, i, 512, (u64)i * 10000, &target[i]));
	rftl_advance(&f, 100000000ULL);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == 256 && s.completed == 256);
	assert(!s.pending && !s.active && !s.heap_overflow);
	rftl_destroy(&f);
}

static void test_quiesce_block(void)
{
	struct rftl_geometry g = geometry(4);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;
	struct rftl_event_stats s;
	u64 target[8];
	u64 extra_target;
	u32 i;

	o.worker_count = 1;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 8; i++)
		assert(rftl_submit(&f, 0, i, 512, 0, &target[i]));
	assert(rftl_event_is_local(&f));
	rftl_event_quiesce(&f, true);
	assert(!rftl_submit(&f, 0, 8, 512, 0, &extra_target));
	rftl_poll_worker(&f, 100000000ULL, 0, 1);
	rftl_event_snapshot(&f, &s);
	assert(!s.completed && !f.host_reads);
	/* Normal unload enables drain: already admitted work completes while new
	 * admission remains blocked. Admin pause/reset keeps the stricter path. */
	rftl_event_drain(&f, true);
	rftl_poll_worker(&f, 100000000ULL, 0, 1);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == 8 && s.completed == 8);
	assert(!s.pending && !s.active);
	rftl_event_drain(&f, false);
	rftl_event_quiesce(&f, false);
	assert(rftl_submit(&f, 0, 8, 512, 0, &extra_target));
	rftl_poll_worker(&f, 200000000ULL, 0, 1);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == 9 && s.completed == 9 && f.host_reads == 9);
	assert(!s.pending && !s.active);
	rftl_destroy(&f);
}

static void test_quiesce_drain_multi_owner(void)
{
	enum { N = 32 };
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;
	struct rftl_event_stats s;
	struct mt_ctx ctx[4];
	pthread_t th[4];
	atomic_ullong clock = 100000000ULL;
	u64 targets[N], extra;
	u32 i;

	o.event_pool_entries = 8192;
	o.worker_count = 4;
	o.event_batch = true;
	o.lookup_ordered_append = true;
	o.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	o.generation_fast_poll = true;
	o.owner_lookup_flush = true;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < N; i++)
		assert(rftl_submit(&f, i % 4, i, 512, 0, &targets[i]));
	rftl_event_quiesce(&f, true);
	assert(!rftl_submit(&f, 0, 1024, 512, 0, &extra));
	rftl_event_drain(&f, true);
	for (i = 0; i < 4; i++) {
		ctx[i] = (struct mt_ctx){ .f = &f, .id = i, .workers = 4,
					  .clock = &clock };
		atomic_init(&ctx[i].stop, 0);
		assert(!pthread_create(&th[i], NULL, poll_worker, &ctx[i]));
	}
	wait_completed(&f, N);
	for (i = 0; i < 4; i++)
		atomic_store_explicit(&ctx[i].stop, 1, memory_order_relaxed);
	for (i = 0; i < 4; i++)
		pthread_join(th[i], NULL);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == N && s.completed == N && f.host_reads == N);
	assert(!s.pending && !s.active);
	for (i = 0; i < N; i++)
		assert(targets[i]);
	rftl_event_drain(&f, false);
	rftl_event_quiesce(&f, false);
	rftl_destroy(&f);
}

static void test_local_multi_windows(void)
{
	enum { ROUNDS = 8, BATCH = 128 };
	struct rftl_geometry g = geometry(5);
	struct rftl_options local_o = staged_options();
	struct rftl_options ctrl_o = staged_options();
	struct read_ftl f, ctrl;
	struct mt_ctx ctx[4];
	pthread_t th[4];
	atomic_ullong shared_now = 0;
	u32 i, r, j, n = 0, rng = 91;

	local_o.event_pool_entries = 8192;
	local_o.channel_local = true;
	local_o.worker_count = 4;
	local_o.event_batch = true;
	local_o.single_page_fastpath = true;
	local_o.pcie_batch = true;
	local_o.pcie_batch_size = 4;
	local_o.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	local_o.bulk_reclaim = true;
	local_o.lookup_ordered_append = true;
	local_o.local_accounting = true;
	local_o.generation_fast_poll = true;
	local_o.pcie_cross_ready_batch = true;
	ctrl_o.event_pool_entries = 8192;

	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &local_o, 0, 0));
	assert(!rftl_init(&ctrl, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&ctrl, &ctrl_o, 0, 0));
	for (i = 0; i < 4; i++) {
		ctx[i] = (struct mt_ctx){ .f = &f, .id = i, .workers = 4,
					  .shared_now = &shared_now };
		atomic_init(&ctx[i].stop, 0);
		assert(!pthread_create(&th[i], NULL, poll_worker, &ctx[i]));
	}
	for (r = 0; r < ROUNDS; r++) {
		u64 dprev = (u64)r * 10000000ULL;
		u64 dnew = (u64)(r + 1) * 10000000ULL;

		for (j = 0; j < BATCH; j++) {
			u64 lba = draw(&rng) % 4096;
			u32 bytes = 512 << (draw(&rng) % 4);
			u64 arrival = dprev + 10000 + (u64)(j / 8) * 100;

			assert(rftl_submit(&f, j / 8 % 4, lba, bytes, arrival,
					   &res[1].targets[n]));
			assert(rftl_submit(&ctrl, j / 8 % 4, lba, bytes, arrival,
					   &res[0].targets[n]));
			n++;
		}
		atomic_store_explicit(&shared_now, dnew, memory_order_release);
		rftl_advance(&ctrl, dnew);
		wait_completed(&f, n);
	}
	for (i = 0; i < 4; i++)
		atomic_store_explicit(&ctx[i].stop, 1, memory_order_relaxed);
	for (i = 0; i < 4; i++)
		pthread_join(th[i], NULL);
	copy_result(&f, &res[1]);
	copy_result(&ctrl, &res[0]);
	assert_drained(&f, &res[1], n);
	assert_drained(&ctrl, &res[0], n);
	compare_core(&res[0], &res[1], g.num_channels, 0, n);
	rftl_destroy(&f);
	rftl_destroy(&ctrl);
}

/* P0 regression: the optimistic idle path must not read mutable calendars.
 * Several real polling threads race window opens, heap updates and closures
 * while submissions continuously arrive. */
static void test_generation_fast_poll_concurrency(void)
{
	enum { ROUNDS = 64, BATCH = 32 };
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;
	struct mt_ctx ctx[4];
	struct rftl_event_stats s;
	pthread_t th[4];
	atomic_ullong shared_now = 0;
	u64 target[ROUNDS * BATCH];
	u32 i, r, j, n = 0;

	o.event_pool_entries = 8192;
	o.worker_count = 4;
	o.event_batch = true;
	o.lookup_ordered_append = true;
	o.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	o.generation_fast_poll = true;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 4; i++) {
		ctx[i] = (struct mt_ctx){ .f = &f, .id = i, .workers = 4,
					  .shared_now = &shared_now };
		atomic_init(&ctx[i].stop, 0);
		assert(!pthread_create(&th[i], NULL, poll_worker, &ctx[i]));
	}
	for (r = 0; r < ROUNDS; r++) {
		for (j = 0; j < BATCH; j++) {
			atomic_store_explicit(&shared_now,
					      (u64)(r + 1) * 10000000ULL,
					      memory_order_release);
			assert(rftl_submit(&f, j % 4, (r * BATCH + j) % 32768,
					   512, (u64)r * 5000000ULL + j,
					   &target[n++]));
		}
		/* A window may open while the batch is still arriving and clamp
		 * a late lookup to that window's deadline. Advance beyond the
		 * resulting NAND/PCIe tail so this wait can observe the drain. */
		atomic_store_explicit(&shared_now,
				      (u64)(r + 1) * 10000000ULL + 10000000ULL,
				      memory_order_release);
		wait_completed(&f, n);
	}
	for (i = 0; i < 4; i++)
		atomic_store_explicit(&ctx[i].stop, 1, memory_order_relaxed);
	for (i = 0; i < 4; i++)
		pthread_join(th[i], NULL);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == n && s.completed == n && f.host_reads == n);
	assert(!s.pending && !s.active);
	assert(s.local_worker_polls > 0);
	assert(!s.heap_overflow);
	rftl_destroy(&f);
}

static void test_poll_accounting(void)
{
	struct rftl_geometry g = geometry(4);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;
	struct rftl_event_stats s;
	u32 i;

	o.worker_count = 4;
	o.generation_fast_poll = true;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 7; i++)
		rftl_poll_worker(&f, 100000000ULL, i % 3, 4);
	for (i = 0; i < 5; i++)
		rftl_poll_worker(&f, 100000000ULL, 3, 4);
	rftl_event_snapshot(&f, &s);
	assert(s.local_worker_polls == 12);
	rftl_reset(&f);
	rftl_event_snapshot(&f, &s);
	assert(s.local_worker_polls == 0);
	rftl_destroy(&f);
}

static void test_owner_lookup_flush(void)
{
	enum { N = 64 };
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options();
	struct rftl_options ctrl_o;
	struct read_ftl f, ctrl;
	struct mt_ctx ctx[4];
	struct rftl_event_stats s;
	pthread_t th[4];
	atomic_ullong shared_now = 0;
	u64 targets[N];
	u32 i;

	o.event_pool_entries = 8192;
	o.worker_count = 4;
	o.event_batch = true;
	o.lookup_ordered_append = true;
	o.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	o.generation_fast_poll = true;
	o.owner_lookup_flush = true;
	ctrl_o = o;
	ctrl_o.owner_lookup_flush = false;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < N; i++)
		assert(rftl_submit(&f, i % 4, i, 512, 10000000ULL,
				   &targets[i]));
	for (i = 0; i < 4; i++) {
		ctx[i] = (struct mt_ctx){ .f = &f, .id = i, .workers = 4,
					  .shared_now = &shared_now };
		atomic_init(&ctx[i].stop, 0);
		assert(!pthread_create(&th[i], NULL, poll_worker, &ctx[i]));
	}
	/* Let a window open and leave its future LOOKUP entries in the owner's
	 * pending list. No new submission follows: the pending timestamp alone
	 * must make the next window eligible. */
	for (i = 0; i < 100; i++)
		sched_yield();
	atomic_store_explicit(&shared_now, 20000000ULL, memory_order_release);
	wait_completed(&f, N);
	for (i = 0; i < 4; i++)
		atomic_store_explicit(&ctx[i].stop, 1, memory_order_relaxed);
	for (i = 0; i < 4; i++)
		pthread_join(th[i], NULL);
	copy_result(&f, &res[10]);
	rftl_event_snapshot(&f, &s);
	assert(s.lookup_owner_flushes > 0);
	assert(s.submitted == N && s.completed == N && !s.pending && !s.active);
	rftl_destroy(&f);

	assert(!rftl_init(&ctrl, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&ctrl, &ctrl_o, 0, 0));
	for (i = 0; i < N; i++)
		assert(rftl_submit(&ctrl, i % 4, i, 512, 10000000ULL,
				   &targets[i]));
	rftl_advance(&ctrl, 20000000ULL);
	copy_result(&ctrl, &res[11]);
	assert_drained(&ctrl, &res[11], N);
	compare_core(&res[11], &res[10], g.num_channels, 0, N);
	assert(!res[11].s.lookup_owner_flushes);
	rftl_destroy(&ctrl);
}

static void test_direct_dispatch_parity(void)
{
	enum { N = 768 };
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options();
	struct rftl_options ctrl_o;
	struct read_ftl f, ctrl;
	u32 i, now = 0;

	o.event_pool_entries = 8192;
	o.worker_count = 1;
	o.event_batch = true;
	o.lookup_ordered_append = true;
	o.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	o.owner_lookup_flush = true;
	o.direct_channel_dispatch = true;
	o.dispatcher_count = 4;
	o.profile_events = true;
	ctrl_o = o;
	ctrl_o.direct_channel_dispatch = false;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	assert(!rftl_init(&ctrl, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&ctrl, &ctrl_o, 0, 0));
	for (i = 0; i < N; i++) {
		u64 arrival = (u64)(N - i) * 1000ULL;
		u64 lba = i % 3 ? (i * 7) % 65536 : 1 + (i % 128);
		u32 bytes = !(i % 37) ? RFTL_MAX_IO :
			    (!(i % 7) ? 8192 : (!(i % 9) ? 4096 : 512));

		assert(rftl_submit(&f, i % 4, lba, bytes, arrival,
				   &res[8].targets[i]));
		assert(rftl_submit(&ctrl, i % 4, lba, bytes, arrival,
				   &res[7].targets[i]));
		if (i % 32 == 31) {
			now += 100000000ULL;
			rftl_advance(&f, now);
			rftl_advance(&ctrl, now);
		}
	}
	now += 100000000ULL;
	rftl_advance(&f, now);
	rftl_advance(&ctrl, now);
	copy_result(&f, &res[8]);
	copy_result(&ctrl, &res[7]);
	assert_drained(&f, &res[8], N);
	assert_drained(&ctrl, &res[7], N);
	compare_core(&res[7], &res[8], g.num_channels, 0, N);
	assert(res[8].s.direct_commits == N && res[8].s.direct_requests == N);
	assert(res[8].s.direct_entries > N);
	assert(res[8].s.direct_owner_entries == res[8].s.direct_entries);
	assert(!res[8].s.direct_pending_fragments);
	assert(res[8].s.direct_prepare_calls > 0);
	assert(res[8].s.direct_lock_calls > 0);
	assert(res[8].s.direct_prepare_ns + res[8].s.direct_lock_wait_ns +
		       res[8].s.direct_hold_ns > 0);
	assert(res[8].s.window_io_completed == N);
	assert(res[8].s.lookup_direct_batches > 0);
	assert(!res[7].s.direct_commits);
	rftl_destroy(&f);
	rftl_destroy(&ctrl);
}

enum { PROD_N = 96 };
struct producer_ctx {
	struct read_ftl *f;
	u32 id;
	atomic_int go;
	u64 targets[PROD_N];
	struct rftl_event_stats s;
};

static void *direct_producer(void *arg)
{
	struct producer_ctx *p = arg;
	u32 i;

	while (!atomic_load_explicit(&p->go, memory_order_acquire))
		sched_yield();
	for (i = 0; i < PROD_N; i++) {
		u64 arrival = (u64)(PROD_N - i) * 10000ULL + p->id;
		u64 lba = (i % 4) ? (i % 64) : (1 + 4096 + i % 1024);
		u32 bytes = (!(i % 31)) ? RFTL_MAX_IO :
			    (!(i % 7) ? 8192 : 512);
		u64 spins = 0;

		if (bytes == RFTL_MAX_IO)
			lba = 1 + (lba & ~4095ULL);
		while (!rftl_submit(p->f, p->id, lba, bytes, arrival,
				    &p->targets[i])) {
			assert(++spins < 100000000ULL);
			sched_yield();
		}
	}
	return NULL;
}

static void *batch_producer(void *arg)
{
	struct producer_ctx *p = arg;
	struct rftl_direct_read reads[RFTL_DIRECT_BATCH_MAX];
	u32 i = 0, k;

	while (!atomic_load_explicit(&p->go, memory_order_acquire))
		sched_yield();
	while (i < PROD_N) {
		u32 n = PROD_N - i;

		if (n > RFTL_DIRECT_BATCH_MAX)
			n = RFTL_DIRECT_BATCH_MAX;
		for (k = 0; k < n; k++) {
			p->targets[i + k] = 100 + i;
			reads[k] = (struct rftl_direct_read){
				.slba = (i + k) % 8, .target = &p->targets[i + k],
			};
		}
		if (rftl_direct_defer_read(p->f, p->id, reads[0].slba)) {
			sched_yield();
			continue;
		}
		k = rftl_submit_direct_batch(p->f, p->id, reads, n);
		if (!k)
			sched_yield();
		i += k;
	}
	return NULL;
}

/* Four real producer threads submit simultaneously through independent SPSC
 * Dispatcher queues while four owners advance overlapping windows. */
static void test_direct_four_producers(bool batched)
{
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;
	struct mt_ctx ctx[4];
	struct producer_ctx pc[4];
	struct rftl_event_stats s;
	pthread_t poll[4], prod[4];
	atomic_ullong clock = 100000000ULL;
	u32 i, j;

	o.event_pool_entries = 8192;
	o.worker_count = 4;
	o.event_batch = true;
	o.lookup_ordered_append = true;
	o.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	o.bulk_reclaim = true;
	o.local_accounting = true;
	o.generation_fast_poll = true;
	o.owner_lookup_flush = true;
	o.direct_channel_dispatch = true;
	o.dispatcher_count = 4;
	o.direct_batch_size = RFTL_DIRECT_BATCH_MAX;
	o.direct_retry_filter = batched;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 4; i++) {
		ctx[i] = (struct mt_ctx){ .f = &f, .id = i, .workers = 4,
					  .clock = &clock };
		atomic_init(&ctx[i].stop, 0);
		assert(!pthread_create(&poll[i], NULL, poll_worker, &ctx[i]));
	}
	for (i = 0; i < 4; i++) {
		pc[i] = (struct producer_ctx){ .f = &f, .id = i };
		atomic_init(&pc[i].go, 0);
		assert(!pthread_create(&prod[i], NULL, batched ? batch_producer : direct_producer,
				       &pc[i]));
	}
	for (i = 0; i < 4; i++)
		atomic_store_explicit(&pc[i].go, 1, memory_order_release);
	for (i = 0; i < 4; i++)
		pthread_join(prod[i], NULL);
	wait_completed(&f, 4 * PROD_N);
	for (i = 0; i < 4; i++)
		atomic_store_explicit(&ctx[i].stop, 1, memory_order_relaxed);
	for (i = 0; i < 4; i++)
		pthread_join(poll[i], NULL);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == 4 * PROD_N && s.completed == 4 * PROD_N);
	assert(f.host_reads == 4 * PROD_N && !s.pending && !s.active);
	if (batched)
		assert(s.direct_commits < 4 * PROD_N && s.direct_requests == 4 * PROD_N);
	else
		assert(s.direct_commits == 4 * PROD_N);
	assert(s.direct_entries == s.direct_owner_entries);
	assert(!s.direct_pending_fragments);
	assert(s.direct_peak_queue > 0);
	for (i = 0; i < 4; i++)
		for (j = 0; j < PROD_N; j++)
			assert(pc[i].targets[j]);
	assert(s.heap_overflow == 0);
	rftl_destroy(&f);
}

static void test_direct_queue_backpressure(void)
{
	enum { N = 512 };
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;
	struct rftl_event_stats s;
	u64 targets[N];
	u32 accepted = 0;
	u64 now = 10000000000ULL;
	u64 spins = 0;

	o.event_pool_entries = 8192;
	o.worker_count = 1;
	o.event_batch = true;
	o.owner_lookup_flush = true;
	o.direct_channel_dispatch = true;
	o.dispatcher_count = 1;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	while (accepted < N) {
		if (rftl_submit(&f, 0, 0, 512, (u64)accepted * 1000ULL,
				&targets[accepted])) {
			accepted++;
		} else {
			rftl_event_snapshot(&f, &s);
			if (!s.direct_queue_full)
				break;
			assert(++spins < 1000000ULL);
			now += 1000000000ULL;
			rftl_advance(&f, now);
		}
	}
	assert(accepted == N);
	rftl_event_snapshot(&f, &s);
	assert(s.direct_queue_full > 0 && s.direct_retries > 0);
	now += 1000000000ULL;
	rftl_advance(&f, now);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == N && s.completed == N && f.host_reads == N);
	assert(!s.direct_pending_fragments && !s.pending && !s.active);
	assert(s.direct_entries == s.direct_owner_entries);
	for (u32 i = 0; i < N; i++)
		assert(targets[i]);
	rftl_destroy(&f);
}

static void test_direct_reset_drain(void)
{
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;
	struct rftl_event_stats s;
	u64 targets[32];
	u32 i;

	o.event_pool_entries = 8192;
	o.worker_count = 4;
	o.event_batch = true;
	o.owner_lookup_flush = true;
	o.direct_channel_dispatch = true;
	o.dispatcher_count = 4;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 16; i++)
		assert(rftl_submit(&f, i % 4, i, 512, 0, &targets[i]));
	rftl_event_quiesce(&f, true);
	rftl_poll_worker(&f, 100000000ULL, 0, 4);
	rftl_event_snapshot(&f, &s);
	assert(s.direct_pending_fragments == 16 && s.submitted == 16);
	assert(!s.completed);
	rftl_reset(&f);
	rftl_event_snapshot(&f, &s);
	assert(!s.submitted && !s.completed && !s.direct_pending_fragments);
	assert(!s.direct_commits && !s.direct_entries);
	rftl_event_quiesce(&f, false);
	for (i = 0; i < 8; i++)
		assert(rftl_submit(&f, i % 4, i, 512, 0, &targets[i]));
	rftl_advance(&f, 100000000ULL);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == 8 && s.completed == 8 && f.host_reads == 8);
	assert(!s.direct_pending_fragments && !s.pending && !s.active);
	rftl_destroy(&f);
}

static void test_direct_quiesce_drain(void)
{
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;
	struct rftl_event_stats s;
	u64 targets[16], extra;
	u32 i;

	o.event_pool_entries = 8192;
	o.worker_count = 1;
	o.event_batch = true;
	o.owner_lookup_flush = true;
	o.direct_channel_dispatch = true;
	o.dispatcher_count = 1;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 16; i++)
		assert(rftl_submit(&f, 0, i, 512, 0, &targets[i]));
	rftl_event_quiesce(&f, true);
	assert(!rftl_submit(&f, 0, 100, 512, 0, &extra));
	rftl_poll_worker(&f, 100000000ULL, 0, 1);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == 16 && !s.completed && s.direct_pending_fragments == 16);
	/* Normal unload draining opens windows/calendars for these committed
	 * direct entries; admission stays closed. */
	rftl_event_drain(&f, true);
	rftl_poll_worker(&f, 100000000ULL, 0, 1);
	rftl_event_snapshot(&f, &s);
	assert(s.submitted == 16 && s.completed == 16 && f.host_reads == 16);
	assert(!s.direct_pending_fragments && !s.pending && !s.active);
	for (i = 0; i < 16; i++)
		assert(targets[i]);
	rftl_event_drain(&f, false);
	rftl_event_quiesce(&f, false);
	rftl_destroy(&f);
}

static void test_direct_validation(void)
{
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;

	o.worker_count = 4;
	o.event_batch = true;
	o.owner_lookup_flush = false;
	o.direct_channel_dispatch = true;
	o.dispatcher_count = 4;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(rftl_event_init(&f, &o, 0, 0) == -22);
	rftl_destroy(&f);
	o.owner_lookup_flush = true;
	o.dispatcher_count = 0;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(rftl_event_init(&f, &o, 0, 0) == -22);
	rftl_destroy(&f);
	o.dispatcher_count = 4;
	o.channel_local = false;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(rftl_event_init(&f, &o, 0, 0) == -22);
	rftl_destroy(&f);
	o = local_staged_options();
	o.worker_count = 1;
	o.event_batch = true;
	o.owner_lookup_flush = true;
	o.direct_channel_dispatch = true;
	o.dispatcher_count = 1;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	{
		u64 target;

		assert(!rftl_submit(&f, 1, 0, 512, 0, &target));
	}
	rftl_destroy(&f);
}

static void *nand_poll_worker(void *arg)
{
	struct mt_ctx *c = arg;

	while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
		u64 now = atomic_fetch_add_explicit(c->clock, 1000000,
						    memory_order_relaxed);

		rftl_nand_poll_worker(c->f, now, c->id, c->workers);
		sched_yield();
	}
	return NULL;
}

static void *coordinator_poll_worker(void *arg)
{
	struct mt_ctx *c = arg;

	while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
		u64 now = atomic_fetch_add_explicit(c->clock, 1000000,
						    memory_order_relaxed);

		rftl_coordinator_poll(c->f, now);
		sched_yield();
	}
	return NULL;
}

static void test_dedicated_roles(void)
{
	enum { N = 256 };
	struct role_combo {
		bool nand, coordinator, direct;
		u32 owners;
	} combos[] = {
		{ false, false, false, 4 },
		{ false, true, false, 4 },
		{ true, false, false, 4 },
		{ true, true, false, 4 },
		{ false, true, false, 1 },
		{ true, true, false, 1 },
		{ true, true, true, 4 },
	};
	struct rftl_geometry g = geometry(8);
	struct rftl_options base = local_staged_options();
	struct rftl_options o;
	struct read_ftl f;
	struct rftl_event_stats s;
	atomic_ullong clock = 100000000ULL;
	u32 c, i;

	base.event_pool_entries = 8192;
	base.event_batch = true;
	base.lookup_ordered_append = true;
	base.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	base.bulk_reclaim = true;
	base.generation_fast_poll = true;
	base.owner_lookup_flush = true;
	base.worker_count = 4;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &base, 0, 0));
	for (i = 0; i < N; i++) {
		u64 lba = (i % 5) ? i % 64 : 1 + (i % 1024);
		u32 bytes = !(i % 29) ? RFTL_MAX_IO :
			    (!(i % 7) ? 8192 : 512);

		assert(rftl_submit(&f, i % 4, lba, bytes,
				   (u64)(N - i) * 1000ULL,
				   &res[0].targets[i]));
	}
	rftl_advance(&f, 1000000000000ULL);
	copy_result(&f, &res[0]);
	assert_drained(&f, &res[0], N);
	rftl_destroy(&f);

	for (c = 0; c < sizeof(combos) / sizeof(combos[0]); c++) {
		struct mt_ctx ctx[4], coord_ctx;
		pthread_t th[4], coord_th;
		u32 owners = combos[c].owners;

		o = base;
		o.worker_count = owners;
		o.dedicated_nand_workers = combos[c].nand;
		o.nand_workers = combos[c].nand ? owners : 0;
		o.dedicated_coordinator = combos[c].coordinator;
		o.direct_channel_dispatch = combos[c].direct;
		o.dispatcher_count = combos[c].direct ? 4 : 0;
		assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
		assert(!rftl_event_init(&f, &o, 0, 0));
		for (i = 0; i < N; i++) {
			u64 lba = (i % 5) ? i % 64 : 1 + (i % 1024);
			u32 bytes = !(i % 29) ? RFTL_MAX_IO :
				    (!(i % 7) ? 8192 : 512);

			assert(rftl_submit(&f, i % 4, lba, bytes,
					   (u64)(N - i) * 1000ULL,
					   &res[1].targets[i]));
		}
		for (i = 0; i < owners; i++) {
			ctx[i] = (struct mt_ctx){ .f = &f, .id = i,
						  .workers = owners,
						  .clock = &clock };
			atomic_init(&ctx[i].stop, 0);
			assert(!pthread_create(&th[i], NULL,
					       combos[c].nand ?
					       nand_poll_worker : poll_worker,
					       &ctx[i]));
		}
		if (combos[c].coordinator) {
			coord_ctx = (struct mt_ctx){ .f = &f, .clock = &clock };
			atomic_init(&coord_ctx.stop, 0);
			assert(!pthread_create(&coord_th, NULL,
					       coordinator_poll_worker,
					       &coord_ctx));
		}
		wait_completed(&f, N);
		for (i = 0; i < owners; i++)
			atomic_store_explicit(&ctx[i].stop, 1,
					      memory_order_relaxed);
		for (i = 0; i < owners; i++)
			pthread_join(th[i], NULL);
		if (combos[c].coordinator) {
			atomic_store_explicit(&coord_ctx.stop, 1,
					      memory_order_relaxed);
			pthread_join(coord_th, NULL);
		}
		copy_result(&f, &res[1]);
		assert_drained(&f, &res[1], N);
		compare_core(&res[0], &res[1], g.num_channels, 0, N);
		rftl_event_snapshot(&f, &s);
		if (combos[c].coordinator) {
			assert(s.coordinator_polls > 0);
			assert(s.coordinator_batch_waits > 0);
			assert(s.local_windows < 32);
		}
		if (combos[c].direct) {
			assert(s.direct_commits == N);
			assert(s.direct_entries == s.direct_owner_entries);
		}
		rftl_destroy(&f);
	}
}

/* Same arrivals and cuts, including old future LOOKUPs and ties across
 * Dispatchers. Each full window exhausts the pool and wraps the lanes. */
static void test_batch_prefix_parity(void)
{
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options(), ref;
	struct read_ftl f, ctrl;
	struct rftl_direct_read batch[32];
	u32 i, k;

	o.event_pool_entries = 256;
	o.owner_lookup_flush = o.direct_channel_dispatch = true;
	o.dispatcher_count = 4;
	o.direct_batch_size = 32;
	o.profile_events = o.local_accounting = o.bulk_reclaim = true;
	o.lookup_ordered_append = true;
	o.completion_mode = RFTL_COMPLETION_PRIVATE_MERGE;
	ref = o;
	ref.direct_channel_dispatch = false;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	assert(!rftl_init(&ctrl, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&ctrl, &ref, 0, 0));
	for (i = 0; i < MT_N; i += 32) {
		u32 d = i / 32 % 4;
		u64 t = (i / 256 + 1ULL) * 10000000;

		for (k = 0; k < 32; k++) {
			u64 lba = ((i + k) * 37) % 4096;
			u64 arrival = t + (k % 3 ? 0 : 5000);

			res[1].targets[i + k] = arrival;
			batch[k] = (struct rftl_direct_read){ lba, &res[1].targets[i + k] };
			assert(rftl_submit(&ctrl, d, lba, 512, arrival, &res[0].targets[i + k]));
		}
		assert(rftl_submit_direct_batch(&f, d, batch, 32) == 32);
		if (i % 256 == 96) {
			rftl_advance(&f, t + 1000);
			rftl_advance(&ctrl, t + 1000);
		}
		if (i % 256 == 224) {
			assert(rftl_backpressured(&f));
			rftl_advance(&f, t + 9000000);
			rftl_advance(&ctrl, t + 9000000);
			assert(!rftl_backpressured(&f));
		}
	}
	copy_result(&ctrl, &res[0]);
	copy_result(&f, &res[1]);
	assert_drained(&f, &res[1], MT_N);
	compare_core(&res[0], &res[1], g.num_channels, 0, MT_N);
	assert(res[1].s.direct_commits == MT_N / 32);
	assert(res[1].s.direct_lock_calls == MT_N / 32);
	assert(res[1].s.direct_owner_entries == MT_N);
	assert(res[1].s.reclaim_jobs == MT_N);
	rftl_destroy(&ctrl);
	rftl_destroy(&f);
}

/* Control the coordinator clock exactly. A full lane forces immediate
 * progress and unrelated lanes remain usable. A trickle must not reset
 * the deadline for the oldest pending request. */
static void test_coordinator_progress(void)
{
	struct rftl_geometry g = geometry(8);
	struct rftl_options o = local_staged_options();
	struct read_ftl f;
	struct rftl_event_stats s;
	struct rftl_direct_read batch[32];
	u64 targets[72];
	atomic_ullong clock = 0;
	struct mt_ctx ctx[8];
	pthread_t threads[8];
	u32 i, k;

	o.owner_lookup_flush = o.direct_channel_dispatch = true;
	o.dispatcher_count = 4;
	o.direct_batch_size = 32;
	o.worker_count = o.nand_workers = 8;
	o.dedicated_nand_workers = o.dedicated_coordinator = true;
	o.generation_fast_poll = o.event_active_poll = true;
	o.direct_retry_filter = true;
	o.measure_runtime = true;
	o.coordinator_max_wait_ns = 100000;
	assert(!rftl_init(&f, &g, 1ULL << 30, 0, true, 4));
	assert(!rftl_event_init(&f, &o, 0, 0));
	for (i = 0; i < 8; i++) {
		ctx[i] = (struct mt_ctx){ .f = &f, .id = i, .workers = 8, .clock = &clock };
		atomic_init(&ctx[i].stop, 0);
		assert(!pthread_create(&threads[i], NULL, nand_poll_worker, &ctx[i]));
	}
	for (i = 0; i < 64; i += 32) {
		for (k = 0; k < 32; k++) {
			targets[i+k] = 100;
			batch[k] = (struct rftl_direct_read){ 0, &targets[i+k] };
		}
		assert(rftl_submit_direct_batch(&f, 0, batch, 32) == (i ? 31 : 32));
	}
	assert(targets[63] == 100 && !rftl_backpressured(&f));
	for (i = 0; i < 1000; i++)
		assert(rftl_direct_defer_read(&f, 0, 0));
	assert(!rftl_direct_defer_read(&f, 1, 0));
	assert(!rftl_direct_defer_read(&f, 0, 32));
	assert(!rftl_direct_defer_read(&f, 0, ~0ULL));
	assert(!rftl_direct_defer_read(&f, 4, 0));
	assert(!rftl_submit_direct_batch(&f, 0, &batch[31], 1));
	assert(targets[63] == 100);
	assert(rftl_submit(&f, 1, 32, 512, 100, &targets[64]));
	assert(rftl_role_busy(&f));
	rftl_coordinator_poll(&f, 10000000);
	rftl_event_snapshot(&f, &s);
	assert(s.coordinator_pressure_opens == 1 && s.completed == 64);
	assert(!rftl_direct_defer_read(&f, 0, 0));
	assert(s.direct_retry_skips == 1000 && s.direct_batch_attempts == 3);
	assert(s.direct_empty_batches == 1 && s.direct_batch_prepared == 65);
	assert(s.direct_batch_accepted == 63);
	assert(!rftl_role_busy(&f));
	assert(rftl_submit(&f, 0, 0, 512, 100, &targets[63]));
	rftl_coordinator_poll(&f, 20000000);
	assert(rftl_submit(&f, 0, 1, 512, 101, &targets[65]));
	rftl_coordinator_poll(&f, 20099999);
	assert(!targets[63] && !targets[65]);
	rftl_coordinator_poll(&f, 20100000);
	rftl_event_snapshot(&f, &s);
	assert(s.completed == 66 && targets[63] && targets[65]);
	assert(s.advance_ns > 0 && s.window_open_ns + s.window_owners_ns +
	       s.window_merge_publish_ns + s.window_close_ns == s.advance_ns);
	assert(s.coordinator_timeout_opens == 1 && s.coordinator_hold_ns == 100000);
	assert(s.direct_queue_full == 2 && !s.direct_pending_fragments);
	assert(s.direct_requests == s.direct_owner_entries && !s.heap_overflow);
	for (i = 0; i < 8; i++) {
		atomic_store(&ctx[i].stop, 1);
		pthread_join(threads[i], NULL);
	}
	rftl_destroy(&f);
}

int main(void)
{
	test_fastpath();
	test_event_batch();
	test_poll_budget();
	test_profile();
	test_pcie_batch();
	test_channel_local();
	test_local_multi_exact();
	test_local_free_competition();
	test_completion_modes();
	test_opt3_switches();
	test_lookup_unordered_fallback();
	test_heap_capacity();
	test_quiesce_block();
	test_quiesce_drain_multi_owner();
	test_local_multi_windows();
	test_generation_fast_poll_concurrency();
	test_poll_accounting();
	test_owner_lookup_flush();
	test_direct_dispatch_parity();
	test_direct_four_producers(false);
	test_direct_four_producers(true);
	test_direct_queue_backpressure();
	test_direct_reset_drain();
	test_direct_quiesce_drain();
	test_direct_validation();
	test_dedicated_roles();
	test_batch_prefix_parity();
	test_coordinator_progress();
	puts("event opt2: checks passed");
	return 0;
}
