// SPDX-License-Identifier: GPL-2.0-only
/* Discrete-event backend. Dispatchers reserve credits and queue whole reads.
 * A clock owner commits equal-time events in a deterministic order. Workers
 * may arbitrate distinct dirty channels concurrently at that timestamp.
 * The owner of a target keeps its worker slot until the final release-store.
 * No SQ slot, transient batch buffer or DMA descriptor is retained.
 */
#include "cache.h"
#ifdef __KERNEL__
#include <linux/bitops.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/kthread.h>
#include <linux/slab.h>
#include <linux/sched.h>
#else
#include <time.h>
#ifndef likely
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WRITE_ONCE(x, v) __atomic_store_n(&(x), v, __ATOMIC_RELAXED)
#define spin_trylock(p) (pthread_mutex_trylock(p) == 0)
#define smp_load_acquire(p) __atomic_load_n(p, __ATOMIC_ACQUIRE)
static u64 ktime_get_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (u64)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}
#define smp_store_release(p, v) __atomic_store_n(p, v, __ATOMIC_RELEASE)
#endif

enum step {
	LOOKUP,
	MAP_READ,
	MAP_FILL,
	MEDIA,
	ARRAY_DONE,
	OUTPUT_DONE,
	FILL_DONE,
	CACHE_DONE,
	COMMAND_DONE
};

/* Fast/local jobs carry the already-resolved subpage in fill until the page
 * is enqueued. A fast-path job uses ready as a temporary sentinel because
 * 32 KiB logical-page fill masks can occupy every bit of fill. */
#define RFTL_JOB_FASTPAGE (~0ULL)
#define RFTL_JOB_SUBPAGE_MASK 0xffffffffULL
#define RFTL_HOST_SINGLE_FRAGMENT 1U
#define RFTL_POLL_CACHE_STRIDE 8U

struct event_host {
	u64 arrival, *target, ready;
	/* The key fields are read-only request data until all fragments are
	 * admitted, then carry the ordered completion key. */
	union { u64 slba; u64 comp_gen_time; };
	union { u64 epoch; u64 comp_seq; };
	u32 remaining, bytes;
	union { u32 dispatcher; u32 comp_channel; };
	u32 flags;
	struct event_host *next;
};

struct reg_slot {
	u64 key, ready;
	u32 pins;
	bool valid;
};

struct event_job {
	u64 when, order, lpn, mask, fill, key, sectors, requested;
	union { u64 admitted; u64 output_start; };
	u64 ready, epoch, batch;
	u32 dispatcher, channel, lun, plane, fragments;
	enum step step;
	struct event_host *host;
	struct reg_slot *reg;
	struct event_job *next, *prev; /* channel arbitration order */
	struct event_job *hash_next; /* outstanding physical page index */
	u64 ticket, batch_start;
	struct event_job *qprev, *qnext; /* one of issue, waiting, ready */
	struct event_job *staged_next; /* future transitions, channel-local */
	struct event_job *lun_next; /* pending FIFO */
	struct event_job *peer; /* shared output and cache fill waiters */
	struct event_job *fill_next; /* logical fills, including mapping latency */
};

struct die_state {
	struct event_job *head, *tail;
	u64 array_free;
	u32 issued;
	bool blocked;
};

struct candidate_queue {
	struct event_job *head, *tail;
};

/* The clock owner folds each delta into the calendar in channel order. */
struct channel_delta {
	struct event_job *first, *last;
	u64 issued, waited, evictions, commands, pipelines, overlap;
	u64 issue_checks, ready_checks, gap_checks;
	bool bypass, backfill, assisted;
};

/* A global engine uses one calendar; channel-local mode gives every Channel
 * an independent calendar and equal-time heap. The sorted lookup list is the
 * optional batched admission path for LOGICAL 512 B lookups. */
struct event_clock {
	struct event_job **heap;
	u32 capacity, count;
	u32 lookup_count, channel;
	u64 time, sequence;
	struct event_job *lookup_head, *lookup_tail;
	struct event_job *pending_head, *pending_tail;
	struct event_job *free_jobs;
	struct event_job *free_jobs_tail;
	struct event_host *comp_head, *comp_tail;
	u32 pending_count;
	u32 free_count;
	bool pending_ordered;
	u64 pending_last_when, pending_last_order;
	u32 released;
	struct rftl_event_stats *stats;
};

struct completion_cursor {
	struct event_host *node;
	u32 channel;
	bool slow;
};

struct event_bus {
	struct candidate_queue issue, waiting, ready;
	struct channel_delta delta;
	u64 ticket;
	bool offered;
	struct event_job *head, *tail;
	struct event_job wake;
	u64 busy_until;
	u32 output_lun;
	bool dirty;
};

/* One reserved fragment in a Dispatcher -> Channel owner queue. The job and
 * host are already credited, but the owner is the only initializer and the
 * only producer of this Channel's heap/pending lists. */
struct rftl_direct_desc {
	struct event_job *job;
	struct event_host *host;
	u64 lpn, key, mask, arrival, seq;
	u32 lun, plane, subpage, dispatcher, epoch;
	bool fast, account;
};

struct rftl_direct_queue {
	struct rftl_direct_desc *entries;
	u32 capacity, head, tail, cut;
	/* Adjacent channels have different consumers. */
	u64 retry_skips; /* Only the lane's Dispatcher writes this. */
	char padding[32];
};

struct rftl_engine {
	struct rftl_options o;
	struct rftl_event_stats stats;
	struct cache_model cache;
	struct event_job *pool, **heap, **pages, **fills;
	struct event_job **local_heaps;
	struct event_clock *clocks;
	struct completion_cursor *comp_heap;
	struct event_host *requests;
	struct event_bus *bus;
	struct die_state *dies;
	struct reg_slot *slots;
	struct rftl_event_stats *local_stats;
	void *memory;
	u64 mutable_bytes, total_bytes;

	struct event_job *free_jobs;
	/* Admission and calendar have independent owners. No DMA or simulated
	 * time advancement runs under the admission lock. */
	spinlock_t admission_lock, clock_lock;
	spinlock_t completion_lock;
	spinlock_t local_lock;
	struct event_host *free_hosts, *incoming, *incoming_tail;
	struct event_host *done, *done_tail, *returned, *returned_tail;
	struct event_host *comp_head, *comp_tail;
	u64 *worker_start_ns, *worker_end_ns;
	/* Per-owner counters avoid a shared cache line in the polling loop.
	 * Snapshot sums them only while userspace/kernel readers need a report. */
	u64 *worker_polls;
	u32 credits, released, help_hint, resume_credits;
	bool paused, quiescing, draining, aborting;
	u32 epoch;
	u32 page_buckets, channels;
	/* Channel-local conservative windows. The clock owner closes a window,
	 * every static owner processes its channels to the common boundary, and
	 * only then does the coordinator merge ordered completion records. */
	u32 window_generation, window_pending, window_workers, window_limit;
	bool window_active, local_coordinating;
	u64 window_time;
	u32 *worker_generation;
	struct event_clock calendar;
	/* P2 direct dispatch: queue[d][channel] is SPSC. The dispatcher is the
	 * only producer; the static channel owner is the only consumer. */
	struct rftl_direct_queue *direct;
	struct rftl_direct_desc *direct_entries;
	u32 direct_queues, direct_capacity;
	u64 direct_seq, direct_watermark;
	u64 window_base_time;
	bool direct_blocked;
	u64 window_completed_base;
	u32 incoming_count;
	u32 coordinator_batch_pending;
	u64 coordinator_batch_since;
};

static u64 clock_next_time(const struct event_clock *c);
static bool local_direct_has_work(const struct rftl_engine *e);

/* All arrays, including heap entries for channel command timers, are bounded.
 * The immutable inverse and optional relocated L2P follow the resettable area.
 */
static u64 layout(struct rftl_engine *e, struct read_ftl *f, char *base)
{
	u64 n = e->o.event_pool_entries, channels = f->g.num_channels;
	u64 dies = channels * f->g.luns_per_channel;
	u64 entries = f->capacity / f->g.logical_page_bytes;
	u64 off = 0;

#define ARRAY(field, size)                               \
	do {                                             \
		if (base)                                \
			e->field = (void *)(base + off); \
		off += (size) * sizeof(*e->field);       \
		off = (off + 63) & ~63ULL;               \
	} while (0)
	ARRAY(pool, n);
	ARRAY(requests, n);
	ARRAY(heap, n + channels + 1);
	if (e->o.channel_local) {
		ARRAY(local_heaps, channels * (n + 2));
		ARRAY(clocks, channels);
		ARRAY(comp_heap, channels + 2);
	}
	if (e->o.direct_channel_dispatch) {
		ARRAY(direct, (u64)e->o.dispatcher_count * channels);
		ARRAY(direct_entries, (u64)e->o.dispatcher_count * channels *
				      RFTL_DIRECT_QUEUE_ENTRIES);
	}
	ARRAY(pages, n);
	ARRAY(fills, n);
	ARRAY(bus, channels);
	ARRAY(dies, dies);
	ARRAY(slots, dies * f->g.planes_per_lun * e->o.page_buffer_slots);
	if (e->o.channel_local)
		ARRAY(local_stats, channels);
	if (e->o.enable_dram_cache)
		ARRAY(cache.data.line, (u64)e->cache.data.sets * e->cache.data.ways);
	if (e->o.enable_l2p_cache)
		ARRAY(cache.map.line, (u64)e->cache.map.sets * e->cache.map.ways);
	e->mutable_bytes = off;
	if (e->o.enable_dram_cache && f->g.layout != RFTL_CHANNEL_FIRST)
		ARRAY(cache.inverse, entries);
#undef ARRAY
	if (e->o.reserved && f->l2p)
		off += entries * sizeof(u64);
	return off;
}

void rftl_event_reset(struct read_ftl *f)
{
	struct rftl_engine *e = f->engine;
	u32 i, channels;

	if (!e)
		return;
	channels = f->g.num_channels;
	/* Producers and workers are quiesced. Detach the old list before the
	 * slow clear, since proc readers can still inspect accepted requests. */
	spin_lock(&e->clock_lock);
	spin_lock(&e->admission_lock);
	e->incoming = e->incoming_tail = NULL;
	e->incoming_count = 0;
	spin_unlock(&e->admission_lock);
	spin_unlock(&e->clock_lock);
	memset(e->memory, 0, e->mutable_bytes);
	e->cache.data.clock = e->cache.map.clock = e->cache.bus_free = 0;
	e->cache.data.random_state = e->cache.map.random_state = 42;
	e->epoch = 0;
	e->calendar.heap = e->heap;
	/* The array has `n + channels + 1` pointers, index zero is unused. */
	e->calendar.capacity = e->o.event_pool_entries + channels;
	e->calendar.count = 0;
	e->calendar.lookup_count = 0;
	e->calendar.channel = 0;
	e->calendar.time = 0;
	e->calendar.sequence = 0;
	e->calendar.lookup_head = e->calendar.lookup_tail = NULL;
	e->calendar.pending_head = e->calendar.pending_tail = NULL;
	e->calendar.pending_count = 0;
	e->calendar.pending_ordered = true;
	e->calendar.free_jobs_tail = NULL;
	e->calendar.comp_head = e->calendar.comp_tail = NULL;
	e->calendar.released = 0;
	for (i = 0; i < channels; i++) {
		struct event_clock *c = e->clocks ? e->clocks + i : NULL;

		if (c) {
			c->heap = e->local_heaps +
				  (u64)i * (e->o.event_pool_entries + 2);
			c->capacity = e->o.event_pool_entries + 1;
			c->count = 0;
			c->lookup_count = 0;
			c->channel = i;
			c->time = 0;
			c->sequence = 0;
			c->lookup_head = c->lookup_tail = NULL;
			c->pending_head = c->pending_tail = NULL;
			c->free_jobs = NULL;
			c->free_jobs_tail = NULL;
			c->comp_head = c->comp_tail = NULL;
			c->pending_count = 0;
			c->free_count = 0;
			c->pending_ordered = true;
			c->released = 0;
		}
	}
	e->page_buckets = e->o.channel_local ?
				  (e->o.event_pool_entries / channels) * channels :
				  e->o.event_pool_entries;
	e->done = e->done_tail = NULL;
	e->comp_head = e->comp_tail = NULL;
	e->free_hosts = NULL;
	e->returned = e->returned_tail = NULL;
	e->help_hint = e->released = 0;
	e->paused = false;
	e->draining = false;
	e->aborting = false;
	e->window_active = false;
	e->local_coordinating = false;
	e->window_generation = 0;
	e->window_pending = 0;
	e->window_workers = 0;
	e->window_limit = 0;
	e->window_time = 0;
	e->direct_seq = 0;
	e->direct_watermark = 0;
	e->direct_blocked = false;
	e->window_base_time = 0;
	e->window_completed_base = 0;
	e->incoming_count = 0;
	e->coordinator_batch_pending = 0;
	e->coordinator_batch_since = 0;
	if (e->direct) {
		u32 d, c;

		e->direct_queues = e->o.dispatcher_count * channels;
		e->direct_capacity = RFTL_DIRECT_QUEUE_ENTRIES;
		for (d = 0; d < e->o.dispatcher_count; d++)
			for (c = 0; c < channels; c++) {
				struct rftl_direct_queue *q =
					e->direct + d * channels + c;

				q->entries = e->direct_entries +
					     (d * channels + c) *
						     e->direct_capacity;
				q->capacity = e->direct_capacity;
				q->head = q->tail = 0;
				q->retry_skips = 0;
			}
	}
	if (e->worker_generation)
		memset(e->worker_generation, 0, e->o.worker_count * sizeof(u32));
	if (e->worker_polls)
		memset(e->worker_polls, 0, e->o.worker_count *
		       RFTL_POLL_CACHE_STRIDE * sizeof(u64));
	if (e->worker_start_ns)
		memset(e->worker_start_ns, 0, e->o.worker_count * sizeof(u64));
	if (e->worker_end_ns)
		memset(e->worker_end_ns, 0, e->o.worker_count * sizeof(u64));
	e->credits = e->o.event_pool_entries;
	e->free_jobs = NULL;
	for (i = 0; i < e->o.event_pool_entries; i++) {
		e->pool[i].next = e->free_jobs;
		e->free_jobs = e->pool + i;
		e->requests[i].next = e->free_hosts;
		e->free_hosts = e->requests + i;
	}
	spin_lock(&e->clock_lock);
	spin_lock(&e->admission_lock);
	e->stats = (struct rftl_event_stats){ .metadata_bytes = e->total_bytes };
	e->calendar.stats = &e->stats;
	for (i = 0; i < channels; i++)
		if (e->clocks)
			e->clocks[i].stats = e->local_stats + i;
	if (e->local_stats)
		memset(e->local_stats, 0, channels * sizeof(*e->local_stats));
	spin_unlock(&e->admission_lock);
	spin_unlock(&e->clock_lock);
}

void rftl_event_quiesce(struct read_ftl *f, bool on)
{
	struct rftl_engine *e = f ? f->engine : NULL;

	if (!e)
		return;
	spin_lock(&e->local_lock);
	spin_lock(&e->admission_lock);
	WRITE_ONCE(e->quiescing, on);
	spin_unlock(&e->admission_lock);
	spin_unlock(&e->local_lock);
}

void rftl_event_abort_windows(struct read_ftl *f)
{
	struct rftl_engine *e = f ? f->engine : NULL;

	if (!e)
		return;
	spin_lock(&e->local_lock);
	WRITE_ONCE(e->aborting, true);
	smp_store_release(&e->window_active, false);
	smp_store_release(&e->local_coordinating, false);
	spin_unlock(&e->local_lock);
}

void rftl_event_drain(struct read_ftl *f, bool on)
{
	struct rftl_engine *e = f ? f->engine : NULL;

	if (!e)
		return;
	spin_lock(&e->local_lock);
	WRITE_ONCE(e->draining, on);
	spin_unlock(&e->local_lock);
}

bool rftl_event_is_local(const struct read_ftl *f)
{
	return f && f->engine && f->engine->o.channel_local;
}

bool rftl_event_local_quiesced(const struct read_ftl *f)
{
	struct rftl_engine *e = f ? f->engine : NULL;
	bool idle;
	u32 i;

	if (!e || !e->o.channel_local)
		return true;
	spin_lock(&e->local_lock);
	idle = !e->window_active && !e->local_coordinating;
	spin_unlock(&e->local_lock);
	if (!idle)
		return false;
	if (!READ_ONCE(e->draining))
		return true;
	if (READ_ONCE(e->incoming) || local_direct_has_work(e))
		return false;
	for (i = 0; i < e->channels; i++) {
		struct event_clock *c = e->clocks + i;

		if (c->pending_head || clock_next_time(c) != ~0ULL)
			return false;
	}
	return idle;
}

int rftl_event_init(struct read_ftl *f, const struct rftl_options *o, u64 start, u64 bytes)
{
	struct rftl_engine *e;
	u64 n = f->capacity / f->g.logical_page_bytes, i, size;
	int err = -EINVAL;

	if (f->engine)
		return -EINVAL;
	if (!o->event_driven)
		return o->ready_first || o->enable_channel_backfill || o->enable_pending_merge ||
				       o->enable_output_coalescing || o->enable_nand_pipeline ||
				       o->nand_command_ns || o->enable_dram_cache ||
				       o->enable_l2p_cache || o->enable_dram_timing ||
				       o->enable_dram_contention || o->enable_dram_fill_merge ||
				       o->reserved || o->channel_local ||
				       o->single_page_fastpath || o->event_batch ||
				       o->pcie_batch || o->profile_events ||
				       o->bulk_reclaim || o->lookup_ordered_append ||
				       o->local_accounting || o->generation_fast_poll ||
				       o->pcie_cross_ready_batch ||
				       o->owner_lookup_flush ||
				       o->direct_channel_dispatch ||
				       o->dedicated_nand_workers ||
				       o->dedicated_coordinator || o->nand_workers ||
				       o->completion_mode != RFTL_COMPLETION_SHARED_SORT ?
			       -EINVAL :
			       0;
	if ((o->enable_channel_backfill && !o->ready_first) || !o->page_buffer_slots ||
	    o->page_buffer_slots > 8 || (o->enable_nand_pipeline && o->page_buffer_slots < 2) ||
	    o->event_pool_entries < RFTL_MAX_IO / RFTL_SECTOR || o->event_pool_entries > 65536 ||
	    !o->event_batch_size || o->event_batch_size > 65536 || !o->pcie_batch_size ||
	    o->pcie_batch_size > o->event_pool_entries)
		return -EINVAL;
	if (o->channel_local &&
	    (o->enable_dram_cache || o->enable_l2p_cache || o->enable_dram_fill_merge ||
	     o->enable_dram_timing || o->enable_dram_contention ||
	     o->event_pool_entries < f->g.num_channels || o->worker_count > 64))
		return -EINVAL;
	if (o->owner_lookup_flush &&
	    (!o->channel_local || !o->event_batch || !o->event_driven))
		return -EINVAL;
	if (!o->direct_batch_size || o->direct_batch_size > RFTL_DIRECT_BATCH_MAX ||
	    !o->coordinator_batch_limit || o->coordinator_batch_limit > 65536)
		return -EINVAL;
	if (o->direct_channel_dispatch &&
	    (!o->channel_local || !o->event_batch || !o->owner_lookup_flush ||
	     !o->event_driven || !o->dispatcher_count ||
	     o->dispatcher_count > 64))
		return -EINVAL;
	if ((o->dedicated_nand_workers || o->dedicated_coordinator ||
	     o->nand_workers) && !o->channel_local)
		return -EINVAL;
	if (o->dedicated_nand_workers) {
		u32 limit = f->g.num_channels < 64 ? f->g.num_channels : 64;

		if (!o->nand_workers || o->nand_workers > limit ||
		    o->worker_count != o->nand_workers)
			return -EINVAL;
	} else if (o->nand_workers) {
		return -EINVAL;
	}
	if (o->direct_channel_dispatch &&
	    (RFTL_MAX_IO / RFTL_SECTOR + f->g.logical_page_bytes / RFTL_SECTOR - 1) /
			    (f->g.logical_page_bytes / RFTL_SECTOR) +
			    1 >=
		    RFTL_DIRECT_QUEUE_ENTRIES)
		return -EINVAL;
	if ((u32)o->completion_mode > RFTL_COMPLETION_PRIVATE_MERGE ||
	    (!o->channel_local &&
	     (o->completion_mode != RFTL_COMPLETION_SHARED_SORT || o->bulk_reclaim ||
	      o->local_accounting || o->generation_fast_poll ||
	      o->pcie_cross_ready_batch)))
		return -EINVAL;

	e = kvcalloc(1, sizeof(*e), GFP_KERNEL);
	if (!e)
		return -ENOMEM;
	e->o = *o;
	if (e->o.channel_local && !e->o.worker_count)
		e->o.worker_count = 1;
	if (e->o.worker_count > 64) {
		err = -EINVAL;
		goto fail;
	}
	e->channels = f->g.num_channels;
	spin_lock_init(&e->admission_lock);
	spin_lock_init(&e->clock_lock);
	spin_lock_init(&e->completion_lock);
	spin_lock_init(&e->local_lock);
	if (e->o.worker_count) {
		e->worker_generation = kvcalloc(e->o.worker_count,
						sizeof(*e->worker_generation), GFP_KERNEL);
		e->worker_start_ns = kvcalloc(e->o.worker_count,
					      sizeof(*e->worker_start_ns), GFP_KERNEL);
		e->worker_end_ns = kvcalloc(e->o.worker_count,
					    sizeof(*e->worker_end_ns), GFP_KERNEL);
		e->worker_polls = kvcalloc(e->o.worker_count *
					   RFTL_POLL_CACHE_STRIDE,
					   sizeof(*e->worker_polls), GFP_KERNEL);
		if (!e->worker_generation || !e->worker_start_ns ||
		    !e->worker_end_ns || !e->worker_polls) {
			err = -ENOMEM;
			goto fail;
		}
	}
	if (rftl_cache_config(&e->cache, o, &f->g, f->l2p != NULL))
		goto fail;
	if (n > 0xffffffffULL)
		goto fail;
	size = layout(e, f, NULL);
	if (size > 0xffffffffULL || (o->reserved && (!start || size > bytes))) {
		err = -ENOSPC;
		goto fail;
	}
	if (o->reserved) {
#ifdef __KERNEL__
		e->memory = memremap(start, size, MEMREMAP_WB);
#else
		e->memory = (void *)(uintptr_t)start;
#endif
	} else {
		e->memory = kvcalloc(1, size, GFP_KERNEL);
	}
	if (!e->memory) {
		err = -ENOMEM;
		goto fail;
	}
	e->total_bytes = layout(e, f, e->memory);
	if (o->reserved && f->l2p) {
		u64 *table = (void *)((char *)e->memory + size - n * sizeof(u64));

		memcpy(table, f->l2p, n * sizeof(u64));
		kvfree(f->l2p);
		f->l2p = table;
	}
	if (e->cache.inverse) {
		for (i = 0; i < n; i++) {
			struct rftl_ppa a = rftl_lookup(f, i);

			e->cache.inverse[a.key * (f->g.flash_page_bytes / f->g.logical_page_bytes) +
					 a.subpage] = i;
			if (!(i & 65535))
				cond_resched();
		}
	}
	f->engine = e;
	rftl_event_reset(f);
	return 0;
fail:
	kvfree(e->worker_generation);
	kvfree(e->worker_start_ns);
	kvfree(e->worker_end_ns);
	kvfree(e->worker_polls);
	kvfree(e);
	return err;
}

void rftl_event_destroy(struct read_ftl *f)
{
	struct rftl_engine *e = f->engine;

	if (!e)
		return;
	if (e->o.reserved) {
		f->l2p = NULL;
#ifdef __KERNEL__
		memunmap(e->memory);
#endif
	} else {
		kvfree(e->memory);
	}
	kvfree(e->worker_generation);
	kvfree(e->worker_start_ns);
	kvfree(e->worker_end_ns);
	kvfree(e->worker_polls);
	kvfree(e);
	f->engine = NULL;
}

static u64 lookup_time(struct read_ftl *f, struct event_host *h, struct rftl_event_stats *s)
{
	u64 t = h->arrival + f->g.controller_and_mapping_ns;

	if (t < f->engine->calendar.time) {
		u64 delay = f->engine->calendar.time - t;

		s->late_admissions++;
		s->admission_delay_ns += delay;
		if (delay > s->max_admission_delay_ns)
			s->max_admission_delay_ns = delay;
		t = f->engine->calendar.time;
	}
	return t;
}

void rftl_event_snapshot(struct read_ftl *f, struct rftl_event_stats *out)
{
	struct rftl_engine *e = f->engine;
	struct event_host *h, *tail;
	u32 i;

	for (;;) {
		bool active = false;

		spin_lock(&e->clock_lock);
		if (e->o.channel_local) {
			spin_lock(&e->local_lock);
			active = e->window_active || e->local_coordinating;
			spin_unlock(&e->local_lock);
		}
		if (!active)
			break;
		spin_unlock(&e->clock_lock);
		cond_resched();
	}
	spin_lock(&e->admission_lock);
	*out = e->stats;
	for (i = 0; i < e->direct_queues; i++)
		out->direct_retry_skips += READ_ONCE(e->direct[i].retry_skips);
	if (e->worker_polls)
		for (i = 0; i < e->o.worker_count; i++)
			out->local_worker_polls +=
				READ_ONCE(e->worker_polls[i * RFTL_POLL_CACHE_STRIDE]);
	h = e->incoming;
	tail = e->incoming_tail;
	spin_unlock(&e->admission_lock);
	/* Include accepted reads already behind the watermark without changing
	 * the calendar. Producers may append, so never read the saved tail's next. */
	while (h) {
		lookup_time(f, h, out);
		if (h == tail)
			break;
		h = h->next;
	}
	if (e->local_stats) {
		for (i = 0; i < f->g.num_channels; i++) {
			struct rftl_event_stats *ls = e->local_stats + i;

			spin_lock(&f->channels[i].lock);
			out->direct_owner_entries += ls->direct_owner_entries;
			out->late_admissions += ls->late_admissions;
			out->admission_delay_ns += ls->admission_delay_ns;
			if (ls->max_admission_delay_ns > out->max_admission_delay_ns)
				out->max_admission_delay_ns = ls->max_admission_delay_ns;
			out->events += ls->events;
			out->pending += ls->pending;
			out->peak_pending += ls->peak_pending;
			out->pending_wait_ns += ls->pending_wait_ns;
			out->active += ls->active;
			out->peak_active += ls->peak_active;
			out->batch_merges += ls->batch_merges;
			out->pending_merges += ls->pending_merges;
			out->output_merges += ls->output_merges;
			out->backfills += ls->backfills;
			out->bypasses += ls->bypasses;
			out->pipeline_reads += ls->pipeline_reads;
			out->overlap_ns += ls->overlap_ns;
			out->command_ns += ls->command_ns;
			out->buffer_evictions += ls->buffer_evictions;
			out->issue_checks += ls->issue_checks;
			out->ready_checks += ls->ready_checks;
			out->gap_checks += ls->gap_checks;
			out->channel_runs += ls->channel_runs;
			out->assisted_runs += ls->assisted_runs;
			out->timestamps += ls->timestamps;
			if (ls->max_heap_depth > out->max_heap_depth)
				out->max_heap_depth = ls->max_heap_depth;
			out->lookup_batches += ls->lookup_batches;
			out->lookup_batch_items += ls->lookup_batch_items;
			out->lookup_heap_saved += ls->lookup_heap_saved;
			if (ls->max_lookup_depth > out->max_lookup_depth)
				out->max_lookup_depth = ls->max_lookup_depth;
			out->fastpath_reads += ls->fastpath_reads;
			out->fastpath_lookups += ls->fastpath_lookups;
			out->profile_admit_ns += ls->profile_admit_ns;
			out->profile_heap_push_ns += ls->profile_heap_push_ns;
			out->profile_heap_pop_ns += ls->profile_heap_pop_ns;
			out->profile_transition_ns += ls->profile_transition_ns;
			out->profile_arbitrate_ns += ls->profile_arbitrate_ns;
			out->profile_commit_ns += ls->profile_commit_ns;
			out->profile_publish_ns += ls->profile_publish_ns;
			out->profile_admit_calls += ls->profile_admit_calls;
			out->profile_heap_push_calls += ls->profile_heap_push_calls;
			out->profile_heap_pop_calls += ls->profile_heap_pop_calls;
			out->profile_transition_calls += ls->profile_transition_calls;
			out->profile_arbitrate_calls += ls->profile_arbitrate_calls;
			out->profile_commit_calls += ls->profile_commit_calls;
			out->profile_publish_calls += ls->profile_publish_calls;
			out->completion_lock_calls += ls->completion_lock_calls;
			out->completion_records_shared += ls->completion_records_shared;
			out->completion_records_private += ls->completion_records_private;
			out->completion_records_slow += ls->completion_records_slow;
			out->lookup_sort_comparisons += ls->lookup_sort_comparisons;
			out->lookup_ordered_appends += ls->lookup_ordered_appends;
			out->lookup_fallback_sorts += ls->lookup_fallback_sorts;
			out->lookup_direct_batches += ls->lookup_direct_batches;
			out->lookup_direct_items += ls->lookup_direct_items;
			out->lookup_merge_only_batches += ls->lookup_merge_only_batches;
			out->lookup_merge_only_items += ls->lookup_merge_only_items;
			out->lookup_sort_then_merge_batches +=
				ls->lookup_sort_then_merge_batches;
			out->lookup_sort_then_merge_items +=
				ls->lookup_sort_then_merge_items;
			out->lookup_owner_flushes += ls->lookup_owner_flushes;
			out->ppa_lookups += ls->ppa_lookups;
			out->heap_overflow += ls->heap_overflow;
			spin_unlock(&f->channels[i].lock);
		}
	}
	spin_unlock(&e->clock_lock);
}

static bool event_before(const struct event_job *a, const struct event_job *b)
{
	if (a->when != b->when)
		return a->when < b->when;
	/* A cache fill at t is visible to a lookup at t, even if the lookup
	 * was submitted first. All other ties retain insertion order. */
	if ((a->step == LOOKUP) != (b->step == LOOKUP))
		return b->step == LOOKUP;
	return a->order < b->order;
}

static inline u64 profile_start(const struct rftl_engine *e)
{
	return unlikely(e->o.profile_events) ? ktime_get_ns() : 0;
}

static inline void profile_done(const struct rftl_engine *e, u64 start, u64 *sum, u64 *calls)
{
	if (unlikely(e->o.profile_events)) {
		*sum += ktime_get_ns() - start;
		(*calls)++;
	}
}

static void update_peak_u64(u64 *peak, u64 value)
{
	u64 old = READ_ONCE(*peak);

	while (value > old &&
	       !__atomic_compare_exchange_n(peak, &old, value, false,
					    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		;
}

/* Channel-local owners update the aggregate pending/active counters with
 * atomics so current values and peaks stay exact across Channels. */
static void local_stat_add(u64 *value, u64 *peak, long long delta)
{
	u64 now;

	if (delta >= 0) {
		now = __atomic_add_fetch(value, (u64)delta, __ATOMIC_RELAXED);
		if (peak)
			update_peak_u64(peak, now);
	} else {
		__atomic_sub_fetch(value, (u64)-delta, __ATOMIC_RELAXED);
	}
}

/* Each fragment has at most one scheduled transition, heap is 1-based. */
static inline void post_heap(struct event_clock *c, struct event_job *j, enum step step,
			     u64 when)
{
	u32 i;

	if (unlikely(c->count >= c->capacity)) {
		c->stats->heap_overflow++;
		return;
	}
	i = ++c->count;

	j->step = step;
	j->when = when;
	j->order = ++c->sequence;
	while (i > 1 && event_before(j, c->heap[i / 2])) {
		c->heap[i] = c->heap[i / 2];
		i /= 2;
	}
	c->heap[i] = j;
	if (c->count > c->stats->max_heap_depth)
		c->stats->max_heap_depth = c->count;
}

static void post(struct rftl_engine *e, struct event_clock *c, struct event_job *j,
		 enum step step, u64 when)
{
	if (unlikely(e->o.profile_events)) {
		u64 start = ktime_get_ns();

		post_heap(c, j, step, when);
		c->stats->profile_heap_push_ns += ktime_get_ns() - start;
		c->stats->profile_heap_push_calls++;
	} else {
		post_heap(c, j, step, when);
	}
}

static inline struct event_job *pop_heap(struct event_clock *c)
{
	struct event_job *j = c->heap[1], *last = c->heap[c->count--];
	u32 i = 1;

	while (2 * i <= c->count) {
		u32 child = 2 * i;

		if (child < c->count && event_before(c->heap[child + 1], c->heap[child]))
			child++;
		if (!event_before(c->heap[child], last))
			break;
		c->heap[i] = c->heap[child];
		i = child;
	}
	c->heap[i] = last;
	return j;
}

static struct event_job *pop(struct rftl_engine *e, struct event_clock *c)
{
	if (unlikely(e->o.profile_events)) {
		struct event_job *j;
		u64 start = ktime_get_ns();

		j = pop_heap(c);
		c->stats->profile_heap_pop_ns += ktime_get_ns() - start;
		c->stats->profile_heap_pop_calls++;
		return j;
	}
	return pop_heap(c);
}

static void finish_fragments(struct rftl_engine *e, struct event_clock *c, struct event_job *j)
{
	while (j) {
		struct event_host *h = j->host;
		struct event_job *next = j->peer;

		if (j->fill) {
			struct event_job **p = &e->fills[j->lpn % e->o.event_pool_entries];

			while (*p != j)
				p = &(*p)->fill_next;
			*p = j->fill_next;
			j->fill = 0;
		}
		/* A partially cached read may still be waiting on DRAM. Do not
		 * reserve PCIe ahead of unrelated, already complete commands. */
		if (h->remaining == 1 && h->ready > c->time) {
			j->peer = NULL;
			post(e, c, j, CACHE_DONE, h->ready);
			j = next;
			continue;
		}
		if (!--h->remaining) {
			h->ready = c->time;
			if (e->done)
				e->done_tail->next = h;
			else
				e->done = h;
			e->done_tail = h;
		}
		j->next = e->free_jobs;
		e->free_jobs = j;
		e->released++;
		j = next;
	}
}

static void publish_host_locked(struct read_ftl *f, struct rftl_engine *e, struct event_host *h)
{
	u64 tx = 1 + ((u64)h->bytes * 1000000000ULL - 1) / f->g.pcie_bytes_per_sec;
	u64 start = h->ready > f->pcie_free ? h->ready : f->pcie_free;
	u64 latency = start + tx - h->arrival;

	f->pcie_free = start + tx;
	f->pcie_wait_ns += start - h->ready;
	f->pcie_busy_ns += tx;
	f->model_latency_ns += latency;
	if (latency > f->max_model_latency_ns)
		f->max_model_latency_ns = latency;
	f->host_reads++;
	f->host_bytes += h->bytes;
	e->stats.completed++;
	e->done = h->next;
	smp_store_release(h->target, f->pcie_free);
	if (!e->returned)
		e->returned_tail = h;
	h->next = e->returned;
	e->returned = h;
}

/* Drain all ready hosts in completion order. With pcie_batch enabled a group
 * is still serialized through the same start/max/free recurrence; it only
 * amortizes the lock and accounting. Never give a group one common target. */
static void publish_now(struct read_ftl *f)
{
	struct rftl_engine *e = f->engine;

	if (!e->done)
		return;
	spin_lock(&f->pcie_lock);
	e->stats.pcie_lock_calls++;
	if (unlikely(e->o.pcie_batch)) {
		while (e->done) {
			u32 n = 0;

			while (e->done && n < e->o.pcie_batch_size) {
				struct event_host *h = e->done;

				publish_host_locked(f, e, h);
				e->stats.pcie_hosts++;
				n++;
			}
			e->stats.pcie_batches++;
			if (n > e->stats.pcie_max_batch)
				e->stats.pcie_max_batch = n;
		}
	} else {
		while (e->done) {
			struct event_host *h = e->done;

			publish_host_locked(f, e, h);
			e->stats.pcie_hosts++;
			e->stats.pcie_batches++;
		}
	}
	spin_unlock(&f->pcie_lock);
	e->done_tail = NULL;
}

static void publish(struct read_ftl *f)
{
	if (unlikely(f->engine->o.profile_events)) {
		u64 start = ktime_get_ns();

		publish_now(f);
		f->engine->stats.profile_publish_ns += ktime_get_ns() - start;
		f->engine->stats.profile_publish_calls++;
	} else {
		publish_now(f);
	}
}

/* Channel-local owners release jobs into their own free list. The coordinator
 * reclaims these lists at the next common window boundary, so the shared
 * free list and host remaining counts need no global data-structure lock.
 * The final fragment atomically elects one completion record per host. */
static void local_finish_fragments(struct read_ftl *f, struct event_job *j,
				   struct event_clock *c)
{
	struct rftl_engine *e = f->engine;
	/* Peer jobs joined to this transfer never ran output(); the primary
	 * job's OUTPUT_DONE event supplies the ordering key for the whole chain. */
	u64 gen_time = j->output_start;
	u64 pos = 0;
	bool private_mode = e->o.completion_mode != RFTL_COMPLETION_SHARED_SORT;

	while (j) {
		struct event_host *h = j->host;
		struct event_job *next = j->peer;
		u32 left;
		bool newer, same;

		/* The final fragment in event order determines both host ready
		 * time and its position among equal-time completions. Owners may
		 * reach their local event windows out of wall-clock order, so keep
		 * the maximum event key under one small completion lock. `pos` is
		 * the peer-chain position in that primary OUTPUT_DONE event, which
		 * is exactly the old finish_fragments release order. */
		pos++;
		if (private_mode && (h->flags & RFTL_HOST_SINGLE_FRAGMENT)) {
			/* A single-fragment host belongs exclusively to this
			 * Channel. Its completion record can be appended to the
			 * Channel-private ordered stream without any shared lock
			 * or shared atomic. */
			h->ready = c->time;
			h->comp_gen_time = gen_time;
			h->comp_channel = c->channel;
			h->comp_seq = pos;
			h->remaining = 0;
			h->next = NULL;
			if (c->comp_tail)
				c->comp_tail->next = h;
			else
				c->comp_head = h;
			c->comp_tail = h;
			c->stats->completion_records_private++;
			goto release_job;
		}
		spin_lock(&e->completion_lock);
		c->stats->completion_lock_calls++;
		newer = c->time > h->ready ||
			(c->time == h->ready &&
			 (gen_time > h->comp_gen_time ||
			  (gen_time == h->comp_gen_time &&
			   c->channel > h->comp_channel)));
		same = c->time == h->ready && gen_time == h->comp_gen_time &&
		       c->channel == h->comp_channel;
		if (newer || same) {
			if (newer) {
				h->ready = c->time;
				h->comp_gen_time = gen_time;
				h->comp_channel = c->channel;
			}
			h->comp_seq = pos;
		}
		left = --h->remaining;
		if (!left) {
			h->next = NULL;
			if (e->comp_tail)
				e->comp_tail->next = h;
			else
				e->comp_head = h;
			e->comp_tail = h;
			if (private_mode)
				c->stats->completion_records_slow++;
			else
				c->stats->completion_records_shared++;
		}
		spin_unlock(&e->completion_lock);
release_job:
		j->peer = NULL;
		if (e->o.bulk_reclaim) {
			j->next = NULL;
			if (c->free_jobs_tail)
				c->free_jobs_tail->next = j;
			else
				c->free_jobs = j;
			c->free_jobs_tail = j;
			c->free_count++;
		} else {
			j->next = c->free_jobs;
			c->free_jobs = j;
		}
		if (e->o.local_accounting)
			c->released++;
		else
			__atomic_add_fetch(&e->released, 1, __ATOMIC_RELAXED);
		j = next;
	}
}

static bool same_batch(const struct event_job *a, const struct event_job *b)
{
	return a->batch == b->batch && a->dispatcher == b->dispatcher && a->epoch == b->epoch;
}

static void join(struct event_job *a, struct event_job *b)
{
	/* Preserve the admission order of readers sharing a transfer. */
	while (a->peer)
		a = a->peer;
	a->peer = b;
}

static struct die_state *die_for(struct read_ftl *f, struct event_job *j)
{
	return f->engine->dies + j->channel * f->g.luns_per_channel + j->lun;
}

/* A physical page key always belongs to key % num_channels. Global mode uses
 * the original flat modulo table. Channel-local mode restricts each channel
 * to buckets whose index has the same channel residue, so owners never share
 * a hash chain even when the pool size is not divisible by the channel count. */
static struct event_job **page_bucket(struct rftl_engine *e, u64 key)
{
	if (unlikely(e->o.channel_local)) {
		u32 n = e->page_buckets;
		u32 c = key % e->channels;

		return &e->pages[c + ((key / e->channels) % (n / e->channels)) *
					     e->channels];
	}
	return &e->pages[key % e->o.event_pool_entries];
}
/* Keep dispatch order even when an older LUN becomes eligible again.
 * Only LUN heads or already issued pages are indexed, never the backlog. */
static void insert_candidate(struct candidate_queue *q, struct event_job *j)
{
	struct event_job *p = q->tail;

	while (p && p->ticket > j->ticket)
		p = p->qprev;
	j->qprev = p;
	j->qnext = p ? p->qnext : q->head;
	if (p)
		p->qnext = j;
	else
		q->head = j;
	if (j->qnext)
		j->qnext->qprev = j;
	else
		q->tail = j;
}

static void remove_candidate(struct candidate_queue *q, struct event_job *j)
{
	if (j->qprev)
		j->qprev->qnext = j->qnext;
	else
		q->head = j->qnext;
	if (j->qnext)
		j->qnext->qprev = j->qprev;
	else
		q->tail = j->qprev;
	j->qprev = j->qnext = NULL;
}

/* A channel never mutates the shared heap while a peer is arbitrating. */
static void stage_event(struct event_bus *b, struct event_job *j, enum step step, u64 when)
{
	j->when = when;
	j->step = step;
	j->staged_next = NULL;
	if (b->delta.last)
		b->delta.last->staged_next = j;
	else
		b->delta.first = j;
	b->delta.last = j;
}

/* Admission follows mapping completion. Freeze masks when output starts. */
static void enqueue_page(struct read_ftl *f, struct event_job *j, struct event_clock *c)
{
	struct rftl_engine *e = f->engine;
	const struct rftl_geometry *g = &f->g;
	struct rftl_ppa a;
	u32 shift;
	struct event_job **bucket, *p;
	struct event_bus *b;
	struct die_state *d;
	struct rftl_event_stats *s = c->stats;

	if (e->o.channel_local || j->ready == RFTL_JOB_FASTPAGE) {
		a.key = j->key;
		a.channel = j->channel;
		a.lun = j->lun;
		a.plane = j->plane;
		a.subpage = (u32)(j->fill & RFTL_JOB_SUBPAGE_MASK);
		j->fill = 0;
		if (j->ready == RFTL_JOB_FASTPAGE)
			j->ready = 0;
	} else {
		e->stats.ppa_lookups++;
		a = rftl_lookup(f, j->lpn);
		j->key = a.key;
		j->channel = a.channel;
		j->lun = a.lun;
		j->plane = a.plane;
	}
	shift = a.subpage * (g->logical_page_bytes / RFTL_SECTOR);
	bucket = page_bucket(e, a.key);
	b = e->bus + a.channel;

	j->admitted = c->time;
	j->requested = j->mask << shift;
	j->sectors = (j->fill ? j->fill : j->mask) << shift;
	if (e->o.enable_dram_cache && e->o.fill == RFTL_PHYSICAL)
		j->sectors = ~0ULL >> (64 - g->flash_page_bytes / RFTL_SECTOR);
	for (p = *bucket; p; p = p->hash_next) {
		if (p->key != j->key)
			continue;
		if (p->host == j->host || (g->enable_page_coalescing && same_batch(p, j)))
			s->batch_merges++;
		else if (!p->reg && e->o.enable_pending_merge)
			s->pending_merges++;
		else if (p->reg && e->o.enable_output_coalescing &&
			 (p->ready > c->time ? g->enable_inflight_merge : g->enable_page_buffer))
			s->output_merges++;
		else
			continue;
		p->requested |= j->requested;
		p->sectors |= j->sectors;
		p->fragments++;
		if (p->reg) {
			spin_lock(&f->channels[j->channel].lock);
			f->channels[j->channel].stats.fragments++;
			spin_unlock(&f->channels[j->channel].lock);
		}
		join(p, j);
		return;
	}
	j->fragments = 1;
	j->hash_next = *bucket;
	*bucket = j;
	d = die_for(f, j);
	j->ticket = ++b->ticket;
	j->batch_start = b->tail && same_batch(b->tail, j) ? b->tail->batch_start : j->ticket;
	if (d->head)
		d->tail->lun_next = j;
	else {
		d->head = j;
		insert_candidate(&b->issue, j);
	}
	d->tail = j;
	j->prev = b->tail;
	if (b->tail)
		b->tail->next = j;
	else
		b->head = j;
	b->tail = j;
	b->dirty = true;
	if (unlikely(e->o.channel_local)) {
		if (e->o.local_accounting) {
			if (++s->pending > s->peak_pending)
				s->peak_pending = s->pending;
		} else {
			local_stat_add(&e->stats.pending, &e->stats.peak_pending, 1);
		}
	} else if (++s->pending > s->peak_pending) {
		s->peak_pending = s->pending;
	}
}

/* A register stays pinned through the last dependent transfer. Only the
 * oldest pending command on a LUN may acquire a register. This prevents
 * a younger pinned page from blocking the FCFS head indefinitely.
 */
static void issue(struct read_ftl *f, struct event_job *j, struct event_bus *b,
		  struct event_clock *c)
{
	struct rftl_engine *e = f->engine;
	struct die_state *d = die_for(f, j);
	const struct rftl_geometry *g = &f->g;
	u32 lun = j->channel * g->luns_per_channel + j->lun;
	u32 slots = e->o.page_buffer_slots, i;
	struct reg_slot *regs = e->slots + (lun * g->planes_per_lun + j->plane) * slots;
	struct reg_slot *reg = NULL, *victim = NULL;
	struct rftl_stats *s = &f->channels[j->channel].stats;

	if (d->head != j)
		return;
	for (i = 0; i < slots; i++) {
		struct reg_slot *r = regs + i;

		if (r->valid && r->key == j->key &&
		    (r->ready > c->time ? g->enable_inflight_merge : g->enable_page_buffer)) {
			if (!reg || r->ready < reg->ready)
				reg = r;
		}
		if (!r->pins && (!victim || !r->valid || r->ready < victim->ready))
			victim = r;
	}
	if (reg) {
		if (!e->o.enable_nand_pipeline && reg->ready <= c->time && d->array_free > c->time)
			return;
		if (reg->ready > c->time)
			s->inflight++;
		else
			s->hits++;
	} else {
		u64 start = c->time + e->o.nand_command_ns;

		if (!victim || d->array_free > c->time ||
		    (d->issued && !e->o.enable_nand_pipeline) ||
		    (e->o.nand_command_ns && b->busy_until > c->time))
			return;
		if (e->o.nand_command_ns) {
			b->busy_until = start;
			b->wake.channel = j->channel;
			stage_event(b, &b->wake, COMMAND_DONE, start);
			b->delta.commands += e->o.nand_command_ns;
		}
		if (d->issued)
			b->delta.pipelines++;
		reg = victim;
		if (reg->valid)
			b->delta.evictions++;
		reg->valid = true;
		reg->key = j->key;
		d->array_free = reg->ready = start + g->nand_read_ns;
		if (b->busy_until > start && b->output_lun == j->lun)
			b->delta.overlap +=
				(b->busy_until < reg->ready ? b->busy_until : reg->ready) - start;
		s->misses++;
		s->array_busy_ns += g->nand_read_ns;
	}
	d->head = j->lun_next;
	d->issued++;
	reg->pins++;
	j->reg = reg;
	j->ready = reg->ready > c->time ? reg->ready : c->time;
	s->lun_wait_ns += c->time - j->admitted;
	s->groups++;
	s->fragments += j->fragments;
	b->delta.issued++;
	b->delta.waited += c->time - j->admitted;
	if (j->ready > c->time)
		stage_event(b, j, ARRAY_DONE, j->ready);
}

static u64 transfer_ns(const struct read_ftl *f, u32 bytes)
{
	return 1 + ((u64)bytes * 1000000000ULL - 1) / f->g.channel_bytes_per_sec;
}

static void output(struct read_ftl *f, struct event_bus *b, struct event_job *j,
		   struct event_clock *c)
{
	struct rftl_engine *e = f->engine;
	struct rftl_stats *s = &f->channels[j->channel].stats;
	struct die_state *d = die_for(f, j);
	u32 bytes = rftl_output_bytes(f, j->sectors);
	u64 duration = transfer_ns(f, bytes);

	b->delta.bypass = j != b->head;
	b->delta.backfill = !same_batch(j, b->head);
	if (j->prev)
		j->prev->next = j->next;
	else
		b->head = j->next;
	if (j->next)
		j->next->prev = j->prev;
	else
		b->tail = j->prev;
	s->requested_bytes += hweight64(j->requested) * RFTL_SECTOR;
	s->output_bytes += bytes;
	s->channel_busy_ns += duration;
	s->channel_wait_ns += c->time - j->ready;
	b->busy_until = c->time + duration;
	j->output_start = c->time; /* no longer needed after issue */
	b->output_lun = j->lun;
	if (d->array_free > c->time)
		b->delta.overlap +=
			(d->array_free < b->busy_until ? d->array_free : b->busy_until) - c->time;
	stage_event(b, j, OUTPUT_DONE, b->busy_until);
}

/* With a free command phase a blocked die can only make progress after
 * ARRAY_DONE or OUTPUT_DONE on that die. Nonzero command time also needs
 * a retry when the shared channel becomes available. */
static void wake_die(struct read_ftl *f, struct event_job *j)
{
	struct die_state *d = die_for(f, j);

	if (d->blocked) {
		insert_candidate(&f->engine->bus[j->channel].issue, d->head);
		d->blocked = false;
	}
}

static void issue_heads(struct read_ftl *f, struct event_bus *b, struct event_clock *c)
{
	struct event_job *j = b->issue.head;

	while (j) {
		struct die_state *d = die_for(f, j);
		struct event_job *next;

		b->delta.issue_checks++;
		issue(f, j, b, c);
		if (!j->reg && f->engine->o.nand_command_ns) {
			j = j->qnext;
			continue;
		}
		/* Insert before unlinking j so a newly exposed head participates
		 * at its original position in this same arbitration pass. */
		if (j->reg && d->head)
			insert_candidate(&b->issue, d->head);
		next = j->qnext;
		remove_candidate(&b->issue, j);
		if (!j->reg)
			d->blocked = true;
		else if (f->engine->o.ready_first)
			insert_candidate(j->ready > c->time ? &b->waiting : &b->ready, j);
		j = next;
	}
}

static void arbitrate(struct read_ftl *f, struct event_bus *b, struct event_clock *c)
{
	struct rftl_engine *e = f->engine;
	struct event_job *j, *best = NULL, *wait;
	u64 gap = ~0ULL;

	issue_heads(f, b, c);
	if (!b->head || b->busy_until > c->time)
		return;
	if (!e->o.ready_first) {
		j = b->head;
		b->delta.ready_checks++;
		if (j->reg && j->ready <= c->time)
			output(f, b, j, c);
		return;
	}

	/* Merge two ticket-ordered lists. Only older, issued but unready
	 * pages constrain a cross-batch gap. Equal ready times retain FIFO. */
	wait = b->waiting.head;
	for (j = b->ready.head; j; j = j->qnext) {
		b->delta.ready_checks++;
		if (!e->o.enable_channel_backfill) {
			/* Without cross-batch bypass, runs disappear in order. */
			if (j->batch_start != b->head->batch_start)
				break;
		} else if (!same_batch(b->head, j)) {
			if (best && same_batch(b->head, best))
				continue;
			while (wait && wait->ticket < j->ticket) {
				b->delta.gap_checks++;
				if (gap > wait->ready - c->time)
					gap = wait->ready - c->time;
				wait = wait->qnext;
			}
			if (gap != ~0ULL && transfer_ns(f, rftl_output_bytes(f, j->sectors)) > gap)
				continue;
		}
		if (!best || j->ready < best->ready)
			best = j;
	}
	if (best) {
		remove_candidate(&b->ready, best);
		output(f, b, best, c);
	}
}

static u64 map_key(const struct rftl_engine *e, const struct event_job *j)
{
	return j->lpn / (e->cache.map.bytes / sizeof(u64));
}

static void local_finish_fragments(struct read_ftl *f, struct event_job *j,
				   struct event_clock *c);

static void lookup(struct read_ftl *f, struct event_job *j, struct event_clock *c)
{
	struct rftl_engine *e = f->engine;
	const struct rftl_options *o = &e->o;
	struct rftl_event_stats *s = c->stats;
	u64 t = c->time;

	if (unlikely(j->ready == RFTL_JOB_FASTPAGE &&
		     !o->enable_dram_cache && !o->enable_l2p_cache)) {
		s->fastpath_lookups++;
		enqueue_page(f, j, c);
		return;
	}

	if (o->enable_dram_cache) {
		struct event_job **bucket = &e->fills[j->lpn % o->event_pool_entries], *p;
		u64 valid = rftl_data_access(&e->cache.data, &f->g, s, j->lpn, j->mask, false);

		if (valid) {
			u64 hit = rftl_dram(&e->cache, o, s, t, hweight64(valid) * 512, false);

			if (!o->enable_dram_timing)
				hit += o->dram_cache_hit_ns;
			j->mask &= ~valid;
			if (!j->mask) {
				post(e, c, j, CACHE_DONE, hit);
				return;
			}
			if (j->host->ready < hit)
				j->host->ready = hit;
		}
		if (o->enable_dram_fill_merge) {
			for (p = *bucket; p; p = p->fill_next)
				if (p->lpn == j->lpn && !(j->mask & ~p->fill)) {
					join(p, j);
					s->fill_merges++;
					return;
				}
		}
		j->fill = o->fill == RFTL_SECTORS ?
				  j->mask :
				  ~0ULL >> (64 - f->g.logical_page_bytes / RFTL_SECTOR);
		j->fill_next = *bucket;
		*bucket = j;
	}
	if (!o->enable_l2p_cache) {
		enqueue_page(f, j, c);
	} else if (rftl_cache_probe(&e->cache.map, map_key(e, j), 1)) {
		s->map_hits++;
		t = rftl_dram(&e->cache, o, s, t, sizeof(u64), false);
		post(e, c, j, MEDIA, t + (o->enable_dram_timing ? 0 : o->l2p_cache_hit_ns));
	} else {
		s->map_misses++;
		s->map_penalty_ns += o->l2p_cache_miss_penalty_ns;
		post(e, c, j, MAP_READ, t + o->l2p_cache_miss_penalty_ns);
	}
}

static void transition(struct read_ftl *f, struct event_job *j, struct event_clock *c)
{
	struct rftl_engine *e = f->engine;
	struct rftl_event_stats *s = c->stats;
	u32 bytes;
	u64 end;

	s->events++;
	switch (j->step) {
	case LOOKUP:
		lookup(f, j, c);
		break;
	case MAP_READ:
		end = rftl_dram(&e->cache, &e->o, s, c->time, e->cache.map.bytes, true);
		post(e, c, j, MAP_FILL, end);
		break;
	case MAP_FILL:
		rftl_cache_insert(&e->cache.map, map_key(e, j), 1, &s->map_evictions);
		enqueue_page(f, j, c);
		break;
	case MEDIA:
		enqueue_page(f, j, c);
		break;
	case ARRAY_DONE:
		if (e->o.ready_first) {
			struct event_bus *b = &e->bus[j->channel];

			remove_candidate(&b->waiting, j);
			insert_candidate(&b->ready, j);
		}
		wake_die(f, j);
		e->bus[j->channel].dirty = true;
		break;
	case COMMAND_DONE:
		e->bus[j->channel].dirty = true;
		break;
	case OUTPUT_DONE:
		e->bus[j->channel].dirty = true;
		die_for(f, j)->issued--;
		j->reg->pins--;
		wake_die(f, j);
		if (unlikely(e->o.channel_local))
			if (e->o.local_accounting)
				s->active--;
			else
				local_stat_add(&e->stats.active, &e->stats.peak_active, -1);
		else
			s->active--;
		if (!e->o.enable_dram_cache) {
			if (unlikely(e->o.channel_local))
				local_finish_fragments(f, j, c);
			else
				finish_fragments(e, c, j);
			break;
		}
		bytes = hweight64(j->sectors) * RFTL_SECTOR;
		s->fill_bytes += bytes;
		end = rftl_dram(&e->cache, &e->o, s, c->time, bytes, true);
		post(e, c, j, FILL_DONE, end);
		break;
	case FILL_DONE:
		rftl_fill_page(&e->cache, f, s, j->key, j->sectors);
		finish_fragments(e, c, j);
		break;
	case CACHE_DONE:
		finish_fragments(e, c, j);
		break;
	}
}

/* Commit staged timers in channel order, regardless of the CPU that selected
 * the transfer. Shared page hash chains may span channels, so only the clock
 * owner unlinks frozen outputs and updates the global calendar. */
static void commit_channel_now(struct rftl_engine *e, struct event_bus *b,
			       struct event_clock *c)
{
	struct channel_delta *d = &b->delta;
	struct rftl_event_stats *s = c->stats;
	struct event_job *j;

	for (j = d->first; j; j = j->staged_next) {
		if (j->step == OUTPUT_DONE) {
			struct event_job **p = page_bucket(e, j->key);

			while (*p != j)
				p = &(*p)->hash_next;
			*p = j->hash_next;
		}
		post(e, c, j, j->step, j->when);
	}
	if (unlikely(e->o.channel_local)) {
		if (d->issued) {
			if (e->o.local_accounting) {
				s->pending -= d->issued;
				s->active += d->issued;
				if (s->active > s->peak_active)
					s->peak_active = s->active;
			} else {
				local_stat_add(&e->stats.pending, NULL,
					       -(long long)d->issued);
				local_stat_add(&e->stats.active, &e->stats.peak_active,
					       (long long)d->issued);
			}
		}
	} else {
		s->pending -= d->issued;
		s->active += d->issued;
		if (s->active > s->peak_active)
			s->peak_active = s->active;
	}
	s->pending_wait_ns += d->waited;
	s->command_ns += d->commands;
	s->pipeline_reads += d->pipelines;
	s->overlap_ns += d->overlap;
	s->buffer_evictions += d->evictions;
	s->bypasses += d->bypass;
	s->backfills += d->backfill;
	s->issue_checks += d->issue_checks;
	s->ready_checks += d->ready_checks;
	s->gap_checks += d->gap_checks;
	s->channel_runs++;
	s->assisted_runs += d->assisted;
	*d = (struct channel_delta){};
}

static void commit_channel(struct rftl_engine *e, struct event_bus *b, struct event_clock *c)
{
	if (unlikely(e->o.profile_events)) {
		u64 start = ktime_get_ns();

		commit_channel_now(e, b, c);
		c->stats->profile_commit_ns += ktime_get_ns() - start;
		c->stats->profile_commit_calls++;
	} else {
		commit_channel_now(e, b, c);
	}
}

/* Helpers never acquire the clock, PCIe or admission locks. The hint is
 * advisory. Recheck the release-published offer under the channel lock, so
 * even a delayed helper can only claim a currently open arbitration. */
static void help_channel(struct read_ftl *f)
{
	struct rftl_engine *e = f->engine;
	u32 n = smp_load_acquire(&e->help_hint);

	while (n) {
		u32 c = --n;
		struct event_bus *b = &e->bus[c];

		if (!READ_ONCE(b->offered) || !spin_trylock(&f->channels[c].lock))
			continue;
		if (smp_load_acquire(&b->offered)) {
			arbitrate(f, b, &e->calendar);
			b->delta.assisted = true;
			WRITE_ONCE(b->offered, false);
			spin_unlock(&f->channels[c].lock);
			return;
		}
		spin_unlock(&f->channels[c].lock);
	}
}

static void run_channels(struct read_ftl *f)
{
	struct rftl_engine *e = f->engine;
	u32 i, first = f->g.num_channels, hint = 0;

	if (e->o.parallel_channels) {
		for (i = 0; i < f->g.num_channels; i++) {
			if (!e->bus[i].dirty)
				continue;
			if (first == f->g.num_channels) {
				first = i;
				continue;
			}
			smp_store_release(&e->bus[i].offered, true);
			hint = i + 1;
		}
		if (hint)
			smp_store_release(&e->help_hint, hint);
	}
	for (i = 0; i < f->g.num_channels; i++) {
		struct event_bus *b = &e->bus[i];

		if (!b->dirty)
			continue;
		b->dirty = false;
		spin_lock(&f->channels[i].lock);
		if (!hint || i == first || READ_ONCE(b->offered)) {
			if (unlikely(e->o.profile_events)) {
				u64 start = ktime_get_ns();

				arbitrate(f, b, &e->calendar);
				e->calendar.stats->profile_arbitrate_ns +=
					ktime_get_ns() - start;
				e->calendar.stats->profile_arbitrate_calls++;
			} else {
				arbitrate(f, b, &e->calendar);
			}
			WRITE_ONCE(b->offered, false);
		}
		spin_unlock(&f->channels[i].lock);
		commit_channel(e, b, &e->calendar);
	}
	if (hint)
		WRITE_ONCE(e->help_hint, 0);
}

/* Reserve all fragments before consuming an SQ entry. Returned jobs are
 * credited together after advancement, never for a half-accepted request. */
void rftl_batch_lock(struct read_ftl *f)
{
	if (f && f->engine)
		spin_lock(&f->engine->admission_lock);
}

void rftl_batch_unlock(struct read_ftl *f)
{
	if (f && f->engine)
		spin_unlock(&f->engine->admission_lock);
}

bool rftl_backpressured(struct read_ftl *f)
{
	return f && f->engine && READ_ONCE(f->engine->paused);
}

void rftl_barrier_locked(struct read_ftl *f)
{
	f->engine->epoch++;
}

static void pause_admission(struct rftl_engine *e, u32 needed)
{
	if (!e->o.pool_backpressure || e->paused)
		return;
	e->stats.pressure_stops++;
	e->resume_credits = needed > 32 ? needed : 32;
	WRITE_ONCE(e->paused, true);
}

static struct rftl_direct_queue *direct_queue(struct rftl_engine *e, u32 dispatcher,
					      u32 channel)
{
	return e->direct + dispatcher * e->channels + channel;
}

static u32 direct_queue_used(const struct rftl_direct_queue *q)
{
	u32 head = smp_load_acquire(&q->head);

	return (q->tail + q->capacity - head) % q->capacity;
}

struct direct_ppa {
	u64 key;
	u32 channel, lun, plane, subpage;
};

struct rftl_direct_plan {
	struct direct_ppa ppas[RFTL_DIRECT_QUEUE_ENTRIES - 1];
	unsigned char counts[RFTL_MAX_CHANNELS];
	u32 needed;
	bool fast;
};

/* Static L2P and the logical-page split are immutable in channel_local mode.
 * This runs on the Dispatcher before it takes admission_lock. */
static bool direct_prepare(struct read_ftl *f, u64 slba, u32 bytes,
			   struct rftl_direct_plan *plan)
{
	u32 width = f->g.logical_page_bytes / RFTL_SECTOR;
	u32 offset = slba % width, left = bytes / RFTL_SECTOR;
	u32 needed, i;
	u64 lpn = slba / width;

	if (rftl_validate(f, slba, bytes) != RFTL_OK)
		return false;
	needed = (slba % width + bytes / RFTL_SECTOR + width - 1) / width;
	if (needed > RFTL_DIRECT_QUEUE_ENTRIES - 1)
		return false;
	if (needed > 1)
		memset(plan->counts, 0, f->g.num_channels);
	plan->needed = needed;
	plan->fast = f->engine->o.single_page_fastpath && bytes == 512 &&
		     needed == 1 && !f->engine->o.enable_dram_cache &&
		     !f->engine->o.enable_l2p_cache;
	for (i = 0; i < needed; i++) {
		struct rftl_ppa a = rftl_lookup(f, lpn++);
		u32 count = left < width - offset ? left : width - offset;

		plan->ppas[i] = (struct direct_ppa){ a.key, a.channel, a.lun, a.plane, a.subpage };
		if (needed > 1)
			plan->counts[a.channel]++;
		left -= count;
		offset = 0;
		if (!left)
			break;
	}
	return i + 1 == needed;
}

/* Called under admission_lock. A single fragment needs only its own lane. */
static bool direct_commit_locked(struct read_ftl *f, u32 dispatcher, u64 slba,
				 u32 bytes, u64 arrival, u64 *target,
				 const struct direct_ppa *ppas, u32 needed,
				 const unsigned char *counts, bool fast)
{
	struct rftl_engine *e = f->engine;
	u32 width = f->g.logical_page_bytes / RFTL_SECTOR;
	u32 offset = slba % width, left = bytes / RFTL_SECTOR;
	u32 i;
	struct event_host *h;
	struct event_job *reserved = NULL;

	if (dispatcher >= e->o.dispatcher_count) {
		e->stats.retries++;
		return false;
	}
	if (READ_ONCE(e->quiescing)) {
		e->stats.retries++;
		return false;
	}
	if (needed > e->credits || !e->free_hosts ||
	    needed > e->o.event_pool_entries) {
		pause_admission(e, needed);
		e->stats.retries++;
		return false;
	}
	for (i = 0; i < (needed == 1 ? 1 : e->channels); i++) {
		struct rftl_direct_queue *q;
		u32 n = needed == 1 ? 1 : counts[i];

		if (!n)
			continue;
		q = direct_queue(e, dispatcher, needed == 1 ? ppas->channel : i);
		if (n > q->capacity - 1 - direct_queue_used(q)) {
			e->stats.retries++;
			e->stats.direct_retries++;
			e->stats.direct_queue_full++;
			/* Only this SQ prefix is blocked. Let unrelated SQs run
			 * and tell the coordinator to consume the full lane now. */
			WRITE_ONCE(e->direct_blocked, true);
			return false;
		}
	}
	for (i = 0; i < needed; i++) {
		if (!e->free_jobs) {
			while (reserved) {
				struct event_job *j = reserved;

				reserved = j->next;
				j->next = e->free_jobs;
				e->free_jobs = j;
			}
			e->stats.retries++;
			pause_admission(e, needed);
			return false;
		}
		{
			struct event_job *j = e->free_jobs;

			e->free_jobs = j->next;
			j->next = reserved;
			reserved = j;
		}
	}
	h = e->free_hosts;
	e->free_hosts = h->next;
	*h = (struct event_host){
		.arrival = arrival, .target = target, .remaining = needed,
		.bytes = bytes, .slba = slba, .epoch = e->epoch,
		.dispatcher = dispatcher,
		.flags = needed == 1 ? RFTL_HOST_SINGLE_FRAGMENT : 0,
	};
	*target = 0;
	e->credits -= needed;
	e->stats.submitted++;
	e->stats.ppa_lookups += needed;
	if (fast)
		e->stats.fastpath_reads++;
	for (i = 0; i < needed; i++) {
		struct direct_ppa a = ppas[i];
		struct rftl_direct_queue *q =
			direct_queue(e, dispatcher, a.channel);
		struct event_job *j = reserved;
		u32 count = left < width - offset ? left : width - offset;

		reserved = j->next;
		j->next = NULL;
		{
			u32 tail = q->tail;
			u32 next = tail + 1 == q->capacity ? 0 : tail + 1;
			struct rftl_direct_desc *d = q->entries + tail;

			*d = (struct rftl_direct_desc){
				.job = j, .host = h, .lpn = slba / width + i,
				.key = a.key,
				.mask = (~0ULL >> (64 - count)) << offset,
				.arrival = arrival, .seq = ++e->direct_seq,
				.dispatcher = dispatcher, .epoch = e->epoch,
				.lun = a.lun, .plane = a.plane,
				.subpage = a.subpage,
				.fast = fast, .account = i == 0,
			};
			q->tail = next; /* published by the locked window cut */
		}
		left -= count;
		offset = 0;
	}
	if (!e->credits)
		pause_admission(e, 1);
	return true;
}

/* Count once per committed prefix. Owners subtract once per Channel. */
static void direct_publish_locked(struct rftl_engine *e, u32 hosts, u32 fragments)
{
	u64 pending;

	if (!hosts)
		return;
	e->stats.direct_commits++;
	e->stats.direct_requests += hosts;
	e->stats.direct_entries += fragments;
	pending = __atomic_add_fetch(&e->stats.direct_pending_fragments, fragments,
				     __ATOMIC_RELAXED);
	if (pending > e->stats.direct_peak_queue)
		e->stats.direct_peak_queue = pending;
}

static u64 direct_lock(struct rftl_engine *e, u64 start, u32 attempts)
{
	u64 prepared = profile_start(e), locked;

	spin_lock(&e->admission_lock);
	locked = profile_start(e);
	if (unlikely(e->o.profile_events)) {
		e->stats.direct_prepare_calls += attempts;
		e->stats.direct_prepare_ns += prepared - start;
		e->stats.direct_lock_calls++;
		e->stats.direct_lock_wait_ns += locked - prepared;
	}
	return locked;
}

static void direct_unlock(struct rftl_engine *e, u64 locked)
{
	if (unlikely(e->o.profile_events))
		e->stats.direct_hold_ns += ktime_get_ns() - locked;
	spin_unlock(&e->admission_lock);
}

u32 rftl_direct_batch_size(const struct read_ftl *f)
{
	return rftl_event_direct_dispatch(f) && f->engine->o.single_page_fastpath ?
		f->engine->o.direct_batch_size : 1;
}

/* Single producer for this row. A failed commit has already notified
 * the coordinator. While that hint is set, check the first validated read
 * before copying a whole batch. Never reserve a slot here. An owner may
 * advance head immediately after this check, so retry on the next SQ scan.
 * Once a cut clears the hint the locked path can signal pressure again. */
bool rftl_direct_defer_read(struct read_ftl *f, u32 dispatcher, u64 slba)
{
	struct rftl_engine *e = f->engine;
	struct rftl_direct_queue *q;
	struct rftl_ppa a;
	u32 next;

	if (!e || !e->o.direct_retry_filter || !READ_ONCE(e->direct_blocked) ||
	    !e->direct || dispatcher >= e->o.dispatcher_count ||
	    rftl_validate(f, slba, RFTL_SECTOR) != RFTL_OK)
		return false;
	a = rftl_lookup(f, slba / (f->g.logical_page_bytes / RFTL_SECTOR));
	q = direct_queue(e, dispatcher, a.channel);
	next = q->tail + 1 == q->capacity ? 0 : q->tail + 1;
	if (next != smp_load_acquire(&q->head))
		return false;
	WRITE_ONCE(q->retry_skips, q->retry_skips + 1);
	return true;
}

/* Fixed-size 512 B reads only. Resolve immutable mapping in parallel before
 * the lock. A window cannot split this prefix or see a rejected suffix. */
u32 rftl_submit_direct_batch(struct read_ftl *f, u32 dispatcher,
			     const struct rftl_direct_read *reads, u32 count)
{
	struct direct_ppa ppas[RFTL_DIRECT_BATCH_MAX];
	struct rftl_engine *e = f->engine;
	u32 i, n, width = f->g.logical_page_bytes / RFTL_SECTOR;
	u64 start, locked;

	if (!count || count > rftl_direct_batch_size(f) ||
	    !rftl_event_direct_dispatch(f) || !e->o.single_page_fastpath)
		return 0;
	start = profile_start(e);
	for (n = 0; n < count; n++) {
		struct rftl_ppa a;

		if (unlikely(rftl_validate(f, reads[n].slba, RFTL_SECTOR) != RFTL_OK))
			break;
		a = rftl_lookup(f, reads[n].slba / width);
		ppas[n] = (struct direct_ppa){ a.key, a.channel, a.lun, a.plane, a.subpage };
	}
	if (!n)
		return 0;
	locked = direct_lock(e, start, n);
	for (i = 0; i < n; i++) {
		if (!direct_commit_locked(f, dispatcher, reads[i].slba, RFTL_SECTOR,
					  *reads[i].target, reads[i].target,
					  &ppas[i], 1, NULL, true))
			break;
	}
	e->stats.direct_batch_attempts++;
	e->stats.direct_batch_prepared += n;
	e->stats.direct_batch_accepted += i;
	if (!i)
		e->stats.direct_empty_batches++;
	direct_publish_locked(e, i, i);
	direct_unlock(e, locked);
	return i;
}

static bool direct_submit_plan(struct read_ftl *f, u32 dispatcher, u64 slba,
			       u32 bytes, u64 arrival, u64 *target,
			       const struct rftl_direct_plan *plan)
{
	if (!direct_commit_locked(f, dispatcher, slba, bytes, arrival, target,
				  plan->ppas, plan->needed, plan->counts, plan->fast))
		return false;
	direct_publish_locked(f->engine, 1, plan->needed);
	return true;
}

bool rftl_submit_direct(struct read_ftl *f, u32 dispatcher, u64 slba, u32 bytes,
			u64 arrival, u64 *target)
{
	struct rftl_engine *e = f ? f->engine : NULL;
	struct rftl_direct_plan plan;
	u64 start, locked;
	bool ok;

	if (!e || !e->o.channel_local || !e->o.direct_channel_dispatch)
		return rftl_submit(f, dispatcher, slba, bytes, arrival, target);
	start = profile_start(e);
	if (!direct_prepare(f, slba, bytes, &plan))
		return false;
	locked = direct_lock(e, start, 1);
	ok = direct_submit_plan(f, dispatcher, slba, bytes, arrival, target, &plan);
	direct_unlock(e, locked);
	return ok;
}

bool rftl_submit_locked(struct read_ftl *f, u32 dispatcher, u64 slba, u32 bytes, u64 arrival,
			u64 *target)
{
	struct rftl_engine *e = f->engine;
	u32 width = f->g.logical_page_bytes / RFTL_SECTOR;
	u32 needed;
	struct event_host *h;

	if (READ_ONCE(e->quiescing)) {
		e->stats.retries++;
		return false;
	}
	if (e->o.direct_channel_dispatch) {
		struct rftl_direct_plan plan;

		if (!direct_prepare(f, slba, bytes, &plan))
			return false;
		return direct_submit_plan(f, dispatcher, slba, bytes, arrival,
					  target, &plan);
	}
	if (rftl_validate(f, slba, bytes) != RFTL_OK)
		return false;
	needed = (slba % width + bytes / RFTL_SECTOR + width - 1) / width;
	if (needed > e->credits || !e->free_hosts) {
		pause_admission(e, needed);
		e->stats.retries++;
		return false;
	}
	h = e->free_hosts;
	e->free_hosts = h->next;
	*h = (struct event_host){
		.arrival = arrival, .target = target, .remaining = needed, .bytes = bytes,
		.slba = slba, .epoch = e->epoch, .dispatcher = dispatcher,
		.flags = needed == 1 ? RFTL_HOST_SINGLE_FRAGMENT : 0
	};
	*target = 0;
	e->credits -= needed;
	e->stats.submitted++;
	if (e->incoming)
		e->incoming_tail->next = h;
	else
		e->incoming = h;
	e->incoming_tail = h;
	e->incoming_count++;
	if (!e->credits)
		pause_admission(e, 1);
	return true;
}

bool rftl_submit(struct read_ftl *f, u32 dispatcher, u64 slba, u32 bytes, u64 arrival, u64 *target)
{
	bool ok;

	if (f && f->engine && f->engine->o.direct_channel_dispatch)
		return rftl_submit_direct(f, dispatcher, slba, bytes, arrival,
					  target);
	rftl_batch_lock(f);
	ok = rftl_submit_locked(f, dispatcher, slba, bytes, arrival, target);
	rftl_batch_unlock(f);
	return ok;
}

void rftl_barrier(struct read_ftl *f)
{
	struct rftl_engine *e = f ? f->engine : NULL;

	if (!e)
		return;
	spin_lock(&e->admission_lock);
	rftl_barrier_locked(f);
	spin_unlock(&e->admission_lock);
}

bool rftl_event_direct_dispatch(const struct read_ftl *f)
{
	return f && f->engine && f->engine->o.channel_local &&
	       f->engine->o.direct_channel_dispatch;
}

static bool lookup_before(const struct event_job *a, const struct event_job *b)
{
	if (a->when != b->when)
		return a->when < b->when;
	return a->order < b->order;
}

static struct event_job *lookup_merge(struct event_job *a, struct event_job *b,
				      struct event_job **tail_out,
				      struct rftl_event_stats *s)
{
	struct event_job head = {}, *tail = &head;

	while (a && b) {
		s->lookup_sort_comparisons++;
		if (lookup_before(a, b)) {
			tail->next = a;
			a = a->next;
		} else {
			tail->next = b;
			b = b->next;
		}
		tail = tail->next;
	}
	tail->next = a ? a : b;
	if (tail_out) {
		struct event_job *last = tail->next;

		while (last && last->next)
			last = last->next;
		*tail_out = last ? last : tail;
	}
	return head.next;
}

static struct event_job *lookup_sort(struct event_job *head,
				     struct rftl_event_stats *s)
{
	struct event_job *slow, *fast, *left, *right;

	if (!head || !head->next)
		return head;
	slow = head;
	fast = head->next;
	while (fast && fast->next) {
		slow = slow->next;
		fast = fast->next->next;
	}
	right = slow->next;
	slow->next = NULL;
	left = lookup_sort(head, s);
	right = lookup_sort(right, s);
	return lookup_merge(left, right, NULL, s);
}

/* Lane drains often produce a handful of monotone runs even when the
 * concatenation isn't sorted. Merge equal-sized groups of runs, keeping
 * the maximum stack bounded by log2(event_pool_entries) + 1. */
static struct event_job *lookup_sort_runs(struct event_job *head,
					  struct rftl_event_stats *s)
{
	struct event_job *runs[17] = { NULL }; /* at most 65536 fragments */
	struct event_job *result = NULL;
	u32 i, levels = 0;

	while (head) {
		struct event_job *run = head, *tail = head;

		while (tail->next) {
			s->lookup_sort_comparisons++;
			if (lookup_before(tail->next, tail))
				break;
			tail = tail->next;
		}
		head = tail->next;
		tail->next = NULL;
		for (i = 0; runs[i]; i++) {
			run = lookup_merge(runs[i], run, NULL, s);
			runs[i] = NULL;
		}
		runs[i] = run;
		if (levels <= i)
			levels = i + 1;
	}
	for (i = 0; i < levels; i++)
		if (runs[i])
			result = lookup_merge(runs[i], result, NULL, s);
	return result;
}

static void schedule_lookup(struct rftl_engine *e, struct event_clock *c, struct event_job *j,
			    u64 when, u64 order)
{
	if (likely(!e->o.event_batch)) {
		post(e, c, j, LOOKUP, when);
		return;
	}
	j->step = LOOKUP;
	j->when = when;
	j->order = e->direct ? order : ++c->sequence;
	j->next = NULL;
	if (c->pending_tail)
		c->pending_tail->next = j;
	else
		c->pending_head = j;
	if (c->pending_tail && c->pending_ordered && lookup_before(j, c->pending_tail))
		c->pending_ordered = false;
	c->pending_tail = j;
	c->pending_last_when = j->when;
	c->pending_last_order = j->order;
	c->pending_count++;
}

static void flush_lookup_batch(struct rftl_engine *e, struct event_clock *c)
{
	struct event_job *list, *tail, *merged;
	u32 count;
	bool ordered = c->pending_ordered && e->o.lookup_ordered_append;
	bool direct = false, merge_only = false, sort_then_merge = false;

	if (!c->pending_head)
		return;
	count = c->pending_count;
	list = c->pending_head;
	tail = c->pending_tail;
	c->pending_head = c->pending_tail = NULL;
	c->pending_count = 0;
	if (ordered) {
		c->stats->lookup_ordered_appends += count;
		if (!c->lookup_head) {
			c->lookup_head = list;
			c->lookup_tail = tail;
			direct = true;
		} else if (!lookup_before(list, c->lookup_tail)) {
			c->lookup_tail->next = list;
			c->lookup_tail = tail;
			direct = true;
		} else {
			merged = lookup_merge(c->lookup_head, list, &tail,
					      c->stats);
			c->lookup_head = merged;
			c->lookup_tail = tail;
			c->stats->lookup_fallback_sorts++;
			merge_only = true;
		}
	} else {
		sort_then_merge = true;
		if (e->o.lookup_ordered_append)
			c->stats->lookup_fallback_sorts++;
		if (e->direct && e->o.lookup_ordered_append)
			list = lookup_sort_runs(list, c->stats);
		else
			list = lookup_sort(list, c->stats);
		tail = list;
		while (tail->next)
			tail = tail->next;
		merged = lookup_merge(c->lookup_head, list, &tail, c->stats);
		c->lookup_head = merged;
		c->lookup_tail = tail;
	}
	if (direct) {
		c->stats->lookup_direct_batches++;
		c->stats->lookup_direct_items += count;
	} else if (merge_only) {
		c->stats->lookup_merge_only_batches++;
		c->stats->lookup_merge_only_items += count;
	} else if (sort_then_merge) {
		c->stats->lookup_sort_then_merge_batches++;
		c->stats->lookup_sort_then_merge_items += count;
	}
	c->pending_ordered = true;
	c->lookup_count += count;
	c->stats->lookup_batches++;
	c->stats->lookup_batch_items += count;
	c->stats->lookup_heap_saved += count;
	if (c->lookup_count > c->stats->max_lookup_depth)
		c->stats->max_lookup_depth = c->lookup_count;
}

static bool local_direct_has_work(const struct rftl_engine *e)
{
	return e->direct && READ_ONCE(e->stats.direct_pending_fragments);
}

bool rftl_role_busy(const struct read_ftl *f)
{
	const struct rftl_engine *e = f->engine;

	return e->o.event_active_poll && !READ_ONCE(e->quiescing) &&
	       (READ_ONCE(e->window_active) || READ_ONCE(e->incoming) ||
		local_direct_has_work(e));
}

/* Keep headroom for skew between lanes. Pressure bypasses this goal. */
static u32 local_coordinator_batch_target(const struct rftl_engine *e)
{
	u64 target = (u64)e->o.event_pool_entries * 3 / 8;

	if (e->o.direct_channel_dispatch) {
		u64 capacity = (u64)e->o.dispatcher_count * e->channels *
			       (RFTL_DIRECT_QUEUE_ENTRIES - 1) * 3 / 4;

		if (capacity < target)
			target = capacity;
	}
	if (target < 16)
		target = 16;
	if (target > e->o.coordinator_batch_limit)
		target = e->o.coordinator_batch_limit;
	return target;
}

/* Consume each closed lane contiguously. The per-fragment sequence is
 * unique across all Dispatchers, including equal-time multi-page reads.
 * flush_lookup_batch performs the only merge by (when, sequence). */
static void local_process_direct_channel(struct read_ftl *f, u32 channel)
{
	struct rftl_engine *e = f->engine;
	struct event_clock *c = &e->clocks[channel];
	struct rftl_event_stats *s = c->stats;
	u32 d, consumed = 0;

	for (d = 0; d < e->o.dispatcher_count; d++) {
		struct rftl_direct_queue *q = direct_queue(e, d, channel);
		u32 head = q->head, end = q->cut;

		if (head == end)
			continue;
		do {
			const struct rftl_direct_desc *x = q->entries + head;
			struct event_job *j = x->job;
			u64 when = x->arrival + f->g.controller_and_mapping_ns;

			*j = (struct event_job){
				.host = x->host, .lpn = x->lpn, .key = x->key,
				.epoch = x->epoch, .batch = x->arrival,
				.dispatcher = x->dispatcher, .mask = x->mask,
				.channel = channel, .lun = x->lun,
				.plane = x->plane, .fill = x->subpage,
			};
			if (x->fast)
				j->ready = RFTL_JOB_FASTPAGE;
			if (when < e->window_base_time) {
				u64 delay = e->window_base_time - when;

				if (x->account) {
					s->late_admissions++;
					s->admission_delay_ns += delay;
					if (delay > s->max_admission_delay_ns)
						s->max_admission_delay_ns = delay;
				}
				when = e->window_base_time;
			}
			schedule_lookup(e, c, j, when, x->seq);
			consumed++;
			if (++head == q->capacity)
				head = 0;
		} while (head != end);
		smp_store_release(&q->head, end);
	}
	if (consumed) {
		s->direct_owner_entries += consumed;
		__atomic_sub_fetch(&e->stats.direct_pending_fragments, consumed,
				   __ATOMIC_RELAXED);
	}
}

/* admission_lock protects producer tails. Window publication hands the
 * immutable cut to the owners. Producers can fill the next window in parallel. */
static void local_direct_snapshot(struct rftl_engine *e)
{
	u32 i;

	spin_lock(&e->admission_lock);
	for (i = 0; i < e->direct_queues; i++)
		e->direct[i].cut = e->direct[i].tail;
	WRITE_ONCE(e->direct_blocked, false);
	e->window_base_time = e->direct_watermark;
	spin_unlock(&e->admission_lock);
}

static u64 clock_next_time(const struct event_clock *c)
{
	u64 t = ~0ULL;

	if (c->count && c->heap[1]->when < t)
		t = c->heap[1]->when;
	if (c->lookup_head && c->lookup_head->when < t)
		t = c->lookup_head->when;
	return t;
}

static struct event_job *lookup_pop(struct event_clock *c)
{
	struct event_job *j = c->lookup_head;

	c->lookup_head = j->next;
	j->next = NULL;
	if (!c->lookup_head)
		c->lookup_tail = NULL;
	c->lookup_count--;
	return j;
}

static void run_transition(struct read_ftl *f, struct event_job *j, struct event_clock *c)
{
	if (unlikely(f->engine->o.profile_events)) {
		u64 start = ktime_get_ns();

		transition(f, j, c);
		c->stats->profile_transition_ns += ktime_get_ns() - start;
		c->stats->profile_transition_calls++;
	} else {
		transition(f, j, c);
	}
}

/* Run every transition at one timestamp, then arbitrate once. The optional
 * lookup list is processed after the main heap, matching the historical
 * LOOKUP priority without paying one heap push/pop per admission. */
static void transition_time(struct read_ftl *f, struct event_clock *c, u64 t)
{
	while (c->count && c->heap[1]->when == t)
		run_transition(f, pop(f->engine, c), c);
	while (c->lookup_head && c->lookup_head->when == t)
		run_transition(f, lookup_pop(c), c);
}

static void admit(struct read_ftl *f, struct event_host *h)
{
	struct rftl_engine *e = f->engine;
	u32 width = f->g.logical_page_bytes / RFTL_SECTOR;
	u32 offset = h->slba % width, left = h->bytes / RFTL_SECTOR;
	u64 lpn = h->slba / width, t = lookup_time(f, h, &e->stats);
	bool fast = e->o.single_page_fastpath && h->bytes == 512 && h->remaining == 1 &&
		    !e->o.enable_dram_cache && !e->o.enable_l2p_cache;

	if (fast)
		e->stats.fastpath_reads++;
	while (left) {
		struct event_job *j = e->free_jobs;
		struct event_clock *c = &e->calendar;
		struct rftl_ppa a;
		u32 count = left < width - offset ? left : width - offset;

		e->free_jobs = j->next;
		*j = (struct event_job){ .host = h, .lpn = lpn, .epoch = h->epoch,
					 .batch = h->arrival, .dispatcher = h->dispatcher,
					 .mask = (~0ULL >> (64 - count)) << offset };
		if (fast || e->o.channel_local) {
			e->stats.ppa_lookups++;
			a = rftl_lookup(f, lpn);
			j->key = a.key;
			j->channel = a.channel;
			j->lun = a.lun;
			j->plane = a.plane;
			j->fill = a.subpage;
			if (fast)
				j->ready = RFTL_JOB_FASTPAGE;
			if (unlikely(e->o.channel_local))
				c = &e->clocks[a.channel];
		}
		lpn++;
		schedule_lookup(e, c, j, t, 0);
		offset = 0;
		left -= count;
	}
}

static void flush_all_lookups(struct rftl_engine *e)
{
	if (!e->o.event_batch)
		return;
	if (e->o.owner_lookup_flush)
		return;
	if (!e->o.channel_local) {
		flush_lookup_batch(e, &e->calendar);
		return;
	}
	for (u32 i = 0; i < e->channels; i++)
		flush_lookup_batch(e, &e->clocks[i]);
}

static void reclaim_local_jobs(struct rftl_engine *e);

static void release_credits(struct read_ftl *f)
{
	struct rftl_engine *e = f->engine;
	u32 released;
	u64 start = profile_start(e);

	if (e->o.local_accounting) {
		u32 i;

		released = 0;
		for (i = 0; i < e->channels; i++) {
			released += e->clocks[i].released;
			e->clocks[i].released = 0;
		}
	} else {
		released = __atomic_exchange_n(&e->released, 0, __ATOMIC_RELAXED);
	}
	if (!released && !e->returned)
		return;
	spin_lock(&e->admission_lock);
	/* Direct producers need the jobs as soon as credits are returned.
	 * Waiting for another window can strand a completely exhausted pool. */
	if (e->direct)
		reclaim_local_jobs(e);
	if (e->returned) {
		e->returned_tail->next = e->free_hosts;
		e->free_hosts = e->returned;
		e->returned = e->returned_tail = NULL;
	}
	e->credits += released;
	/* Resume after a small batch, not after every single free. */
	if (e->paused && e->credits >= e->resume_credits)
		WRITE_ONCE(e->paused, false);
	spin_unlock(&e->admission_lock);
	profile_done(e, start, &e->stats.profile_release_ns,
		     &e->stats.profile_release_calls);
}

/* Called with clock_lock held. The incoming list is detached in O(1), so
 * SQ fetchers do not wait for mapping, cache lookup or channel processing. */
static void advance_locked(struct read_ftl *f, u64 now, u32 budget)
{
	struct rftl_engine *e = f->engine;
	struct event_clock *c = &e->calendar;
	struct event_host *h;
	u64 start = e->o.measure_runtime ? ktime_get_ns() : 0;
	u64 admit_start = profile_start(e);
	u64 next;

	spin_lock(&e->admission_lock);
	h = e->incoming;
	e->incoming = e->incoming_tail = NULL;
	e->incoming_count = 0;
	spin_unlock(&e->admission_lock);
	if (e->o.measure_runtime)
		e->stats.detach_ns += ktime_get_ns() - start;
	while (h) {
		struct event_host *next = h->next;

		h->next = NULL;
		admit(f, h);
		h = next;
	}
	flush_all_lookups(e);
	profile_done(e, admit_start, &e->stats.profile_admit_ns,
		     &e->stats.profile_admit_calls);

	/* Never split a timestamp or advance the watermark past undone work. */
	while (budget) {
		next = clock_next_time(c);
		if (next > now)
			break;
		c->time = next;
		transition_time(f, c, next);
		run_channels(f);
		publish(f);
		e->stats.timestamps++;
		budget--;
	}
	next = clock_next_time(c);
	if (budget == 0 && next <= now)
		e->stats.budget_exhausted++;
	if (next > now && now > c->time)
		c->time = now;

	release_credits(f);
	e->stats.advance_calls++;
	if (e->o.measure_runtime) {
		u64 elapsed = ktime_get_ns() - start;

		e->stats.advance_ns += elapsed;
		if (elapsed > e->stats.max_advance_ns)
			e->stats.max_advance_ns = elapsed;
	}
}

static u32 local_channel_owner(const struct rftl_engine *e, u32 channel)
{
	return (channel * e->o.worker_count) / e->channels;
}

static void reclaim_local_jobs(struct rftl_engine *e)
{
	u32 i;

	/* Direct mode holds admission_lock here. The incoming path has a
	 * single allocator under clock_lock. */
	for (i = 0; i < e->channels; i++) {
		struct event_job *j = e->clocks[i].free_jobs;
		u32 count = 0;

		if (e->o.bulk_reclaim && j) {
			struct event_job *tail = e->clocks[i].free_jobs_tail;

			e->clocks[i].free_jobs = NULL;
			e->clocks[i].free_jobs_tail = NULL;
			if (!tail) {
				tail = j;
				while (tail->next)
					tail = tail->next;
			}
			tail->next = e->free_jobs;
			e->free_jobs = j;
			e->stats.reclaim_jobs += e->clocks[i].free_count;
			e->stats.bulk_reclaims++;
			e->clocks[i].free_count = 0;
			continue;
		}
		e->clocks[i].free_jobs = NULL;
		while (j) {
			struct event_job *next = j->next;

			j->next = e->free_jobs;
			e->free_jobs = j;
			j = next;
			count++;
		}
		e->stats.reclaim_jobs += count;
	}
}

static void local_admit_locked(struct read_ftl *f)
{
	struct rftl_engine *e = f->engine;
	struct event_host *h;
	u64 start = profile_start(e);

	spin_lock(&e->admission_lock);
	h = e->incoming;
	e->incoming = e->incoming_tail = NULL;
	e->incoming_count = 0;
	spin_unlock(&e->admission_lock);
	reclaim_local_jobs(e);
	while (h) {
		struct event_host *next = h->next;

		h->next = NULL;
		admit(f, h);
		h = next;
	}
	/* With owner_lookup_flush the Channel owners build and merge their
	 * own pending LOOKUP lists after admission. */
	if (!e->o.owner_lookup_flush)
		flush_all_lookups(e);
	profile_done(e, start, &e->stats.profile_admit_ns,
		     &e->stats.profile_admit_calls);
}

/* Process one independently owned Channel calendar up to `limit`. Events are
 * always consumed by complete timestamp; arbitration then commits all staged
 * timers for that Channel before the next timestamp starts. */
static void local_process_channel(struct read_ftl *f, u32 channel, u64 limit)
{
	struct rftl_engine *e = f->engine;
	struct event_bus *b = e->bus + channel;
	struct event_clock *c = &e->clocks[channel];
	u64 next;

	if (e->o.direct_channel_dispatch)
		local_process_direct_channel(f, channel);
	if (e->o.owner_lookup_flush) {
		/* Pending LOOKUP entries are part of this owner's next due
		 * timestamp. Build the batch only after the window cut, so no
		 * other core touches this Channel's list. */
		c->stats->lookup_owner_flushes++;
		flush_lookup_batch(e, c);
	}
	while ((next = clock_next_time(c)) <= limit) {
		c->time = next;
		c->stats->timestamps++;
		transition_time(f, c, next);
		if (b->dirty) {
			u64 start = profile_start(e);

			b->dirty = false;
			spin_lock(&f->channels[channel].lock);
			arbitrate(f, b, c);
			spin_unlock(&f->channels[channel].lock);
			profile_done(e, start, &c->stats->profile_arbitrate_ns,
				     &c->stats->profile_arbitrate_calls);
			commit_channel(e, b, c);
		}
	}
}

static bool local_completion_before(const struct event_host *a,
				    const struct event_host *b)
{
	if (a->ready != b->ready)
		return a->ready < b->ready;
	if (a->comp_gen_time != b->comp_gen_time)
		return a->comp_gen_time < b->comp_gen_time;
	if (a->comp_channel != b->comp_channel)
		return a->comp_channel < b->comp_channel;
	return a->comp_seq < b->comp_seq;
}

static struct event_host *completion_merge(struct event_host *a, struct event_host *b,
					   struct rftl_event_stats *s)
{
	struct event_host head = {}, *tail = &head;

	while (a && b) {
		s->completion_sort_comparisons++;
		if (local_completion_before(a, b)) {
			tail->next = a;
			a = a->next;
		} else {
			tail->next = b;
			b = b->next;
		}
		tail = tail->next;
	}
	tail->next = a ? a : b;
	return head.next;
}

static struct event_host *completion_sort(struct event_host *head,
					  struct rftl_event_stats *s)
{
	struct event_host *slow, *fast, *left, *right;

	if (!head || !head->next)
		return head;
	slow = head;
	fast = head->next;
	while (fast && fast->next) {
		slow = slow->next;
		fast = fast->next->next;
	}
	right = slow->next;
	slow->next = NULL;
	left = completion_sort(head, s);
	right = completion_sort(right, s);
	return completion_merge(left, right, s);
}

static bool completion_cursor_before(struct rftl_engine *e,
				     const struct completion_cursor *a,
				     const struct completion_cursor *b)
{
	e->stats.completion_merge_comparisons++;
	return local_completion_before(a->node, b->node);
}

static void completion_cursor_push(struct rftl_engine *e, u32 *count,
				   struct event_host *node, u32 channel, bool slow)
{
	struct completion_cursor cur = { .node = node, .channel = channel, .slow = slow };
	u32 i = ++*count;

	while (i > 1 &&
	       completion_cursor_before(e, &cur, e->comp_heap + i / 2)) {
		e->comp_heap[i] = e->comp_heap[i / 2];
		i /= 2;
	}
	e->comp_heap[i] = cur;
}

static struct completion_cursor completion_cursor_pop(struct rftl_engine *e, u32 *count)
{
	struct completion_cursor first = e->comp_heap[1];
	struct completion_cursor last = e->comp_heap[(*count)--];
	u32 i = 1;

	while (2 * i <= *count) {
		u32 child = 2 * i;

		if (child < *count &&
		    completion_cursor_before(e, e->comp_heap + child + 1,
					     e->comp_heap + child))
			child++;
		if (!completion_cursor_before(e, e->comp_heap + child, &last))
			break;
		e->comp_heap[i] = e->comp_heap[child];
		i = child;
	}
	e->comp_heap[i] = last;
	return first;
}

static struct event_host *local_completion_kmerge(struct read_ftl *f,
						  struct event_host *slow)
{
	struct rftl_engine *e = f->engine;
	struct event_host *head = NULL, *tail = NULL;
	u32 count = 0, i;

	for (i = 0; i < e->channels; i++) {
		struct event_clock *c = e->clocks + i;
		struct event_host *node = c->comp_head;

		c->comp_head = c->comp_tail = NULL;
		if (node)
			completion_cursor_push(e, &count, node, i, false);
	}
	if (slow)
		completion_cursor_push(e, &count, slow, 0, true);
	while (count) {
		struct completion_cursor cur = completion_cursor_pop(e, &count);
		struct event_host *node = cur.node;
		struct event_host *next = node->next;

		node->next = NULL;
		if (tail)
			tail->next = node;
		else
			head = node;
		tail = node;
		if (next)
			completion_cursor_push(e, &count, next, cur.channel,
					       cur.slow);
	}
	return head;
}

/* completion_mode chooses between the Opt2 shared-lock/sort path and two
 * Opt3 paths: private per-Channel streams plus a global sort, or private
 * streams plus an ordered k-way merge. */
static void local_merge_completions(struct read_ftl *f, u64 limit)
{
	struct rftl_engine *e = f->engine;
	struct event_host *h, *slow;
	struct event_host *deferred = NULL;
	u64 cur = ~0ULL;
	u64 start = profile_start(e);
	u64 pending = 0;
	bool private_mode = e->o.completion_mode != RFTL_COMPLETION_SHARED_SORT;
	u32 i;

	slow = NULL;
	if (private_mode) {
		/* All owners are idle at the window boundary. In the common
		 * all-single-fragment case the slow list is empty and no shared
		 * completion lock is taken at all. */
		if (READ_ONCE(e->comp_head)) {
			spin_lock(&e->completion_lock);
			e->stats.completion_lock_calls++;
			slow = e->comp_head;
			e->comp_head = e->comp_tail = NULL;
			spin_unlock(&e->completion_lock);
		}
	} else {
		spin_lock(&e->completion_lock);
		e->stats.completion_lock_calls++;
		slow = e->comp_head;
		e->comp_head = e->comp_tail = NULL;
		spin_unlock(&e->completion_lock);
	}
	if (e->o.completion_mode == RFTL_COMPLETION_PRIVATE_SORT) {
		struct event_host *tail = NULL;

		h = NULL;
		for (i = 0; i < e->channels; i++) {
			struct event_clock *c = e->clocks + i;

			if (!c->comp_head)
				continue;
			if (tail)
				tail->next = c->comp_head;
			else
				h = c->comp_head;
			tail = c->comp_tail;
			c->comp_head = c->comp_tail = NULL;
		}
		if (slow) {
			if (tail)
				tail->next = slow;
			else
				h = slow;
		}
		h = completion_sort(h, &e->stats);
	} else if (e->o.completion_mode == RFTL_COMPLETION_PRIVATE_MERGE) {
		slow = completion_sort(slow, &e->stats);
		h = local_completion_kmerge(f, slow);
	} else {
		h = completion_sort(slow, &e->stats);
	}
	profile_done(e, start, &e->stats.profile_merge_ns,
		     &e->stats.profile_merge_calls);
	while (h) {
		struct event_host *next = h->next;

		h->next = NULL;
		if (h->ready > limit) {
			/* Defensive: an owner never advances past the window
			 * boundary, but never drop a completion if it does. */
			h->next = deferred;
			deferred = h;
			continue;
		}
		if (cur != ~0ULL && h->ready != cur) {
			if (!e->o.pcie_cross_ready_batch ||
			    pending >= e->o.pcie_batch_size) {
				publish(f);
				pending = 0;
			}
		}
		cur = h->ready;
		h->next = NULL;
		if (e->done)
			e->done_tail->next = h;
		else
			e->done = h;
		e->done_tail = h;
		pending++;
		h = next;
	}
	if (e->done)
		publish(f);
	if (deferred) {
		struct event_host *tail = deferred;

		while (tail->next)
			tail = tail->next;
		spin_lock(&e->completion_lock);
		e->stats.completion_lock_calls++;
		tail->next = e->comp_head;
		e->comp_head = deferred;
		if (!e->comp_tail)
			e->comp_tail = tail;
		spin_unlock(&e->completion_lock);
	}
}

static void local_finish_window(struct read_ftl *f)
{
	struct rftl_engine *e = f->engine;

	if (e->o.local_accounting) {
		u64 pending = 0, active = 0;
		u32 i;

		for (i = 0; i < e->channels; i++) {
			pending += e->local_stats[i].pending;
			active += e->local_stats[i].active;
		}
		update_peak_u64(&e->stats.peak_pending_at_boundary, pending);
		update_peak_u64(&e->stats.peak_active_at_boundary, active);
	}
	{
		u64 io = e->stats.completed - e->window_completed_base;

		e->stats.window_io_completed += io;
		if (io > e->stats.window_io_max)
			e->stats.window_io_max = io;
	}
	release_credits(f);
	e->stats.advance_calls++;
}

/* Deterministic single-thread driver used by rftl_advance, replay tests and
 * the one-worker configuration. It still uses all per-Channel calendars. */
static void local_advance_solo_locked(struct read_ftl *f, u64 now)
{
	struct rftl_engine *e = f->engine;
	struct rftl_event_stats *s = &e->stats;
	u64 start = e->o.measure_runtime ? ktime_get_ns() : 0;
	u32 i;

	if (e->direct)
		local_direct_snapshot(e);
	else
		local_admit_locked(f);
	e->window_completed_base = e->stats.completed;
	for (i = 0; i < e->channels; i++)
		local_process_channel(f, i, now);
	local_merge_completions(f, now);
	/* With no event left at or before now, advance the global admission
	 * watermark exactly as the global engine does after a complete pass. */
	{
		bool empty = true;

		for (i = 0; i < e->channels; i++)
			if (clock_next_time(&e->clocks[i]) <= now) {
				empty = false;
				break;
			}
		if (empty && now > e->calendar.time)
			e->calendar.time = now;
	}
	if (e->direct)
		e->direct_watermark = e->calendar.time;
	local_finish_window(f);
	s->local_windows++;
	if (e->o.measure_runtime) {
		u64 elapsed = ktime_get_ns() - start;

		s->advance_ns += elapsed;
		if (elapsed > s->max_advance_ns)
			s->max_advance_ns = elapsed;
	}
}

static bool local_events_due(const struct read_ftl *f, u64 now)
{
	struct rftl_engine *e = f->engine;
	u32 i;

	for (i = 0; i < e->channels; i++)
		if (e->o.owner_lookup_flush &&
		    e->clocks[i].pending_head &&
		    e->clocks[i].pending_head->when <= now)
			return true;
		else if (clock_next_time(&e->clocks[i]) <= now)
			return true;
	return false;
}

static bool local_any_due(const struct read_ftl *f, u64 now)
{
	return local_direct_has_work(f->engine) ||
	       local_events_due(f, now);
}

static void local_worker_participate(struct read_ftl *f, u64 now, u32 worker, u32 generation)
{
	struct rftl_engine *e = f->engine;
	u64 limit, start = 0;
	u32 c;

	spin_lock(&e->local_lock);
	if (!e->window_active || e->window_generation != generation) {
		spin_unlock(&e->local_lock);
		return;
	}
	if (e->worker_generation[worker] == generation) {
		spin_unlock(&e->local_lock);
		return;
	}
	limit = e->window_time;
	spin_unlock(&e->local_lock);
	if (unlikely(e->o.profile_events)) {
		start = ktime_get_ns();
		e->worker_start_ns[worker] = start;
		__atomic_add_fetch(&e->stats.poll_participated, 1, __ATOMIC_RELAXED);
	}
	for (c = 0; c < e->channels; c++)
		if (local_channel_owner(e, c) == worker)
			local_process_channel(f, c, limit);
	if (unlikely(e->o.profile_events))
		e->worker_end_ns[worker] = ktime_get_ns();
	spin_lock(&e->local_lock);
	if (e->window_generation == generation &&
	    e->worker_generation[worker] != generation) {
		smp_store_release(&e->worker_generation[worker], generation);
		if (e->window_pending)
			e->window_pending--;
	}
	spin_unlock(&e->local_lock);
	(void)now;
}

static void local_coordinator_window(struct read_ftl *f, u64 now, u32 worker,
				     bool participate)
{
	struct rftl_engine *e = f->engine;
	u64 wait_start, start = e->o.measure_runtime ? ktime_get_ns() : 0;
	u64 opened = 0, owners_done = 0, published = 0;
	u32 generation;

	spin_lock(&e->clock_lock);
	if (e->direct)
		local_direct_snapshot(e);
	else
		local_admit_locked(f);
	e->window_completed_base = e->stats.completed;
	spin_lock(&e->local_lock);
	if (READ_ONCE(e->quiescing) && !READ_ONCE(e->draining)) {
		smp_store_release(&e->local_coordinating, false);
		spin_unlock(&e->local_lock);
		spin_unlock(&e->clock_lock);
		return;
	}
	generation = ++e->window_generation;
	e->window_workers = e->o.worker_count;
	e->window_pending = e->o.worker_count;
	e->window_time = now;
	if (e->o.measure_runtime)
		opened = ktime_get_ns();
	smp_store_release(&e->window_active, true);
	spin_unlock(&e->local_lock);
	spin_unlock(&e->clock_lock);
	if (participate)
		local_worker_participate(f, now, worker, generation);

	wait_start = profile_start(e);
	for (;;) {
		u32 pending;

		if (unlikely(READ_ONCE(e->aborting))) {
			spin_lock(&e->local_lock);
			smp_store_release(&e->window_active, false);
			smp_store_release(&e->local_coordinating, false);
			spin_unlock(&e->local_lock);
			return;
		}
		if (e->o.generation_fast_poll) {
			u32 i;

			pending = 0;
			for (i = 0; i < e->o.worker_count; i++)
				if (smp_load_acquire(&e->worker_generation[i]) !=
				    generation) {
					pending = 1;
					break;
				}
		} else {
			spin_lock(&e->local_lock);
			pending = e->window_pending;
			spin_unlock(&e->local_lock);
		}
		if (!pending)
			break;
		if (unlikely(e->o.profile_events))
			e->stats.poll_coordinator_wait++;
		cond_resched();
#ifdef __KERNEL__
		if (kthread_should_stop()) {
			/* Teardown raced an active window. No new completion may be
			 * published after module exit started; release the barrier
			 * and let roles_exit stop the remaining owners. */
			spin_lock(&e->local_lock);
			smp_store_release(&e->window_active, false);
			smp_store_release(&e->local_coordinating, false);
			spin_unlock(&e->local_lock);
			return;
		}
#endif
	}
	profile_done(e, wait_start, &e->stats.profile_wait_ns,
		     &e->stats.profile_wait_calls);
	if (unlikely(e->o.profile_events)) {
		u64 min_start = ~0ULL, max_start = 0, max_span = 0;
		u32 i;

		for (i = 0; i < e->o.worker_count; i++) {
			u64 a = e->worker_start_ns[i], b = e->worker_end_ns[i];

			if (a < min_start)
				min_start = a;
			if (a > max_start)
				max_start = a;
			if (b > a && b - a > max_span)
				max_span = b - a;
		}
		if (max_start > min_start &&
		    max_start - min_start > e->stats.window_start_skew_max_ns)
			e->stats.window_start_skew_max_ns = max_start - min_start;
		if (max_span > e->stats.window_owner_span_max_ns)
			e->stats.window_owner_span_max_ns = max_span;
	}
	/* The coordinator waits without holding clock_lock. Admission, merge,
	 * publication, credit return and clearing window_active are serialized
	 * against snapshot/reset by clock_lock. */
	spin_lock(&e->clock_lock);
	if (e->o.measure_runtime)
		owners_done = ktime_get_ns();
	local_merge_completions(f, now);
	if (e->o.measure_runtime)
		published = ktime_get_ns();
	{
		bool empty = true;

		for (u32 i = 0; i < e->channels; i++)
			if (clock_next_time(&e->clocks[i]) <= now) {
				empty = false;
				break;
			}
		if (empty && now > e->calendar.time)
			e->calendar.time = now;
	}
	if (e->direct)
		e->direct_watermark = e->calendar.time;
	local_finish_window(f);
	e->stats.local_windows++;
	if (e->o.measure_runtime) {
		u64 end = ktime_get_ns(), elapsed = end - start;

		e->stats.window_open_ns += opened - start;
		e->stats.window_owners_ns += owners_done - opened;
		e->stats.window_merge_publish_ns += published - owners_done;
		e->stats.window_close_ns += end - published;
		e->stats.advance_ns += elapsed;
		if (elapsed > e->stats.max_advance_ns)
			e->stats.max_advance_ns = elapsed;
	}
	spin_lock(&e->local_lock);
	smp_store_release(&e->window_active, false);
	smp_store_release(&e->local_coordinating, false);
	spin_unlock(&e->local_lock);
	spin_unlock(&e->clock_lock);
}

void rftl_advance(struct read_ftl *f, u64 now)
{
	struct rftl_engine *e = f->engine;

	spin_lock(&e->clock_lock);
	if (e->o.channel_local)
		local_advance_solo_locked(f, now);
	else
		advance_locked(f, now, ~0U);
	spin_unlock(&e->clock_lock);
}

/* A polling worker must still run its DMA reclaim and CQ completion loops
 * when another worker owns the calendar. Bound global catch-up by the
 * configurable event_batch_size timestamp budget. */
void rftl_poll(struct read_ftl *f, u64 now)
{
	struct rftl_engine *e = f->engine;

	if (!spin_trylock(&e->clock_lock)) {
		if (!e->o.channel_local && e->o.parallel_channels)
			help_channel(f);
		return;
	}
	if (e->o.channel_local && READ_ONCE(e->quiescing) &&
	    !READ_ONCE(e->draining)) {
		spin_unlock(&e->clock_lock);
		return;
	}
	if (e->o.channel_local)
		local_advance_solo_locked(f, now);
	else
		advance_locked(f, now, e->o.event_batch_size);
	spin_unlock(&e->clock_lock);
}

static void local_poll_owner(struct read_ftl *f, u64 now, u32 worker)
{
	struct rftl_engine *e = f->engine;

	WRITE_ONCE(e->worker_polls[worker * RFTL_POLL_CACHE_STRIDE],
		   e->worker_polls[worker * RFTL_POLL_CACHE_STRIDE] + 1);
	/* With an independent coordinator, owners never open or close a
	 * window. They only publish their generation for an active one. */
	if (e->o.dedicated_coordinator) {
		u32 generation;
		u32 done;

		/* The coordinator publishes a monotonically increasing generation
		 * before setting window_active. Read only those scalars here: eight
		 * N owners must not bounce local_lock while the coordinator is idle
		 * or between windows. Real participation still uses the locked
		 * barrier protocol. */
		if (!smp_load_acquire(&e->window_active)) {
			if (unlikely(e->o.profile_events))
				__atomic_add_fetch(&e->stats.poll_idle, 1,
						   __ATOMIC_RELAXED);
			return;
		}
		generation = smp_load_acquire(&e->window_generation);
		done = smp_load_acquire(&e->worker_generation[worker]);
		if (done == generation || !smp_load_acquire(&e->window_active)) {
			if (unlikely(e->o.profile_events))
				__atomic_add_fetch(&e->stats.poll_duplicate, 1,
						   __ATOMIC_RELAXED);
			return;
		}
		local_worker_participate(f, now, worker, generation);
		return;
	}
	if (READ_ONCE(e->quiescing) && !READ_ONCE(e->draining))
		return;
	if (e->o.worker_count == 1) {
		if (!spin_trylock(&e->clock_lock))
			return;
		if (!READ_ONCE(e->incoming) && !local_any_due(f, now)) {
			spin_unlock(&e->clock_lock);
			return;
		}
		local_advance_solo_locked(f, now);
		spin_unlock(&e->clock_lock);
		return;
	}
	if (e->o.generation_fast_poll) {
		if (smp_load_acquire(&e->window_active)) {
			u32 gen = smp_load_acquire(&e->window_generation);

			if (smp_load_acquire(&e->worker_generation[worker]) == gen) {
				if (unlikely(e->o.profile_events))
					__atomic_add_fetch(&e->stats.poll_duplicate, 1,
							   __ATOMIC_RELAXED);
				return;
			}
		} else if (smp_load_acquire(&e->local_coordinating)) {
			if (unlikely(e->o.profile_events))
				__atomic_add_fetch(&e->stats.poll_opening, 1,
						   __ATOMIC_RELAXED);
			return;
		} else if (READ_ONCE(e->quiescing) &&
			   !READ_ONCE(e->draining)) {
			return;
		} else if (!READ_ONCE(e->incoming)) {
			/* Calendar contents are mutable until clock_lock is held.
			 * Never dereference heaps from this optimistic path. */
			if (spin_trylock(&e->clock_lock)) {
				bool idle = !smp_load_acquire(&e->window_active) &&
					    !smp_load_acquire(&e->local_coordinating) &&
					    !READ_ONCE(e->incoming) &&
					    !local_any_due(f, now);

				spin_unlock(&e->clock_lock);
				if (idle) {
					if (unlikely(e->o.profile_events))
						__atomic_add_fetch(&e->stats.poll_idle, 1,
								   __ATOMIC_RELAXED);
					return;
				}
			}
		}
	}
	{
		u32 generation;
		bool active, done, opening, claim = false;

		spin_lock(&e->local_lock);
		if (!e->window_active && !e->local_coordinating &&
		    (!READ_ONCE(e->quiescing) || READ_ONCE(e->draining))) {
			if (READ_ONCE(e->incoming) || local_any_due(f, now)) {
				smp_store_release(&e->local_coordinating, true);
				claim = true;
			}
		}
		generation = e->window_generation;
		active = e->window_active;
		done = active &&
		       smp_load_acquire(&e->worker_generation[worker]) == generation;
		opening = e->local_coordinating;
		spin_unlock(&e->local_lock);
		if (claim) {
			if (unlikely(e->o.profile_events))
				__atomic_add_fetch(&e->stats.poll_claim, 1,
						   __ATOMIC_RELAXED);
			local_coordinator_window(f, now, worker, true);
			return;
		}
		/* Another worker owns the window. Publish the generation it closed
		 * so this static owner can process its channels and release the
		 * barrier without holding a spinlock while waiting. */
		if (active && !done)
			local_worker_participate(f, now, worker, generation);
		else if (unlikely(e->o.profile_events)) {
			if (active)
				__atomic_add_fetch(&e->stats.poll_duplicate, 1,
						   __ATOMIC_RELAXED);
			else if (opening)
				__atomic_add_fetch(&e->stats.poll_opening, 1,
						   __ATOMIC_RELAXED);
			else
				__atomic_add_fetch(&e->stats.poll_idle, 1,
						   __ATOMIC_RELAXED);
		}
		return;
	}
}

void rftl_poll_worker(struct read_ftl *f, u64 now, u32 worker, u32 workers)
{
	struct rftl_engine *e = f->engine;

	if (!e->o.channel_local) {
		rftl_poll(f, now);
		return;
	}
	/* DMA Workers stop owning the timing engine when independent NAND
	 * owners are enabled. Dedicated N threads use the path below. */
	if (e->o.dedicated_nand_workers)
		return;
	if (worker >= e->o.worker_count || !workers)
		return;
	local_poll_owner(f, now, worker);
}

void rftl_nand_poll_worker(struct read_ftl *f, u64 now, u32 owner, u32 owners)
{
	struct rftl_engine *e = f->engine;

	if (!e->o.channel_local || !e->o.dedicated_nand_workers)
		return;
	if (!owners || owners != e->o.nand_workers ||
	    owner >= e->o.worker_count)
		return;
	local_poll_owner(f, now, owner);
}

void rftl_coordinator_poll(struct read_ftl *f, u64 now)
{
	struct rftl_engine *e = f->engine;
	bool pressure, timeout = false, claim = false;
	u32 pending;

	if (!e->o.channel_local || !e->o.dedicated_coordinator)
		return;
	if (smp_load_acquire(&e->window_active) ||
	    smp_load_acquire(&e->local_coordinating))
		return;
	pending = READ_ONCE(e->stats.direct_pending_fragments) +
		  READ_ONCE(e->incoming_count);
	pressure = READ_ONCE(e->paused) || READ_ONCE(e->direct_blocked);
	if (!local_events_due(f, now)) {
		if (!pending)
			return;
		if (!pressure && !READ_ONCE(e->quiescing) &&
		    pending < local_coordinator_batch_target(e)) {
			/* Bound wait from FIRST observation, even if the producer
			 * trickles in one more request every few microseconds. */
			if (!e->coordinator_batch_pending) {
				e->coordinator_batch_pending = pending;
				e->coordinator_batch_since = now;
			}
			if (now - e->coordinator_batch_since < e->o.coordinator_max_wait_ns) {
				e->stats.coordinator_batch_waits++;
				return;
			}
			timeout = true;
		}
	}
	spin_lock(&e->local_lock);
	if (!e->window_active && !e->local_coordinating &&
	    (!READ_ONCE(e->quiescing) || READ_ONCE(e->draining))) {
		smp_store_release(&e->local_coordinating, true);
		claim = true;
	}
	spin_unlock(&e->local_lock);
	if (!claim)
		return;
	if (e->coordinator_batch_pending) {
		e->stats.coordinator_hold_ns += now - e->coordinator_batch_since;
		e->coordinator_batch_pending = 0;
	}
	if (pressure)
		e->stats.coordinator_pressure_opens++;
	if (timeout)
		e->stats.coordinator_timeout_opens++;
	e->stats.coordinator_polls++;
	e->stats.coordinator_batch_items += pending;
	local_coordinator_window(f, now, 0, false);
}

bool rftl_event_uses_dedicated_nand(const struct read_ftl *f)
{
	return f && f->engine && f->engine->o.channel_local &&
	       f->engine->o.dedicated_nand_workers;
}

bool rftl_event_uses_dedicated_coordinator(const struct read_ftl *f)
{
	return f && f->engine && f->engine->o.channel_local &&
	       f->engine->o.dedicated_coordinator;
}

u32 rftl_event_nand_workers(const struct read_ftl *f)
{
	return f && f->engine && f->engine->o.dedicated_nand_workers ?
		       f->engine->o.nand_workers : 0;
}

u32 rftl_event_owner_count(const struct read_ftl *f)
{
	return f && f->engine && f->engine->o.channel_local ?
		       f->engine->o.worker_count : 0;
}
