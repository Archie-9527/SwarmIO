// SPDX-License-Identifier: GPL-2.0-only
/* Discrete-event backend. All scheduling state is serialized by pcie_lock.
 * The owner of a target keeps its worker slot until the final release-store.
 * No SQ slot, transient batch buffer or DMA descriptor is retained.
 */
#include "cache.h"
#ifdef __KERNEL__
#include <linux/bitops.h>
#include <linux/io.h>
#include <linux/slab.h>
#include <linux/sched.h>
#else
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

struct event_host {
	u64 arrival, *target, ready;
	u32 remaining, bytes;
	struct event_host *next;
};

struct reg_slot {
	u64 key, ready;
	u32 pins;
	bool valid;
};

struct event_job {
	u64 when, order, lpn, mask, fill, key, sectors, requested;
	u64 admitted, ready, epoch, batch;
	u32 dispatcher, channel, lun, plane, fragments;
	enum step step;
	struct event_host *host;
	struct reg_slot *reg;
	struct event_job *next, *prev; /* channel arbitration order */
	struct event_job *hash_next; /* outstanding physical page index */
	struct event_job *lun_next; /* pending FIFO */
	struct event_job *peer; /* shared output and cache fill waiters */
	struct event_job *fill_next; /* logical fills, including mapping latency */
};

struct die_state {
	struct event_job *head, *tail;
	u64 array_free;
	u32 issued;
};

struct event_bus {
	struct event_job *head, *tail;
	struct event_job wake;
	u64 busy_until;
	u32 output_lun;
	bool dirty;
};

struct rftl_engine {
	struct rftl_options o;
	struct rftl_event_stats stats;
	struct cache_model cache;
	struct event_job *pool, **heap, **pages, **fills;
	struct event_host *requests;
	struct event_bus *bus;
	struct die_state *dies;
	struct reg_slot *slots;
	void *memory;
	u64 mutable_bytes, total_bytes;

	struct event_job *free_jobs;
	struct event_host *free_hosts, *done, *done_tail;
	u32 available, count;
	u64 time, sequence, epoch;
};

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
	ARRAY(pages, n);
	ARRAY(fills, n);
	ARRAY(bus, channels);
	ARRAY(dies, dies);
	ARRAY(slots, dies * f->g.planes_per_lun * e->o.page_buffer_slots);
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
	u32 i;

	if (!e)
		return;
	/* The controller has stopped all producers and consumers. */
	memset(e->memory, 0, e->mutable_bytes);
	e->cache.data.clock = e->cache.map.clock = e->cache.bus_free = 0;
	e->cache.data.random_state = e->cache.map.random_state = 42;
	e->time = e->sequence = e->epoch = e->count = 0;
	e->done = e->done_tail = NULL;
	e->free_hosts = NULL;
	e->free_jobs = NULL;
	e->available = e->o.event_pool_entries;
	for (i = 0; i < e->available; i++) {
		e->pool[i].next = e->free_jobs;
		e->free_jobs = e->pool + i;
		e->requests[i].next = e->free_hosts;
		e->free_hosts = e->requests + i;
	}
	spin_lock(&f->pcie_lock);
	e->stats = (struct rftl_event_stats){ .metadata_bytes = e->total_bytes };
	spin_unlock(&f->pcie_lock);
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
				       o->reserved ?
			       -EINVAL :
			       0;
	if ((o->enable_channel_backfill && !o->ready_first) || !o->page_buffer_slots ||
	    o->page_buffer_slots > 8 || (o->enable_nand_pipeline && o->page_buffer_slots < 2) ||
	    o->event_pool_entries < RFTL_MAX_IO / RFTL_SECTOR || o->event_pool_entries > 65536)
		return -EINVAL;

	e = kvcalloc(1, sizeof(*e), GFP_KERNEL);
	if (!e)
		return -ENOMEM;
	e->o = *o;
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
	kvfree(e);
	f->engine = NULL;
}

void rftl_event_snapshot(struct read_ftl *f, struct rftl_event_stats *out)
{
	spin_lock(&f->pcie_lock);
	*out = f->engine->stats;
	spin_unlock(&f->pcie_lock);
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

/* Each fragment has at most one scheduled transition, heap is 1-based. */
static void post(struct rftl_engine *e, struct event_job *j, enum step step, u64 when)
{
	u32 i = ++e->count;

	j->step = step;
	j->when = when;
	j->order = ++e->sequence;
	while (i > 1 && event_before(j, e->heap[i / 2])) {
		e->heap[i] = e->heap[i / 2];
		i /= 2;
	}
	e->heap[i] = j;
}

static struct event_job *pop(struct rftl_engine *e)
{
	struct event_job *j = e->heap[1], *last = e->heap[e->count--];
	u32 i = 1;

	while (2 * i <= e->count) {
		u32 child = 2 * i;

		if (child < e->count && event_before(e->heap[child + 1], e->heap[child]))
			child++;
		if (!event_before(e->heap[child], last))
			break;
		e->heap[i] = e->heap[child];
		i = child;
	}
	e->heap[i] = last;
	return j;
}

static void finish_fragments(struct rftl_engine *e, struct event_job *j)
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
		if (h->remaining == 1 && h->ready > e->time) {
			j->peer = NULL;
			post(e, j, CACHE_DONE, h->ready);
			j = next;
			continue;
		}
		if (!--h->remaining) {
			h->ready = e->time;
			if (e->done)
				e->done_tail->next = h;
			else
				e->done = h;
			e->done_tail = h;
		}
		j->next = e->free_jobs;
		e->free_jobs = j;
		e->available++;
		j = next;
	}
}

static void publish(struct read_ftl *f)
{
	struct rftl_engine *e = f->engine;

	while (e->done) {
		struct event_host *h = e->done;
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
		h->next = e->free_hosts;
		e->free_hosts = h;
	}
	e->done_tail = NULL;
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

/* Admission follows mapping completion. Freeze masks when output starts. */
static void enqueue_page(struct read_ftl *f, struct event_job *j)
{
	struct rftl_engine *e = f->engine;
	const struct rftl_geometry *g = &f->g;
	struct rftl_ppa a = rftl_lookup(f, j->lpn);
	u32 shift = a.subpage * (g->logical_page_bytes / RFTL_SECTOR);
	struct event_job **bucket = &e->pages[a.key % e->o.event_pool_entries], *p;
	struct event_bus *b = e->bus + a.channel;
	struct die_state *d;

	j->channel = a.channel;
	j->lun = a.lun;
	j->plane = a.plane;
	j->key = a.key;
	j->admitted = e->time;
	j->requested = j->mask << shift;
	j->sectors = (j->fill ? j->fill : j->mask) << shift;
	if (e->o.enable_dram_cache && e->o.fill == RFTL_PHYSICAL)
		j->sectors = ~0ULL >> (64 - g->flash_page_bytes / RFTL_SECTOR);
	for (p = *bucket; p; p = p->hash_next) {
		if (p->key != j->key)
			continue;
		if (p->host == j->host || (g->enable_page_coalescing && same_batch(p, j)))
			e->stats.batch_merges++;
		else if (!p->reg && e->o.enable_pending_merge)
			e->stats.pending_merges++;
		else if (p->reg && e->o.enable_output_coalescing &&
			 (p->ready > e->time ? g->enable_inflight_merge : g->enable_page_buffer))
			e->stats.output_merges++;
		else
			continue;
		p->requested |= j->requested;
		p->sectors |= j->sectors;
		p->fragments++;
		if (p->reg)
			f->channels[j->channel].stats.fragments++;
		join(p, j);
		return;
	}
	j->fragments = 1;
	j->hash_next = *bucket;
	*bucket = j;
	d = die_for(f, j);
	if (d->head)
		d->tail->lun_next = j;
	else
		d->head = j;
	d->tail = j;
	j->prev = b->tail;
	if (b->tail)
		b->tail->next = j;
	else
		b->head = j;
	b->tail = j;
	b->dirty = true;
	if (++e->stats.pending > e->stats.peak_pending)
		e->stats.peak_pending = e->stats.pending;
}

/* A register stays pinned through the last dependent transfer. Only the
 * oldest pending command on a LUN may acquire a register. This prevents
 * a younger pinned page from blocking the FCFS head indefinitely.
 */
static void issue(struct read_ftl *f, struct event_job *j, struct event_bus *b)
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
		    (r->ready > e->time ? g->enable_inflight_merge : g->enable_page_buffer)) {
			if (!reg || r->ready < reg->ready)
				reg = r;
		}
		if (!r->pins && (!victim || !r->valid || r->ready < victim->ready))
			victim = r;
	}
	if (reg) {
		if (!e->o.enable_nand_pipeline && reg->ready <= e->time && d->array_free > e->time)
			return;
		if (reg->ready > e->time)
			s->inflight++;
		else
			s->hits++;
	} else {
		u64 start = e->time + e->o.nand_command_ns;

		if (!victim || d->array_free > e->time ||
		    (d->issued && !e->o.enable_nand_pipeline) ||
		    (e->o.nand_command_ns && b->busy_until > e->time))
			return;
		if (e->o.nand_command_ns) {
			b->busy_until = start;
			b->wake.channel = j->channel;
			post(e, &b->wake, COMMAND_DONE, start);
			e->stats.command_ns += e->o.nand_command_ns;
		}
		if (d->issued)
			e->stats.pipeline_reads++;
		reg = victim;
		if (reg->valid)
			e->stats.buffer_evictions++;
		reg->valid = true;
		reg->key = j->key;
		d->array_free = reg->ready = start + g->nand_read_ns;
		if (b->busy_until > start && b->output_lun == j->lun)
			e->stats.overlap_ns +=
				(b->busy_until < reg->ready ? b->busy_until : reg->ready) - start;
		s->misses++;
		s->array_busy_ns += g->nand_read_ns;
	}
	d->head = j->lun_next;
	d->issued++;
	reg->pins++;
	j->reg = reg;
	j->ready = reg->ready > e->time ? reg->ready : e->time;
	s->lun_wait_ns += e->time - j->admitted;
	s->groups++;
	s->fragments += j->fragments;
	e->stats.pending--;
	e->stats.pending_wait_ns += e->time - j->admitted;
	if (++e->stats.active > e->stats.peak_active)
		e->stats.peak_active = e->stats.active;
	if (j->ready > e->time)
		post(e, j, ARRAY_DONE, j->ready);
}

static u64 transfer_ns(const struct read_ftl *f, u32 bytes)
{
	return 1 + ((u64)bytes * 1000000000ULL - 1) / f->g.channel_bytes_per_sec;
}

static void output(struct read_ftl *f, struct event_bus *b, struct event_job *j)
{
	struct rftl_engine *e = f->engine;
	struct event_job **p = &e->pages[j->key % e->o.event_pool_entries];
	struct rftl_stats *s = &f->channels[j->channel].stats;
	struct die_state *d = die_for(f, j);
	u32 bytes = rftl_output_bytes(f, j->sectors);
	u64 duration = transfer_ns(f, bytes);

	if (j != b->head) {
		e->stats.bypasses++;
		if (!same_batch(j, b->head))
			e->stats.backfills++;
	}
	while (*p != j)
		p = &(*p)->hash_next;
	*p = j->hash_next;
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
	s->channel_wait_ns += e->time - j->ready;
	b->busy_until = e->time + duration;
	b->output_lun = j->lun;
	if (d->array_free > e->time)
		e->stats.overlap_ns +=
			(d->array_free < b->busy_until ? d->array_free : b->busy_until) - e->time;
	post(e, j, OUTPUT_DONE, b->busy_until);
}

static void arbitrate(struct read_ftl *f, struct event_bus *b)
{
	struct rftl_engine *e = f->engine;
	struct event_job *j, *best = NULL;
	u64 gap = ~0ULL;

	for (j = b->head; j; j = j->next)
		if (!j->reg)
			issue(f, j, b);
	if (b->busy_until > e->time)
		return;
	for (j = b->head; j; j = j->next) {
		if (j != b->head && (!e->o.ready_first ||
				     (!e->o.enable_channel_backfill && !same_batch(b->head, j))))
			break;
		if (!j->reg)
			continue;
		if (j->ready > e->time) {
			if (gap > j->ready - e->time)
				gap = j->ready - e->time;
			continue;
		}
		/* Cross-batch outputs must fit entirely in the idle interval
		 * before the next known ready time of an older transfer. */
		if (!same_batch(b->head, j) &&
		    ((best && same_batch(b->head, best)) ||
		     transfer_ns(f, rftl_output_bytes(f, j->sectors)) > gap))
			continue;
		if (!best || j->ready < best->ready)
			best = j;
	}
	if (best)
		output(f, b, best);
}

static u64 map_key(const struct rftl_engine *e, const struct event_job *j)
{
	return j->lpn / (e->cache.map.bytes / sizeof(u64));
}

static void lookup(struct read_ftl *f, struct event_job *j)
{
	struct rftl_engine *e = f->engine;
	const struct rftl_options *o = &e->o;
	struct rftl_event_stats *s = &e->stats;
	u64 t = e->time;

	if (o->enable_dram_cache) {
		struct event_job **bucket = &e->fills[j->lpn % o->event_pool_entries], *p;
		u64 valid = rftl_data_access(&e->cache.data, &f->g, s, j->lpn, j->mask, false);

		if (valid) {
			u64 hit = rftl_dram(&e->cache, o, s, t, hweight64(valid) * 512, false);

			if (!o->enable_dram_timing)
				hit += o->dram_cache_hit_ns;
			j->mask &= ~valid;
			if (!j->mask) {
				post(e, j, CACHE_DONE, hit);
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
		enqueue_page(f, j);
	} else if (rftl_cache_probe(&e->cache.map, map_key(e, j), 1)) {
		s->map_hits++;
		t = rftl_dram(&e->cache, o, s, t, sizeof(u64), false);
		post(e, j, MEDIA, t + (o->enable_dram_timing ? 0 : o->l2p_cache_hit_ns));
	} else {
		s->map_misses++;
		s->map_penalty_ns += o->l2p_cache_miss_penalty_ns;
		post(e, j, MAP_READ, t + o->l2p_cache_miss_penalty_ns);
	}
}

static void transition(struct read_ftl *f, struct event_job *j)
{
	struct rftl_engine *e = f->engine;
	struct rftl_event_stats *s = &e->stats;
	u32 bytes;
	u64 end;

	s->events++;
	switch (j->step) {
	case LOOKUP:
		lookup(f, j);
		break;
	case MAP_READ:
		end = rftl_dram(&e->cache, &e->o, s, e->time, e->cache.map.bytes, true);
		post(e, j, MAP_FILL, end);
		break;
	case MAP_FILL:
		rftl_cache_insert(&e->cache.map, map_key(e, j), 1, &s->map_evictions);
		enqueue_page(f, j);
		break;
	case MEDIA:
		enqueue_page(f, j);
		break;
	case ARRAY_DONE:
	case COMMAND_DONE:
		e->bus[j->channel].dirty = true;
		break;
	case OUTPUT_DONE:
		e->bus[j->channel].dirty = true;
		die_for(f, j)->issued--;
		j->reg->pins--;
		s->active--;
		if (!e->o.enable_dram_cache) {
			finish_fragments(e, j);
			break;
		}
		bytes = hweight64(j->sectors) * RFTL_SECTOR;
		s->fill_bytes += bytes;
		end = rftl_dram(&e->cache, &e->o, s, e->time, bytes, true);
		post(e, j, FILL_DONE, end);
		break;
	case FILL_DONE:
		rftl_fill_page(&e->cache, f, s, j->key, j->sectors);
		finish_fragments(e, j);
		break;
	case CACHE_DONE:
		finish_fragments(e, j);
		break;
	}
}

/* Process equal-time arrivals together before arbitrating any bus. The
 * watermark never moves backwards if another dispatcher reports an old SQE. */
void rftl_advance(struct read_ftl *f, u64 now)
{
	struct rftl_engine *e = f->engine;
	u32 i;

	spin_lock(&f->pcie_lock);
	while (e->count && e->heap[1]->when <= now) {
		e->time = e->heap[1]->when;
		do {
			transition(f, pop(e));
		} while (e->count && e->heap[1]->when == e->time);
		for (i = 0; i < f->g.num_channels; i++)
			if (e->bus[i].dirty) {
				e->bus[i].dirty = false;
				arbitrate(f, e->bus + i);
			}
		publish(f);
		/* Let other workers submit between timestamps. Never wait for a
		 * simulated deadline under the scheduler lock. */
		spin_unlock(&f->pcie_lock);
		spin_lock(&f->pcie_lock);
	}
	if (now > e->time)
		e->time = now;
	spin_unlock(&f->pcie_lock);
}

void rftl_barrier_locked(struct read_ftl *f)
{
	f->engine->epoch++;
}

bool rftl_submit_locked(struct read_ftl *f, u32 dispatcher, u64 slba, u32 bytes, u64 arrival,
			u64 *target)
{
	struct rftl_engine *e = f->engine;
	u32 width = f->g.logical_page_bytes / RFTL_SECTOR;
	u32 offset = slba % width, left = bytes / RFTL_SECTOR;
	u32 needed = (offset + left + width - 1) / width;
	u64 lpn = slba / width, t = arrival + f->g.controller_and_mapping_ns;
	struct event_host *h;

	if (rftl_validate(f, slba, bytes) != RFTL_OK)
		return false;
	if (needed > e->available || !e->free_hosts) {
		e->stats.retries++;
		return false;
	}
	if (t < e->time) {
		e->stats.late_admissions++;
		t = e->time;
	}
	h = e->free_hosts;
	e->free_hosts = h->next;
	*h = (struct event_host){
		.arrival = arrival, .target = target, .remaining = needed, .bytes = bytes
	};
	*target = 0;
	e->available -= needed;
	e->stats.submitted++;
	while (left) {
		struct event_job *j = e->free_jobs;
		u32 count = left < width - offset ? left : width - offset;

		e->free_jobs = j->next;
		*j = (struct event_job){ .host = h,
					 .lpn = lpn++,
					 .epoch = e->epoch,
					 .batch = arrival,
					 .dispatcher = dispatcher,
					 .mask = (~0ULL >> (64 - count)) << offset };
		post(e, j, LOOKUP, t);
		offset = 0;
		left -= count;
	}
	return true;
}

bool rftl_submit(struct read_ftl *f, u32 dispatcher, u64 slba, u32 bytes, u64 arrival, u64 *target)
{
	bool admitted;

	rftl_batch_lock(f);
	admitted = rftl_submit_locked(f, dispatcher, slba, bytes, arrival, target);
	rftl_batch_unlock(f);
	return admitted;
}
