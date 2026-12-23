// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>
#include "model.h"

#define CAP (20ULL << 30)
static const struct rftl_geometry sample = {
	.num_channels = 8, .luns_per_channel = 8, .planes_per_lun = 2,
	.blocks_per_plane = 40, .flash_pages_per_block = 256,
	.logical_page_bytes = 4096, .flash_page_bytes = 16384,
	.nand_read_ns = 4000, .controller_and_mapping_ns = 500,
	.channel_bytes_per_sec = 2048000000ULL, .pcie_bytes_per_sec = 64000000000ULL,
	.enable_page_coalescing = true, .enable_page_buffer = true,
	.enable_inflight_merge = true,
};

static void geometry(void)
{
	struct read_ftl f = {0};
	struct rftl_geometry g = sample;
	struct rftl_ppa a;
	struct rftl_reference r = rftl_reference(&g, 512);

	assert(r.sched == 532 && r.latency == 4758);
	r = rftl_reference(&g, 4096);
	assert(r.sched == 2000 && r.latency == 6564);
	assert(rftl_init(&f, &g, CAP - 1, 0, false, 1) == -ERANGE);
	assert(rftl_init(&f, &g, CAP, CAP + 512, false, 1) == -EINVAL);
	g.blocks_per_plane = g.flash_pages_per_block = UINT32_MAX;
	assert(rftl_init(&f, &g, UINT64_MAX, 0, false, 1) == -ERANGE);
	g = sample;
	g.channel_bytes_per_sec = 0;
	assert(rftl_init(&f, &g, CAP, 0, false, 1) == -EINVAL);
	g = sample;
	g.flash_page_bytes = 65536;
	assert(rftl_init(&f, &g, CAP, 0, false, 1) == -EINVAL);
	g = sample;
	g.num_channels = 3;
	g.blocks_per_plane = 1;
	assert(!rftl_init(&f, &g, CAP, 4096, true, 1));
	assert(f.l2p && f.capacity == 3ULL * 8 * 2 * 256 * 16384);
	assert(rftl_lookup(&f, 12).lun == 1);
	a = rftl_lookup(&f, f.capacity / 4096 - 1);
	assert(a.channel == 2 && a.lun == 7 && a.plane == 1 &&
	       a.block == 0 && a.page == 255 && a.subpage == 3);
	assert(rftl_validate(&f, 7, 512) == RFTL_OK);
	assert(rftl_validate(&f, 7, 1024) == RFTL_UNWRITTEN);
	assert(rftl_validate(&f, UINT64_MAX, 512) == RFTL_RANGE);
	assert(rftl_validate(&f, 0, RFTL_MAX_IO + 512) == RFTL_TOO_LARGE);
	rftl_destroy(&f);
}

static u64 one(struct read_ftl *f, u64 slba, u32 bytes, u64 now)
{
	u64 result;

	assert(rftl_validate(f, slba, bytes) == RFTL_OK);
	rftl_add(f, 0, slba, bytes, now, &result);
	rftl_finish(f, 0, now);
	return result;
}

static void parallelism(struct read_ftl *f)
{
	const u32 stride[] = {4096, 256, 32};
	const u64 expected[] = {24000, 12000, 6000};
	u64 target[4];

	for (int n = 0; n < 3; n++) {
		rftl_reset(f);
		for (int i = 0; i < 4; i++)
			rftl_add(f, 0, i * stride[n], 4096, 0, &target[i]);
		rftl_finish(f, 0, 0);
		assert(f->channels[0].next_free == expected[n] + 500);
		if (n == 1)
			for (int i = 0; i < 4; i++)
				assert(f->lun_free[i] == 6500 + i * 2000ULL);
		assert(target[3] == expected[n] + 500 + (n == 2 ? 256 : 64));
	}
	/* A late first request must not block an earlier-ready peer on PCIe. */
	rftl_reset(f);
	rftl_add(f, 0, 0, 4096, 0, &target[0]);
	rftl_add(f, 0, 32, 512, 0, &target[1]);
	rftl_finish(f, 0, 0);
	assert(target[0] == 6564 && target[1] == 4758);
}

static void buffering(struct read_ftl *f)
{
	struct rftl_stats *s = &f->channels[0].stats;

	for (int i = 0; i < 2; i++) {
		rftl_reset(f);
		u64 t = one(f, 0, 4096, 0);
		t = one(f, i ? 4096 : 2048, 4096, t);
		assert(one(f, 0, 4096, t) == t + (i ? 6564 : 2564));
		assert(s->misses == 2U + i && s->hits == 1U - i);
		assert(s->output_bytes == 12288);
	}
	rftl_reset(f);
	one(f, 0, 512, 0);
	one(f, 0, 512, 3999);
	one(f, 0, 512, 4000);
	assert(s->inflight == 1 && s->hits == 1 && s->misses == 1);
}

static void coalescing(struct read_ftl *f)
{
	u64 t[8];

	for (int n = 0; n < 2; n++) {
		rftl_reset(f);
		for (int i = 0; i < 8; i++)
			rftl_add(f, 0, i * (n ? 33 : 1), 512, 0, &t[i]);
		rftl_finish(f, 0, 0);
		assert(t[7] == (n ? 4814 : 6564));
		assert(f->host_reads == 8 && f->host_bytes == 4096);
		for (int i = 0; i < (n ? 8 : 1); i++)
			assert(f->channels[i].stats.misses == 1);
	}
	rftl_reset(f);
	rftl_add(f, 0, 0, 4096, 0, &t[0]);
	rftl_add(f, 0, 4, 4096, 0, &t[1]);
	rftl_finish(f, 0, 0);
	assert(f->channels[0].stats.output_bytes == 6144 && f->host_bytes == 8192);
	rftl_reset(f);
	assert(one(f, 7, 4096, 0) == 6564);
	assert(f->channels[0].stats.fragments == 2 && f->channels[0].stats.groups == 1);
	rftl_reset(f);
	assert(one(f, 31, 4096, 0) == 6314);
	assert(f->channels[0].stats.output_bytes == 512);
	assert(f->channels[1].stats.output_bytes == 3584);
}

static void bounded_batch(void)
{
	struct read_ftl f = {0};
	struct rftl_geometry g = sample;
	u64 t[10];

	g.logical_page_bytes = 512;
	g.flash_page_bytes = 32768;
	g.blocks_per_plane = 20;
	g.enable_page_coalescing = g.enable_page_buffer = g.enable_inflight_merge = false;
	assert(!rftl_init(&f, &g, CAP, 0, false, 1));
	for (int i = 0; i < 10; i++)
		rftl_add(&f, 0, 0, RFTL_MAX_IO, 0, &t[i]);
	rftl_finish(&f, 0, 0);
	assert(f.host_reads == 10 && f.host_bytes == 10 * RFTL_MAX_IO);
	assert(f.channels[0].stats.misses == 10 && f.channels[0].stats.groups == 10);
	assert(f.channels[0].stats.output_bytes == 10 * 32768);
	for (int i = 1; i < 10; i++)
		assert(t[i] > t[i - 1]);
	assert(one(&f, 0, 512, t[9]) == t[9] + 4758);
	rftl_destroy(&f);
}

struct thread_arg { struct read_ftl *ftl; u32 id; };

static void *submit(void *arg)
{
	struct thread_arg *a = arg;

	for (int i = 0; i < 1000; i++) {
		u64 t;

		rftl_add(a->ftl, a->id, 0, 512, 0, &t);
		rftl_finish(a->ftl, a->id, 0);
		assert(t >= 4758);
	}
	return NULL;
}

static void concurrent(struct read_ftl *f)
{
	pthread_t threads[2];
	struct thread_arg args[] = {{f, 0}, {f, 1}};

	rftl_reset(f);
	for (int i = 0; i < 2; i++)
		assert(!pthread_create(&threads[i], NULL, submit, &args[i]));
	for (int i = 0; i < 2; i++)
		assert(!pthread_join(threads[i], NULL));
	assert(f->host_reads == 2000 && f->channels[0].stats.misses == 1);
	assert(f->channels[0].stats.inflight == 1999);
	assert(f->channels[0].next_free == 4500 + 2000 * 250);
}

int main(void)
{
	struct read_ftl f = {0};

	geometry();
	assert(!rftl_init(&f, &sample, CAP, 0, false, 2));
	assert(f.capacity == CAP && !f.l2p);
	assert(rftl_lookup(&f, CAP / 4096 - 1).block == 39);
	assert(rftl_validate(&f, CAP / 512 - 1, 512) == RFTL_OK);
	assert(rftl_validate(&f, CAP / 512 - 1, 1024) == RFTL_RANGE);
	parallelism(&f);
	buffering(&f);
	coalescing(&f);
	concurrent(&f);
	rftl_destroy(&f);
	bounded_batch();
	puts("read_ftl: all model checks passed");
}
