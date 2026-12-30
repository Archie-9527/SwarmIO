/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SWARMIO_FTL_EVENT_H
#define SWARMIO_FTL_EVENT_H

#include "model.h"

enum rftl_replace { RFTL_LRU, RFTL_FIFO, RFTL_RANDOM_WAY };
enum rftl_fill { RFTL_SECTORS, RFTL_LOGICAL, RFTL_PHYSICAL };
#define RFTL_DIRECT_QUEUE_ENTRIES 64U
#define RFTL_DIRECT_BATCH_MAX 32U
enum rftl_completion_mode {
	RFTL_COMPLETION_SHARED_SORT,
	RFTL_COMPLETION_PRIVATE_SORT,
	RFTL_COMPLETION_PRIVATE_MERGE
};

struct rftl_options {
	bool event_driven, ready_first, enable_channel_backfill;
	bool parallel_channels, pool_backpressure, measure_runtime;
	/* Opt2: independently selectable optimization paths. */
	bool channel_local, single_page_fastpath, event_batch, pcie_batch, profile_events;
	/* Opt3 audit follow-ups. */
	bool bulk_reclaim, lookup_ordered_append, local_accounting;
	bool generation_fast_poll, pcie_cross_ready_batch;
	/* Opt4: move per-Channel LOOKUP batch construction to its owner. */
	bool owner_lookup_flush;
	/* Opt4: dispatcher-owned SPSC queues feed static Channel owners. */
	bool direct_channel_dispatch;
	/* Opt4: independent NAND owners and an independent coordinator. */
	bool dedicated_nand_workers, dedicated_coordinator;
	enum rftl_completion_mode completion_mode;
	bool enable_pending_merge, enable_output_coalescing, enable_nand_pipeline;
	u32 page_buffer_slots, nand_command_ns, event_pool_entries;
	bool enable_dram_cache, enable_dram_fill_merge, enable_l2p_cache;
	bool enable_dram_timing, enable_dram_contention, reserved;
	u32 dram_cache_capacity_mb, dram_cache_line_bytes, dram_cache_ways, dram_cache_hit_ns;
	u32 l2p_cache_capacity_kb, l2p_cache_line_bytes, l2p_cache_ways;
	u32 l2p_cache_hit_ns, l2p_cache_miss_penalty_ns;
	u32 dram_read_latency_ns, dram_write_latency_ns;
	u64 dram_bandwidth_bytes_per_sec;
	enum rftl_replace data_policy, map_policy;
	enum rftl_fill fill;
	u32 event_batch_size, pcie_batch_size, worker_count;
	u32 worker_count_requested, nand_workers;
	/* Derived from the device topology, not a module parameter. */
	u32 dispatcher_count;
	u32 direct_batch_size, coordinator_batch_limit, coordinator_max_wait_ns;
	bool event_active_poll, direct_retry_filter;
};

#define RFTL_OPTIONS_DEFAULT                 \
	{ .parallel_channels = true,         \
	  .direct_batch_size = 1,            \
	  .coordinator_batch_limit = 768,    \
	  .coordinator_max_wait_ns = 100000, \
	  .pool_backpressure = true,         \
	  .page_buffer_slots = 1,            \
	  .event_pool_entries = 4096,        \
	  .dram_cache_capacity_mb = 1024,    \
	  .dram_cache_line_bytes = 4096,     \
	  .dram_cache_ways = 8,              \
	  .dram_cache_hit_ns = 100,          \
	  .l2p_cache_capacity_kb = 4096,     \
	  .l2p_cache_line_bytes = 4096,      \
	  .l2p_cache_ways = 8,               \
	  .l2p_cache_hit_ns = 50,            \
	  .l2p_cache_miss_penalty_ns = 4000, \
	  .dram_read_latency_ns = 80,        \
	  .dram_write_latency_ns = 80,       \
	  .dram_bandwidth_bytes_per_sec = 51200000000ULL, \
	  .event_batch_size = 128,            \
	  .pcie_batch_size = 32 }

struct rftl_event_stats {
	u64 submitted, completed, retries, late_admissions, events;
	u64 pending, peak_pending, pending_wait_ns, active, peak_active;
	u64 batch_merges, pending_merges, output_merges, backfills, bypasses;
	u64 pipeline_reads, overlap_ns, command_ns, buffer_evictions;
	u64 data_hits, data_misses, data_evictions, fill_merges, fill_bytes;
	u64 map_hits, map_misses, map_evictions, map_penalty_ns;
	u64 dram_read_bytes, dram_write_bytes, dram_wait_ns, dram_busy_ns;
	u64 metadata_bytes;
	/* Execution cost is separate from simulated NAND/PCIe time. */
	u64 admission_delay_ns, max_admission_delay_ns;
	u64 issue_checks, ready_checks, gap_checks, channel_runs, assisted_runs;
	u64 pressure_stops, advance_calls, advance_ns, max_advance_ns, detach_ns;
	/* Opt2 detailed execution statistics. Timers after `timestamps` require
	 * event_profile. Keep this block after metadata_bytes so the historical
	 * replay snapshot prefix remains ABI-stable. */
	u64 timestamps, budget_exhausted, max_heap_depth;
	u64 lookup_batches, lookup_batch_items, lookup_heap_saved, max_lookup_depth;
	u64 fastpath_reads, fastpath_lookups;
	u64 local_windows, local_worker_polls, pcie_batches, pcie_hosts, pcie_max_batch;
	u64 profile_admit_ns, profile_heap_push_ns, profile_heap_pop_ns;
	u64 profile_transition_ns, profile_arbitrate_ns, profile_commit_ns;
	u64 profile_publish_ns, profile_release_ns, profile_wait_ns, profile_merge_ns;
	u64 profile_admit_calls, profile_heap_push_calls, profile_heap_pop_calls;
	u64 profile_transition_calls, profile_arbitrate_calls, profile_commit_calls;
	u64 profile_publish_calls, profile_release_calls, profile_wait_calls;
	u64 profile_merge_calls;
	/* Opt3: distinguish cumulative, peak, physical-lock and comparison
	 * counters. Keep this block after metadata_bytes for replay ABI. */
	u64 peak_pending_at_boundary, peak_active_at_boundary;
	u64 completion_lock_calls, completion_records_shared;
	u64 completion_records_private, completion_records_slow;
	u64 completion_sort_comparisons, completion_merge_comparisons;
	u64 lookup_sort_comparisons, lookup_ordered_appends, lookup_fallback_sorts;
	u64 ppa_lookups, reclaim_jobs, bulk_reclaims;
	u64 pcie_lock_calls, window_start_skew_max_ns, window_owner_span_max_ns;
	u64 poll_idle, poll_opening, poll_duplicate, poll_participated;
	u64 poll_claim, poll_coordinator_wait;
	u64 heap_overflow;
	/* Opt4 owner-side LOOKUP construction and direct dispatch accounting. */
	u64 lookup_owner_flushes;
	u64 direct_commits, direct_requests, direct_entries;
	u64 direct_owner_entries, direct_retries, direct_queue_full;
	u64 direct_pending_fragments, direct_peak_queue;
	u64 coordinator_polls;
	u64 coordinator_pressure_opens, coordinator_timeout_opens, coordinator_hold_ns;
	u64 coordinator_batch_waits, coordinator_batch_items;
	/* Opt4 diagnostic counters. Timers are sampled only with event_profile. */
	u64 direct_prepare_ns, direct_lock_wait_ns, direct_hold_ns;
	u64 direct_prepare_calls, direct_lock_calls;
	u64 lookup_direct_batches, lookup_direct_items;
	u64 lookup_merge_only_batches, lookup_merge_only_items;
	u64 lookup_sort_then_merge_batches, lookup_sort_then_merge_items;
	u64 window_io_completed, window_io_max;
	u64 direct_retry_skips, direct_batch_attempts, direct_empty_batches;
	u64 direct_batch_prepared, direct_batch_accepted;
	/* Disjoint wall-time intervals for completed coordinator windows. */
	u64 window_open_ns, window_owners_ns, window_merge_publish_ns, window_close_ns;
};

int rftl_event_init(struct read_ftl *ftl, const struct rftl_options *opt, u64 reserved_start,
		    u64 reserved_bytes);
void rftl_event_destroy(struct read_ftl *ftl);
void rftl_event_reset(struct read_ftl *ftl);
void rftl_event_snapshot(struct read_ftl *ftl, struct rftl_event_stats *out);
/* A fetched SQ run is visible atomically to pollers. Lock only after
 * the SQ DMA and release even on worker / fragment pool backpressure. */
void rftl_batch_lock(struct read_ftl *ftl);
void rftl_batch_unlock(struct read_ftl *ftl);
bool rftl_backpressured(struct read_ftl *ftl);
void rftl_poll(struct read_ftl *ftl, u64 now);
/* Channel-local mode uses the global worker index, not worker->id (which is
 * local to a service unit), to select statically owned channels. */
void rftl_poll_worker(struct read_ftl *ftl, u64 now, u32 worker, u32 workers);
void rftl_nand_poll_worker(struct read_ftl *ftl, u64 now, u32 owner, u32 owners);
void rftl_coordinator_poll(struct read_ftl *ftl, u64 now);
bool rftl_event_uses_dedicated_nand(const struct read_ftl *ftl);
bool rftl_event_uses_dedicated_coordinator(const struct read_ftl *ftl);
u32 rftl_event_nand_workers(const struct read_ftl *ftl);
u32 rftl_event_owner_count(const struct read_ftl *ftl);
/* Control-plane pause/fault cooperation: stop opening new windows, let an
 * already open generation finish, and allow paused Workers to participate. */
void rftl_event_quiesce(struct read_ftl *ftl, bool on);
void rftl_event_abort_windows(struct read_ftl *ftl);
void rftl_event_drain(struct read_ftl *ftl, bool on);
bool rftl_event_is_local(const struct read_ftl *ftl);
bool rftl_event_local_quiesced(const struct read_ftl *ftl);
void rftl_barrier_locked(struct read_ftl *ftl);
bool rftl_submit_locked(struct read_ftl *ftl, u32 dispatcher, u64 slba, u32 bytes, u64 arrival,
			u64 *target);
bool rftl_submit(struct read_ftl *ftl, u32 dispatcher, u64 slba, u32 bytes, u64 arrival,
		 u64 *target);
/* Each target is a reserved, unpublished DMA worker slot. Its input
 * value is the SQ arrival. Only accepted slots are changed to pending. */
struct rftl_direct_read {
	u64 slba, *target;
};
u32 rftl_direct_batch_size(const struct read_ftl *ftl);
bool rftl_direct_defer_read(struct read_ftl *ftl, u32 dispatcher, u64 slba);
u32 rftl_submit_direct_batch(struct read_ftl *ftl, u32 dispatcher,
			     const struct rftl_direct_read *reads, u32 count);
bool rftl_role_busy(const struct read_ftl *ftl);
bool rftl_submit_direct(struct read_ftl *ftl, u32 dispatcher, u64 slba, u32 bytes,
			u64 arrival, u64 *target);
void rftl_barrier(struct read_ftl *ftl);
bool rftl_event_direct_dispatch(const struct read_ftl *ftl);
void rftl_advance(struct read_ftl *ftl, u64 now);
u32 rftl_output_bytes(const struct read_ftl *ftl, u64 sectors);
#endif
