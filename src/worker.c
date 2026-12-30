// SPDX-License-Identifier: GPL-2.0-only
/*
 * Based on code from https://github.com/snu-csl/nvmevirt
 * Copyright (C) 2026 VIA-Research, modified on 2026-04-07
 */

/**
 * @file
 * @brief Worker 数据搬运、批次完成处理和 NVMe CQE 发布。
 */
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/highmem.h>
#include <linux/sched/clock.h>

#include "committer.h"
#include "ftl/event.h"
#ifdef CONFIG_SWARMIO_PROFILE_REQ
#include "ftl/profile.h"
#endif
#include "common.h"
#include "dispatcher.h"
#include "nvmev/nvme_vdev.h"
#include "nvmev/pci.h"
#include "queue.h"
#include "worker.h"
#include "dsa/dsa.h"

#ifdef CONFIG_SWARMIO_DMA_WORKER
#ifdef CONFIG_SWARMIO_WORKER_SKIP_IO
static bool worker_using_dma = false;
#else
extern bool worker_using_dma;
#endif
extern int dma_timeout;
#endif
extern int num_dma_descs_per_worker;
extern int dma_batch_size;

#define PTRS_PER_PRP_LIST (1UL << (PAGE_SHIFT - 3))

#ifndef CONFIG_SWARMIO_COMMIT
void swarmio_proc_irqs(struct swarmio_worker *worker);
#endif
void swarmio_proc_io(struct swarmio_worker *worker,
		     unsigned long *last_io_time);

#ifdef CONFIG_SWARMIO_DMA_WORKER
/// @brief 按编译配置组装异步 DSA 批次，或同步搬运一个数据段。
static inline int __dsa_dma_issue(dma_ctx_t *ctx, dma_addr_t dma_dst,
				  dma_addr_t dma_src, size_t size, void *data,
				  void (*callback)(void *))
{
#ifdef CONFIG_SWARMIO_WORKER_BATCH_IO
	return dsa_dma_issue_async_batch(ctx, dma_dst, dma_src, size, data,
					 callback);
#else
	return dsa_dma_issue_sync_single(ctx, dma_dst, dma_src, size, data,
					 callback);
#endif
}
#endif

#ifndef CONFIG_SWARMIO_COMMIT
/**
 * @brief 在 CQ 有空位时写入 SQ head、SQ ID、CID 和阶段位。
 * @param w 数据已就绪的 I/O 工作项。
 * @return 已发布 CQE 时返回 true，CQ 满时返回 false 并保留工作项。
 */
static bool __fill_cq_result(struct swarmio_io_work *w)
{
	int i = 0;
	int sqid = w->cqe.sq_id;
	int cqid = w->cqid;
	int cqdb = cqid * 2 + 1;
#ifndef CONFIG_SWARMIO_DISP_ALLOC_WORKER_RR
	int new_db = vdev->dbs[cqdb];
	int old_db = vdev->old_dbs[cqdb];
#else
	int pos;
#endif
	struct nvme_completion_queue *cq = vdev->cqes[cqid];
	struct nvme_submission_queue *sq = vdev->sqes[sqid];
	struct nvme_completion *cqe_src, *cqe_dst;
	int cq_tail, next_cq_tail, cq_head, phase;
	u32 dword2, dword3;

	if (unlikely(!cq || !sq)) {
		swarmio_io_fault(vdev, -EIO);
		return false;
	}

#ifndef CONFIG_SWARMIO_DISP_ALLOC_WORKER_RR
	if (new_db != old_db) {
		cq->cq_head = new_db;
		vdev->old_dbs[cqdb] = new_db;
	}

	cq_tail = cq->cq_tail;
	cq_head = cq->cq_head;

	/* check whether cq is full */
	next_cq_tail = cq_tail + 1;
	if (unlikely(next_cq_tail == cq->queue_size))
		next_cq_tail = 0;
	if (unlikely(next_cq_tail == cq_head)) {
		SWARMIO_DEBUG_RL("cq %d is full!\n", cqid);
		return false;
	}

	phase = cq->phase;

	cqe_dst = __cq_entry_at(cq, cq_tail);
#else
	do {
		cq_tail = atomic_read(&cq->cq_tail);
		pos = cq_tail % cq->queue_size;

		next_cq_tail = cq_tail + 1;

		if (unlikely((next_cq_tail) % cq->queue_size ==
			     READ_ONCE(vdev->dbs[cqdb]))) {
			SWARMIO_DEBUG_RL("cq %d is full (tail: %d)!\n", cqid,
					 cq_tail % cq->queue_size);
			return false;
		}
	} while (atomic_cmpxchg(&cq->cq_tail, cq_tail, next_cq_tail) !=
		 cq_tail);
	phase = !((cq_tail / cq->queue_size) & 1);

	cqe_dst = __cq_entry_at(cq, pos);
#endif
	cqe_src = &w->cqe;

	/* write cqe */
	cqe_src->sq_head = sq->sq_head;
	cqe_src->status |= cpu_to_le16(phase & 1);
	memcpy((u32 *)cqe_dst + 2, (u32 *)cqe_src + 2, sizeof(u32) * 2);
	if (unlikely(READ_ONCE(trace_first_io)) &&
	    !test_bit(cqid, vdev->trace_cqe) &&
	    !test_and_set_bit(cqid, vdev->trace_cqe))
		SWARMIO_INFO("trace_io CQE_WRITE sqid=%d cqid=%d slot=%d cid=%u phase=%d\n",
			     sqid, cqid, cq_tail % cq->queue_size,
			     cqe_src->command_id, phase);

#ifndef CONFIG_SWARMIO_DISP_ALLOC_WORKER_RR
	/* update cq tail */
	if (++cq_tail == cq->queue_size) {
		cq_tail = 0;
		cq->phase = !phase;
	}
	cq->cq_tail = cq_tail;

	cq->interrupt_ready = true;
#else
	smp_store_release(&cq->interrupt_ready, true);
#endif

#ifdef CONFIG_SWARMIO_PROFILE_REQ
	const unsigned long long curr_nsecs = ktime_get_ns();
	w->nsecs_end_cpl = curr_nsecs;
#endif
	return true;
}

/**
 * @brief 在达到模型目标时刻后尝试完成已就绪的工作项。
 * @param[in,out] w 待完成的工作项，CQ 满时留待后续重试。
 * @note 启用跳过 I/O 的编译选项时，此处跳过目标时刻检查。
 */
static inline void __swarmio_complete(struct swarmio_io_work *w)
{
	unsigned long long curr_nsecs = ktime_get_ns();

#ifndef CONFIG_SWARMIO_WORKER_SKIP_IO
	if (w->nsecs_target <= curr_nsecs) {
#else
	{
#endif
		if (w->is_internal) {
			w->is_completed = true;
		} else {
#ifdef CONFIG_SWARMIO_PROFILE_REQ
			w->nsecs_start_cpl = curr_nsecs;
#endif
			w->is_completed = __fill_cq_result(w);
		}
	}
}
#endif

/// @brief 记录数据就绪，并在开启 profiling 时保存时间戳。
static inline void __swarmio_mark_copied(struct swarmio_io_work *w)
{
	w->is_copied = true;
#ifdef CONFIG_SWARMIO_PROFILE_REQ
	const unsigned long long curr_nsecs = ktime_get_ns();
#endif
#ifdef CONFIG_SWARMIO_PROFILE_REQ
	w->nsecs_copied = curr_nsecs;
#endif
}

/* Both the DMA callback and the polling loop can publish a CQE. A zero
 * target in event mode still belongs to the scheduler, even after DMA. */
static inline bool __swarmio_target_ready(struct swarmio_io_work *w)
{
	struct read_ftl *ftl = vdev->ns[0].ftl;

	return !ftl || !ftl->engine || smp_load_acquire(&w->nsecs_target);
}

#ifdef CONFIG_SWARMIO_DMA_WORKER
/**
 * @brief 回收 DSA 描述符时由 worker 调用，通知对应工作项数据已就绪。
 * @param data 最后一个传输段关联的工作项，其他段及填充项可传 NULL。
 */
static inline void __swarmio_dma_cb(void *data)
{
	struct swarmio_io_work *w;

	if (!data)
		return;
	w = (struct swarmio_io_work *)data;

	__swarmio_mark_copied(w);
#ifndef CONFIG_SWARMIO_COMMIT
	if (__swarmio_target_ready(w))
		__swarmio_complete(w);
#endif
}
#endif

/// @brief 用 CPU 解析 PRP 并在虚拟盘后备区和命令缓冲区之间拷贝 payload。
static void __swarmio_xfer_data(struct nvme_rw_command *cmd)
{
	size_t offset, length, remaining;
	int prp_offs = 0;
	int prp2_offs = 0;
	u64 paddr;
	u64 *paddr_list = NULL;
	size_t nsid = cmd->nsid - 1; // 0-based
	bool is_paddr_memremap = false;

	offset = __cmd_io_offset(cmd);
	length = __cmd_io_size(cmd);
	remaining = length;

	while (remaining) {
		size_t io_size;
		void *vaddr;
		size_t mem_offs = 0;
		bool is_vaddr_memremap = false;

		if (prp_offs == 0) {
			paddr = cmd->dptr.prp1;
		} else if (prp_offs == 1) {
			paddr = cmd->dptr.prp2;
			if (remaining > PAGE_SIZE) {
				if (pfn_valid(paddr >> PAGE_SHIFT)) {
					paddr_list =
						kmap_atomic_pfn(PRP_PFN(paddr));
				} else {
					paddr_list = memremap(paddr, PAGE_SIZE,
							      MEMREMAP_WT);
					is_paddr_memremap = true;
				}
				paddr_list =
					(u64 *)((uintptr_t)paddr_list +
						(paddr & PAGE_OFFSET_MASK));
				paddr = paddr_list[prp2_offs++];
			}
		} else {
			BUG_ON(prp2_offs == (PTRS_PER_PRP_LIST - 1) &&
			       remaining > PAGE_SIZE);
			paddr = paddr_list[prp2_offs++];
		}

		if (pfn_valid(paddr >> PAGE_SHIFT)) {
			vaddr = kmap_atomic_pfn(PRP_PFN(paddr));
		} else {
			vaddr = memremap(paddr, PAGE_SIZE, MEMREMAP_WT);
			is_vaddr_memremap = true;
		}

		io_size = min_t(size_t, remaining, PAGE_SIZE);

		if (paddr & PAGE_OFFSET_MASK) {
			mem_offs = paddr & PAGE_OFFSET_MASK;
			if (io_size + mem_offs > PAGE_SIZE)
				io_size = PAGE_SIZE - mem_offs;
		}

		if (cmd->opcode == nvme_cmd_write ||
		    cmd->opcode == nvme_cmd_zone_append) {
			memcpy(vdev->ns[nsid].mapped + offset, vaddr + mem_offs,
			       io_size);
		} else if (cmd->opcode == nvme_cmd_read) {
			memcpy_toio(vaddr + mem_offs,
				    vdev->ns[nsid].mapped + offset, io_size);
		}

		if (vaddr != NULL && !is_vaddr_memremap) {
			kunmap_atomic(vaddr);
			vaddr = NULL;
		} else if (vaddr != NULL && is_vaddr_memremap) {
			memunmap(vaddr);
			vaddr = NULL;
			is_vaddr_memremap = false;
		}

		remaining -= io_size;
		offset += io_size;
		prp_offs++;
	}

	if (paddr_list) {
		if (!is_paddr_memremap)
			kunmap_atomic(paddr_list);
		else if (is_paddr_memremap)
			memunmap(paddr_list);
	}
}

#ifdef CONFIG_SWARMIO_DMA_WORKER
/**
 * @brief 按读写方向提交一个连续的数据搬运段。
 * @param dma_ctx Worker 的 DSA 上下文。
 * @param opcode NVMe 操作码，READ 以 DRAM 为源，WRITE 以 DRAM 为目的。
 * @param paddr PRP 给出的设备可见地址。
 * @param storage_offset 相对后备 DRAM 起点的字节偏移。
 * @param io_size 本段的字节数。
 * @param callback_data 传给完成回调的工作项，可为空。
 * @return 提交或入批成功返回 0，失败返回错误。
 */
static inline int __swarmio_submit_dma(dma_ctx_t *dma_ctx, u8 opcode, u64 paddr,
				       size_t storage_offset, size_t io_size,
				       void *callback_data)
{
	if (opcode == nvme_cmd_write || opcode == nvme_cmd_zone_append) {
		return __dsa_dma_issue(
			dma_ctx, vdev->config.storage_start + storage_offset,
			paddr, io_size, callback_data, __swarmio_dma_cb);
	} else if (opcode == nvme_cmd_read) {
		return __dsa_dma_issue(
			dma_ctx, paddr,
			vdev->config.storage_start + storage_offset, io_size,
			callback_data, __swarmio_dma_cb);
	}

	return 0;
}

/**
 * @brief 解析 PRP1、PRP2 或 PRP 列表，并尽可能合并连续的地址段。
 * @param cmd NVMe 读写命令，包含 SLBA、长度与数据指针。
 * @param dma_ctx Worker 的 DSA 上下文。
 * @param w 与最后一个传输段关联的工作项。
 * @param paddr_list Worker 提供的 PRP 解析临时数组。
 * @return 成功返回 0，搬运提交失败返回负错误码。
 */
static int __swarmio_xfer_data_using_dma(struct nvme_rw_command *cmd,
					 dma_ctx_t *dma_ctx,
					 struct swarmio_io_work *w,
					 u64 *paddr_list)
{
	size_t offset, length, remaining;
	int prp_offs = 0;
	int prp2_offs = 0;
	int num_prps = 0;
	u64 paddr;
	u64 *tmp_paddr_list = NULL;
	size_t io_size;
	size_t mem_offs = 0;
	bool is_memremap;

	offset = __cmd_io_offset(cmd);
	length = __cmd_io_size(cmd);
	remaining = length;

	/* get the PRP list */
	while (remaining) {
		if (prp_offs == 0) {
			paddr = cmd->dptr.prp1;
		} else if (prp_offs == 1) {
			paddr = cmd->dptr.prp2;
			if (remaining > PAGE_SIZE) {
				if (pfn_valid(paddr >> PAGE_SHIFT)) {
					tmp_paddr_list =
						kmap_atomic_pfn(PRP_PFN(paddr));
					is_memremap = false;
				} else {
					tmp_paddr_list = memremap(
						paddr, PAGE_SIZE, MEMREMAP_WT);
					is_memremap = true;
				}
				tmp_paddr_list =
					(u64 *)((uintptr_t)tmp_paddr_list +
						(paddr & PAGE_OFFSET_MASK));

				paddr = tmp_paddr_list[prp2_offs++];
			}
		} else {
			BUG_ON(prp2_offs == (PTRS_PER_PRP_LIST - 1) &&
			       remaining > PAGE_SIZE);
			paddr = tmp_paddr_list[prp2_offs++];
		}

		io_size = min_t(size_t, remaining, PAGE_SIZE);

		mem_offs = paddr & PAGE_OFFSET_MASK;
		if (mem_offs) {
			if (io_size + mem_offs > PAGE_SIZE)
				io_size = PAGE_SIZE - mem_offs;
		}

		remaining -= io_size;
		paddr_list[prp_offs++] = paddr;
	}
	num_prps = prp_offs;

	if (unlikely(tmp_paddr_list)) {
		if (is_memremap)
			memunmap((void *)((uintptr_t)tmp_paddr_list &
					  PAGE_MASK));
		else
			kunmap_atomic((void *)((uintptr_t)tmp_paddr_list &
					       PAGE_MASK));
	}

	remaining = length;
	prp_offs = 0;

	/* Loop for data transfer */
	while (remaining) {
		size_t page_size = 0;
		int ret;
		mem_offs = 0;
		io_size = 0;

		paddr = paddr_list[prp_offs];
		page_size = min_t(size_t, remaining, PAGE_SIZE);

		mem_offs = paddr & PAGE_OFFSET_MASK;
		if (unlikely(mem_offs)) {
			if (page_size + mem_offs > PAGE_SIZE)
				page_size = PAGE_SIZE - mem_offs;
		}

		for (prp_offs++; prp_offs < num_prps; prp_offs++) {
			if (paddr_list[prp_offs] ==
			    paddr_list[prp_offs - 1] + PAGE_SIZE)
				page_size += PAGE_SIZE;
			else
				break;
		}

		io_size = min_t(size_t, remaining, page_size);

#ifdef CONFIG_SWARMIO_PROFILE_REQ
		w->nsecs_issued = ktime_get_ns();
#endif
		ret = __swarmio_submit_dma(dma_ctx, cmd->opcode, paddr, offset,
					   io_size,
					   io_size < remaining ? NULL : w);
		if (ret)
			return ret;

		remaining -= io_size;
		offset += io_size;
	}

	return 0;
}
#endif

/* DMA Workers only participate in timing windows when they are the event
 * owners. With independent NAND threads they still retire DMA/CQ work but
 * never touch a private Channel calendar. */
static void swarmio_worker_poll_ftl(struct swarmio_worker *worker)
{
	struct read_ftl *ftl = vdev->ns[0].ftl;

	if (!ftl || !ftl->engine || rftl_event_uses_dedicated_nand(ftl))
		return;
	rftl_poll_worker(ftl, ktime_get_ns(),
			 worker->disp_id *
				 vdev->config.num_workers_per_service_unit +
				 worker->id,
			 vdev->config.num_workers);
}

/**
 * @brief 推进本地环中尚未提交、等待完成或等待回收的工作项。
 * @param[in,out] worker 当前 worker 及其本地环、DSA 上下文。
 * @param[out] last_io_time 处理非空队列后更新的活动时间，以 jiffies 计。
 * @details 先处理未发出的请求，再尝试完成数据已就绪的请求。只回收从队首开始的连续已完成槽。
 * 在批处理模式下，还按阈值提交尾批或等待最老的在途批次。
 */
void swarmio_proc_io(struct swarmio_worker *worker, unsigned long *last_io_time)
{
	unsigned short i, max_count, issued_count = 0, completed_count = 0;
#ifdef CONFIG_SWARMIO_DMA_WORKER
	dma_ctx_t *ctx = worker->dma_ctx;
#endif
	struct swarmio_worker_local_queue *local_queue = &worker->local_queue;
	struct swarmio_io_work *w;
	unsigned short local_queue_tail = smp_load_acquire(&local_queue->tail);
	unsigned short new_local_queue_head;

	/* Paused or faulting service threads must still retire an already open
	 * channel-local window so the coordinator can finish its barrier. */
	if (unlikely(READ_ONCE(vdev->stop_flag) || atomic_read(&vdev->io_error)) &&
	    vdev->ns[0].ftl && rftl_event_is_local(vdev->ns[0].ftl))
		swarmio_worker_poll_ftl(worker);

	/* empty */
	if (local_queue->head == local_queue_tail) {
		/* A channel-local owner may have NAND work from another Worker's
		 * input even when this Worker has no local DMA slot. Progress must
		 * not depend on this queue being non-empty. */
		if (vdev->ns[0].ftl && vdev->ns[0].ftl->engine)
			swarmio_worker_poll_ftl(worker);
		return;
	}

#ifdef CONFIG_SWARMIO_COMMIT
	struct swarmio_commit_queue *commit_q = worker->commit_queue;
	struct swarmio_commit_desc *commit_desc;

	if (unlikely(!commit_q))
		return;
#endif
	max_count = dma_batch_size * num_dma_descs_per_worker;

	/* loop1: dma issue */
	i = local_queue->head;
	do {
		if (unlikely(READ_ONCE(vdev->stop_flag) ||
			     atomic_read(&vdev->io_error)))
			return;
		w = local_queue->works + i;

		/* issue i/o */
		if (!w->is_issued) {
			w->is_issued = true;
			if (!w->is_internal && unlikely(w->cqe.status ||
						       w->cmd.common.opcode == nvme_cmd_flush)) {
#ifdef CONFIG_SWARMIO_PROFILE_REQ
				w->nsecs_issued = ktime_get_ns();
#endif
				__swarmio_mark_copied(w);
			} else if (!w->is_internal) {
#if defined(CONFIG_SWARMIO_DMA_WORKER) && !defined(CONFIG_SWARMIO_WORKER_SKIP_IO)
				if (worker_using_dma) {
					int ret;

					ret = __swarmio_xfer_data_using_dma(
						&w->cmd.rw, ctx, w,
						worker->paddr_list);
					if (unlikely(ret)) {
						swarmio_io_fault(vdev, ret);
						return;
					}
				} else
#endif
				{
#ifdef CONFIG_SWARMIO_PROFILE_REQ
					w->nsecs_issued = ktime_get_ns();
#endif
#ifndef CONFIG_SWARMIO_WORKER_SKIP_IO
					__swarmio_xfer_data(&w->cmd.rw);
#endif
					__swarmio_mark_copied(w);
				}
			}
			issued_count++;
		}

		if (++i == local_queue->size)
			i = 0;
	} while (i != local_queue_tail && issued_count < max_count);

	/* Poll even if no further SQ entries arrive. Model progress is
	 * independent of the order in which DMA callbacks fire. */
	if (vdev->ns[0].ftl && vdev->ns[0].ftl->engine)
		swarmio_worker_poll_ftl(worker);

	/* loop2: completion */
	i = local_queue->head;
	new_local_queue_head = i;
	do {
		w = local_queue->works + i;

		/* complete */
		if (w->is_copied && !w->is_completed && __swarmio_target_ready(w)) {
#ifdef CONFIG_SWARMIO_COMMIT
			int old_commit_q_tail;
			int new_commit_q_tail;
			int tmp_commit_q_tail;
			bool reserved = false;

			old_commit_q_tail = atomic_read(&commit_q->tail);

			do {
				new_commit_q_tail = (old_commit_q_tail + 1) %
						    commit_q->size;

				if (unlikely(new_commit_q_tail ==
					     smp_load_acquire(
						     &commit_q->head))) {
					SWARMIO_DEBUG_RL(
						"worker %s: commit queue is full!\n",
						worker->thread_name);

					reserved = false;
					break;
				}

				tmp_commit_q_tail = atomic_cmpxchg(
					&commit_q->tail, old_commit_q_tail,
					new_commit_q_tail);
				if (tmp_commit_q_tail == old_commit_q_tail) {
					reserved = true;
					break;
				}
				old_commit_q_tail = tmp_commit_q_tail;

				cpu_relax();
			} while (true);

			if (!reserved) {
				break;
			}

			commit_desc = &commit_q->descs[old_commit_q_tail];

			/* populate commit desc */
			commit_desc->is_completed = false;
			if (w->is_internal) {
				commit_desc->is_internal = true;
			} else {
				commit_desc->is_internal = false;
				commit_desc->cqe.sq_id = w->cqe.sq_id;
				commit_desc->cqe.status = w->cqe.status;
				commit_desc->cqe.command_id =
					w->cmd.rw.command_id;
				commit_desc->cqid = w->cqid;
			}
			commit_desc->nsecs_target = w->nsecs_target;
#ifdef CONFIG_SWARMIO_PROFILE_REQ
			commit_desc->nsecs_start = w->nsecs_start;
			commit_desc->nsecs_issued = w->nsecs_issued;
			commit_desc->nsecs_copied = w->nsecs_copied;
#endif
			smp_store_release(&commit_desc->is_valid, true);

			w->is_completed = true;
#else
			__swarmio_complete(w);
#endif
			completed_count++;
		}

		if (w->is_completed && i == new_local_queue_head) {
			if (++new_local_queue_head == local_queue->size)
				new_local_queue_head = 0;
#ifdef CONFIG_SWARMIO_PROFILE_REQ
			__set_stats_add(&worker->stats_wait_issue,
					w->nsecs_issued, w->nsecs_enqueued);
			__set_stats_add(&worker->stats_copy, w->nsecs_copied,
					w->nsecs_issued);
#ifndef CONFIG_SWARMIO_COMMIT
			__set_stats_add(&worker->stats_wait_cpl,
					w->nsecs_start_cpl, w->nsecs_copied);
			__set_stats_add(&worker->stats_fill_cpl,
					w->nsecs_end_cpl, w->nsecs_start_cpl);
			if (!w->is_internal)
				rftl_completion(vdev->ns[0].ftl, &worker->ftl_sample_remaining,
						w->nsecs_start, w->nsecs_target, w->nsecs_issued,
						w->nsecs_copied, w->nsecs_end_cpl);
			if (w->nsecs_target > w->nsecs_start) {
				worker->stats_error.sum +=
					((w->nsecs_end_cpl - w->nsecs_target) *
					 1000ULL) /
					(w->nsecs_target - w->nsecs_start);
				worker->stats_error.count++;
			}
#endif
#endif
		}

		if (++i == local_queue->size)
			i = 0;
	} while (i != local_queue_tail && completed_count < max_count);

	/* advance head if it has changed */
	if (new_local_queue_head != local_queue->head) {
		smp_store_release(&local_queue->head, new_local_queue_head);
	}

#if defined(CONFIG_SWARMIO_DMA_WORKER) && defined(CONFIG_SWARMIO_WORKER_BATCH_IO)
	if (worker_using_dma) {
		if (__dsa_dma_is_issue_timeout_batch(ctx)) {
			int ret;

			ret = dsa_dma_issue_async_remaining_batch(ctx);
			if (unlikely(ret)) {
				swarmio_io_fault(vdev, ret);
				return;
			}
		}

		if (__dsa_dma_is_wait_timeout_batch(ctx)) {
			int ret;

			ret = dsa_dma_wait_oldest_batch(ctx, __swarmio_dma_cb);
			if (unlikely(ret))
				swarmio_io_fault(vdev, ret);
		}
	}
#endif

	*last_io_time = jiffies;
}

#ifndef CONFIG_SWARMIO_COMMIT
void swarmio_proc_irqs(struct swarmio_worker *worker)
{
	int qid, start, end, stride;
	struct nvme_completion_queue *cq;
	struct swarmio_dispatcher *dispatcher = worker->dispatcher;

	if (unlikely(!dispatcher))
		return;

	start = dispatcher->qids.start;
	end = dispatcher->qids.end;
	stride = dispatcher->qids.stride;

	if (unlikely(start == -1))
		return;

	for (qid = start; qid <= end; qid += stride) {
		if (worker->id !=
		    (((qid - start) / stride) % dispatcher->num_workers))
			continue;

		cq = vdev->cqes[qid];

		if (cq == NULL || !cq->irq_enabled)
			continue;

#ifdef CONFIG_SWARMIO_DISP_ALLOC_WORKER_RR
		if (smp_load_acquire(&cq->interrupt_ready)) {
			WRITE_ONCE(cq->interrupt_ready, false);
			vdev_signal_irq(cq->irq_vector);
		}
#else
		if (cq->interrupt_ready) {
			cq->interrupt_ready = false;
			vdev_signal_irq(cq->irq_vector);
		}
#endif
	}
}
#endif

/// @brief 推进本地请求和可选中断，并响应控制面的暂停屏障。
static int swarmio_worker_thread_fn(void *data)
{
	struct swarmio_worker *worker = (struct swarmio_worker *)data;
	unsigned long last_io_time = jiffies;

	SWARMIO_DEBUG("%s started on cpu %d (node %d)\n", worker->thread_name,
		      smp_processor_id(), cpu_to_node(smp_processor_id()));

	while (!kthread_should_stop()) {
		if (likely(READ_ONCE(vdev->is_threads_initialized) &&
			   !atomic_read(&vdev->io_error))) {
			swarmio_proc_io(worker, &last_io_time);
#ifndef CONFIG_SWARMIO_COMMIT
			swarmio_proc_irqs(worker);
#endif
		} else if (READ_ONCE(vdev->is_threads_initialized) &&
			   atomic_read(&vdev->io_error) && vdev->ns[0].ftl &&
			   rftl_event_is_local(vdev->ns[0].ftl)) {
			/* A faulting Worker may have skipped proc_io; keep it in
			 * the current window barrier until the coordinator quiesces. */
			swarmio_worker_poll_ftl(worker);
		}
		if (CONFIG_SWARMIO_IDLE_TIMEOUT != 0 &&
		    time_after(jiffies,
			       last_io_time +
				       (CONFIG_SWARMIO_IDLE_TIMEOUT * HZ)))
			schedule_timeout_interruptible(1);
		else
			cond_resched();

		__thread_wait_on_flag(&vdev->stop_flag, &vdev->num_waiting,
				      &vdev->wait_queue);
	}

	return 0;
}

/// @brief 分配 worker 本地环，初始化 DSA 上下文并将线程绑定到指定 CPU。
int swarmio_worker_init(struct nvme_vdev *vdev)
{
	unsigned int i, j;
#ifdef CONFIG_SWARMIO_DMA_WORKER
	int dev_id, wq_id;
#endif
	struct swarmio_worker *worker;
	struct swarmio_worker_local_queue *local_queue;
	size_t local_queue_size;
	int ret;

	unsigned int num_workers = vdev->config.num_workers;
	unsigned int num_workers_per_service_unit =
		vdev->config.num_workers_per_service_unit;

	local_queue_size =
		min_t(size_t, NR_WORKER_QUEUE_SIZE,
		      KMALLOC_MAX_SIZE / sizeof(struct swarmio_io_work));
	if (local_queue_size != NR_WORKER_QUEUE_SIZE)
		SWARMIO_WARN("worker queue size clipped from %u to %zu\n",
			     NR_WORKER_QUEUE_SIZE, local_queue_size);

	vdev->num_workers_initialized = 0;
	vdev->workers = kzalloc(sizeof(struct swarmio_worker) * num_workers,
				GFP_KERNEL);
	if (!vdev->workers)
		return -ENOMEM;

	for (i = 0; i < num_workers; i++) {
		worker = &vdev->workers[i];
		vdev->num_workers_initialized++;
		worker->id = i % num_workers_per_service_unit;
		worker->disp_id = i / num_workers_per_service_unit;
		worker->dispatcher = NULL;
#ifdef CONFIG_SWARMIO_COMMIT
		worker->commit_queue =
			&vdev->committers[worker->disp_id].commit_queue;
#endif
#ifdef CONFIG_SWARMIO_PROFILE_REQ
		__reset_stats(&worker->stats_wait_issue);
		__reset_stats(&worker->stats_copy);
		__reset_stats(&worker->stats_wait_cpl);
		__reset_stats(&worker->stats_fill_cpl);
		__reset_stats(&worker->stats_error);
#endif
		/* assign contig. cpus for each (dispatcher, workers) unit */
#ifdef CONFIG_SWARMIO_COMMIT
		j = worker->disp_id * (1 + num_workers_per_service_unit + 1) +
		    1 + worker->id;
#else
		j = worker->disp_id * (1 + num_workers_per_service_unit) + 1 +
		    worker->id;
#endif
		if (cpumask_weight(vdev->config.worker_cpu_mask))
			worker->cpu_id = cpumask_nth(
				i, vdev->config.worker_cpu_mask);
		else
			worker->cpu_id = cpumask_nth(j, vdev->config.cpu_mask);

		/* allocate and initialize work queue */
		local_queue = &worker->local_queue;
		local_queue->size = local_queue_size;
		local_queue->works = kzalloc(sizeof(struct swarmio_io_work) *
						     local_queue->size,
					     GFP_KERNEL);
		if (!local_queue->works) {
			ret = -ENOMEM;
			goto err;
		}
		local_queue->head = 0;
		local_queue->tail = 0;
#ifdef CONFIG_SWARMIO_DMA_WORKER
		worker->paddr_list =
			kzalloc(sizeof(u64) * PTRS_PER_PRP_LIST, GFP_KERNEL);
		if (!worker->paddr_list) {
			ret = -ENOMEM;
			goto err;
		}
#endif

		snprintf(worker->thread_name, sizeof(worker->thread_name),
			 "swarmio_worker_%d-%d", worker->disp_id, worker->id);

#ifdef CONFIG_SWARMIO_DMA_WORKER
		/* allocate and initialize dma context */
		if (worker_using_dma) {
			dsa_assign_wq_by_group_disagg(worker->disp_id,
						      worker->id + 1, &dev_id,
						      &wq_id);
			worker->dma_ctx =
				kzalloc(sizeof(dma_ctx_t), GFP_KERNEL);
			if (!worker->dma_ctx) {
				ret = -ENOMEM;
				goto err;
			}
#ifdef CONFIG_SWARMIO_WORKER_BATCH_IO
			ret = dsa_dma_ctx_batch_init(worker->dma_ctx, dev_id,
						     wq_id, dma_batch_size,
						     num_dma_descs_per_worker,
						     dma_timeout);
#else
			ret = dsa_dma_ctx_single_init(worker->dma_ctx, dev_id,
						      wq_id,
						      num_dma_descs_per_worker,
						      dma_timeout);
#endif
			if (ret) {
				SWARMIO_ERROR("%s: dma ctx init failed!\n",
					      worker->thread_name);
				kfree(worker->dma_ctx);
				worker->dma_ctx = NULL;
				goto err;
			}
			SWARMIO_DEBUG("%s assigned %s\n", worker->thread_name,
				      worker->dma_ctx->wq->name);
		}
#endif

		worker->task_struct = kthread_create(swarmio_worker_thread_fn,
						     worker, "%s",
						     worker->thread_name);
		if (IS_ERR(worker->task_struct)) {
			ret = PTR_ERR(worker->task_struct);
			worker->task_struct = NULL;
			goto err;
		}

		kthread_bind(worker->task_struct, worker->cpu_id);
		wake_up_process(worker->task_struct);
	}

	return 0;

err:
	swarmio_worker_exit(vdev);
	return ret ? ret : -EIO;
}

/// @brief 停止已启动的 worker 并释放其本地环和 DMA 上下文。
void swarmio_worker_exit(struct nvme_vdev *vdev)
{
	unsigned int i;
	struct swarmio_worker *worker;

	if (!vdev->workers)
		return;

	for (i = 0; i < vdev->num_workers_initialized; i++) {
		worker = &vdev->workers[i];

		if (!IS_ERR_OR_NULL(worker->task_struct)) {
			kthread_stop(worker->task_struct);
		}

#ifdef CONFIG_SWARMIO_DMA_WORKER
		if (worker->dma_ctx) {
#ifdef CONFIG_SWARMIO_WORKER_BATCH_IO
			dsa_dma_ctx_batch_remove(worker->dma_ctx);
#else
			dsa_dma_ctx_single_remove(worker->dma_ctx);
#endif
		}
#endif

		if (worker->dispatcher)
			worker->dispatcher->workers[worker->id] = NULL;

		mb();

#ifdef CONFIG_SWARMIO_DMA_WORKER
		kfree(worker->dma_ctx);
		kfree(worker->paddr_list);
#endif
		kfree(worker->local_queue.works);
	}

	kfree(vdev->workers);
	vdev->workers = NULL;
	vdev->num_workers_initialized = 0;
}

static int swarmio_nand_thread_fn(void *data)
{
	struct swarmio_event_thread *thread = data;

	while (!kthread_should_stop()) {
		bool busy = false;

		if (READ_ONCE(vdev->is_threads_initialized)) {
			struct read_ftl *ftl = vdev->ns[0].ftl;

			if (ftl && ftl->engine) {
				rftl_nand_poll_worker(ftl, ktime_get_ns(), thread->id,
						      vdev->num_nand_workers_initialized);
				busy = rftl_role_busy(ftl);
			}
		}
		if (busy) {
			cpu_relax();
			cond_resched();
		} else {
			usleep_range(1, 2);
		}
		__thread_wait_on_flag(&vdev->stop_flag, &vdev->num_waiting,
				      &vdev->wait_queue);
	}
	return 0;
}

static int swarmio_coordinator_thread_fn(void *data)
{
	while (!kthread_should_stop()) {
		bool busy = false;

		if (READ_ONCE(vdev->is_threads_initialized)) {
			struct read_ftl *ftl = vdev->ns[0].ftl;

			if (ftl && ftl->engine) {
				rftl_coordinator_poll(ftl, ktime_get_ns());
				busy = rftl_role_busy(ftl);
			}
		}
		if (busy) {
			cpu_relax();
			cond_resched();
		} else {
			usleep_range(1, 2);
		}
		__thread_wait_on_flag(&vdev->stop_flag, &vdev->num_waiting,
				      &vdev->wait_queue);
	}
	return 0;
}

int swarmio_event_roles_init(struct nvme_vdev *vdev)
{
	struct read_ftl *ftl = vdev->ns[0].ftl;
	unsigned int i, count;
	int ret;

	vdev->nand_threads = NULL;
	vdev->num_nand_workers_initialized = 0;
	vdev->coordinator_task = NULL;
	if (!ftl || !ftl->engine)
		return 0;
	count = rftl_event_nand_workers(ftl);
	if (!count && !rftl_event_uses_dedicated_coordinator(ftl))
		return 0;
	if (count) {
		vdev->nand_threads = kcalloc(count, sizeof(*vdev->nand_threads),
					     GFP_KERNEL);
		if (!vdev->nand_threads)
			return -ENOMEM;
		for (i = 0; i < count; i++) {
			struct swarmio_event_thread *thread =
				&vdev->nand_threads[i];

			thread->id = i;
			thread->task = kthread_create(swarmio_nand_thread_fn,
						      thread, "swarmio_nand_%u", i);
			if (IS_ERR(thread->task)) {
				ret = PTR_ERR(thread->task);
				thread->task = NULL;
				swarmio_event_roles_exit(vdev);
				return ret;
			}
			kthread_bind(thread->task,
				     cpumask_nth(i, vdev->config.nand_cpu_mask));
			wake_up_process(thread->task);
			vdev->num_nand_workers_initialized = i + 1;
		}
	}
	if (rftl_event_uses_dedicated_coordinator(ftl)) {
		vdev->coordinator_task =
			kthread_create(swarmio_coordinator_thread_fn, NULL,
				       "swarmio_coordinator");
		if (IS_ERR(vdev->coordinator_task)) {
			ret = PTR_ERR(vdev->coordinator_task);
			vdev->coordinator_task = NULL;
			swarmio_event_roles_exit(vdev);
			return ret;
		}
		kthread_bind(vdev->coordinator_task,
			     vdev->config.coordinator_cpu);
		wake_up_process(vdev->coordinator_task);
	}
	return 0;
}

void swarmio_event_roles_exit(struct nvme_vdev *vdev)
{
	unsigned int i;

	if (vdev->ns && vdev->ns[0].ftl && vdev->ns[0].ftl->engine)
		rftl_event_abort_windows(vdev->ns[0].ftl);
	/* C is created last, so stop it first. This also releases a coordinator
	 * that is waiting on owner generations before their tasks are stopped. */
	if (vdev->coordinator_task)
		kthread_stop(vdev->coordinator_task);
	vdev->coordinator_task = NULL;
	if (vdev->nand_threads) {
		for (i = 0; i < vdev->num_nand_workers_initialized; i++)
			if (vdev->nand_threads[i].task)
				kthread_stop(vdev->nand_threads[i].task);
		kfree(vdev->nand_threads);
		vdev->nand_threads = NULL;
	}
	vdev->num_nand_workers_initialized = 0;
}
