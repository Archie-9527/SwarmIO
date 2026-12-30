"""Local regression checks. They do not load modules or submit hardware I/O."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def source_function(path, name):
    source = (ROOT / path).read_text()
    pattern = rf'^(?:static (?:inline )?)?(?:int|bool|void) {name}\([^;]*?\n\{{.*?^\}}'
    return re.search(pattern, source, re.M | re.S).group()


class StabilityTests(unittest.TestCase):
    def run_c_check(self, program):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp, 'check')
            subprocess.run(['cc', '-std=c11', '-x', 'c', '-', '-o', str(exe)],
                           input=program, text=True, check=True)
            subprocess.run([str(exe)], check=True, timeout=5)

    @unittest.skipUnless(shutil.which('cc'), 'C compiler unavailable')
    def test_direct_dispatch_worker_prefix(self):
        stubs = r"""
#include <stdbool.h>
#include <stdint.h>
#include <assert.h>
typedef uint32_t u32;
typedef unsigned long long u64;
#define RFTL_DIRECT_BATCH_MAX 32
#define smp_load_acquire(p) (*(p))
#define smp_store_release(p, x) (*(p) = (x))
#define le64_to_cpu(x) (x)
#define unlikely(x) (x)
#define __get_worker(sqid, d) 0
#define nvme_cmd_read 2
struct rftl_direct_read { u64 slba, *target; };
struct nvme_command { struct { int opcode; } common; struct { u64 slba; int length, command_id; } rw; };
struct nvme_submission_queue {
    struct nvme_command cmd_buffer[8]; int *statuses; u64 nsecs_targets[8];
    int cqid, queue_size, sq_head;
};
struct swarmio_io_work {
    struct nvme_command cmd;
    struct { int sq_id, command_id, status; } cqe;
    int cqid, is_internal, is_issued, is_copied, is_completed;
    u64 nsecs_target;
};
struct swarmio_worker_local_queue { struct swarmio_io_work works[5]; unsigned short size, head, tail; };
struct swarmio_worker { struct swarmio_worker_local_queue local_queue; };
struct swarmio_dispatcher { struct swarmio_worker *workers[1]; int id; };
struct read_ftl { int dummy; };
static struct { struct { struct read_ftl *ftl; } ns[1]; struct nvme_submission_queue *sqes[2]; } dev, *vdev=&dev;
static u32 rftl_direct_batch_size(struct read_ftl *ftl) { return 32; }
static int limit, attempted, full;
static bool rftl_direct_defer_read(struct read_ftl *f, u32 d, u64 slba) {
    return full;
}
static u32 rftl_submit_direct_batch(struct read_ftl *f, u32 d, struct rftl_direct_read *r, u32 count) {
    attempted=count;
    u32 i=0;
    for (; i<count && i<limit; i++) {
        assert(*r[i].target == r[i].slba + 1000);
        *r[i].target=0;
    }
    return i;
}
"""
        exercise = r"""
int main(void) {
    struct swarmio_worker w = { .local_queue={.size=5,.head=3,.tail=4} };
    struct swarmio_dispatcher d = { .workers={&w} };
    struct swarmio_worker_local_queue *q=&w.local_queue;
    int status[8]={0};
    struct nvme_submission_queue sq={.statuses=status,.cqid=7,.queue_size=8,.sq_head=3};
    vdev->sqes[1]=&sq;
    for(int i=0;i<8;i++){
        sq.cmd_buffer[i].common.opcode=nvme_cmd_read;
        sq.cmd_buffer[i].rw.slba=i;
        sq.cmd_buffer[i].rw.command_id=123+i;
        sq.nsecs_targets[i]=1000+i;
    }
    bool blocked=false;
    full=1;
    assert(!dispatch_direct_reads(1,3,5,&d,&blocked) && blocked);
    assert(!attempted && q->tail==4 && sq.sq_head==3 && !q->works[4].nsecs_target);
    full=0;
    blocked=false;
    limit=2;
    assert(dispatch_direct_reads(1,3,5,&d,&blocked)==2 && blocked && attempted==3);
    assert(q->tail==1 && sq.sq_head==5 && q->works[0].cqe.command_id==127);
    assert(!q->works[4].nsecs_target && q->works[1].nsecs_target==1005);
    assert(sq.nsecs_targets[5]==1005);
    blocked=false;
    limit=0;
    assert(!dispatch_direct_reads(1,5,3,&d,&blocked) && blocked);
    assert(q->tail==1 && sq.sq_head==5);
    blocked=false;
    limit=32;
    q->head=0;
    status[6]=11;
    assert(dispatch_direct_reads(1,5,3,&d,&blocked)==1 && !blocked);
    assert(!dispatch_direct_reads(1,6,2,&d,&blocked));
    status[6]=0;
    sq.cmd_buffer[6].common.opcode=0;
    assert(!dispatch_direct_reads(1,6,2,&d,&blocked));
    sq.cmd_buffer[6].common.opcode=nvme_cmd_read;
    sq.cmd_buffer[6].rw.length=1;
    assert(!dispatch_direct_reads(1,6,2,&d,&blocked));
    sq.cmd_buffer[6].rw.length=0;
    assert(dispatch_direct_reads(1,6,2,&d,&blocked)==2);
    assert(q->tail==4 && sq.sq_head==0 && !blocked);
    assert(!dispatch_direct_reads(1,0,1,&d,&blocked));
}
"""
        self.run_c_check(stubs + source_function('src/dispatcher.c', 'dispatch_direct_reads') + exercise)

    @unittest.skipUnless(shutil.which('cc'), 'C compiler unavailable')
    def test_backpressure_resumes_at_next_sq(self):
        stubs = r"""
#include <stdbool.h>
#include <stddef.h>
#include <assert.h>
#define unlikely(x) (x)
#define READ_ONCE(x) (x)
#define atomic_read(p) (*(p))
#define SWARMIO_INFO(...) ((void)0)
#define test_bit(...) 0
#define set_bit(...) ((void)0)
struct swarmio_dispatcher { struct {int start, end, stride;} qids; int resume_qid; };
static struct { int dbs[16], old_dbs[16], stop_flag, io_error; void *sqes[8]; } dev, *vdev=&dev;
static int paused, trace_first_io, seen;
#define rftl_backpressured(f) paused
static int swarmio_dispatch_sq(int qid, int tail, int head, struct swarmio_dispatcher *d)
{
    seen = qid;
    paused = 1;
    return head + 1;
}
"""
        exercise = r"""
int main(void) {
    struct swarmio_dispatcher d = {{1, 6, 2}, 0};
    for (int i=1; i<=6; i++) {
        dev.dbs[2*i] = 10;
        dev.sqes[i] = &dev;
    }
    for (int i=0; i<9; i++) {
        paused = 0;
        assert(swarmio_proc_submission_queues(&d));
        assert(seen == 1 + 2*(i%3));
        assert(!swarmio_proc_submission_queues(&d));
    }
    d.qids.start = 2;
    paused = 0;
    assert(swarmio_proc_submission_queues(&d) && seen == 2);
}
"""
        self.run_c_check(stubs + source_function('src/dispatcher.c', 'swarmio_proc_submission_queues')
                         + exercise)

    @unittest.skipUnless(shutil.which('cc'), 'C compiler unavailable')
    def test_admin_reset_reused_addresses(self):
        stubs = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
typedef unsigned int u32;
#define PAGE_SIZE 4096
#define PAGE_SHIFT 12
#define DIV_ROUND_UP(n,d) (((n)+(d)-1)/(d))
#define kzalloc(n,g) calloc(1,n)
#define kcalloc(n,s,g) calloc(n,s)
#define kfree free
#define pfn_to_page(n) (n)
#define page_address(n) ((void *)(unsigned long)(n))
#define atomic_read(p) (*(p))
#define atomic_set(p,v) (*(p)=(v))
#define WRITE_ONCE(x,y) ((x)=(y))
#define smp_mb() ((void)0)
#define smp_wmb() ((void)0)
#define SWARMIO_ERROR(...) ((void)0)
#define SWARMIO_INFO(...) ((void)0)
#define swarmio_quiesce_io(v,d) 0
#define rftl_event_drain(f,on) ((void)0)
#define swarmio_resume_io(v) ((void)0)
#define swarmio_io_fault(v,r) abort()
#define vdev_delete_sq(s) abort()
#define vdev_delete_cq(c) abort()
#define vdev_signal_irq(n) ((void)0)
struct nvme_command { char bytes[64]; };
struct nvme_completion { char bytes[16]; };
struct __nvme_bar { u32 aqa,asq,acq,cc; };
struct nvme_ctrl_regs {
    u32 u_aqa,u_asq,u_acq,u_cc;
    struct {u32 asqs,acqs;} aqa;
    struct {u32 rdy,cfs,shst;} csts;
};
struct nvme_admin_queue {
    unsigned cq_head,phase,sq_depth,cq_depth;
    struct nvme_command **nvme_sq;
    struct nvme_completion **nvme_cq;
};
struct swarmio_dispatcher { int id; struct {int start,end;} qids; };
static int resets;
#define rftl_reset(ptr) (++resets)
static struct {
    struct {void *ftl;} ns[1];
    struct __nvme_bar *old_bar;
    struct nvme_ctrl_regs *bar;
    struct nvme_admin_queue *admin_q;
    struct swarmio_dispatcher *dispatchers;
    struct nvme_submission_queue **sqes;
    struct nvme_completion_queue **cqes;
    unsigned num_sq,num_cq,num_service_units_initialized;
    int io_error,fault_drain_attempted,dbs[2],old_dbs[2];
} dev, *vdev=&dev;
static int calls;
static void vdev_proc_admin_sq_entry(int slot) { assert(slot==0); ++calls; }
"""
        exercise = r"""
int main(void) {
    struct __nvme_bar old={1,4096,8192,0};
    struct nvme_ctrl_regs bar={1,4096,8192,0,{63,255}};
    struct swarmio_dispatcher d={0};
    dev.bar=&bar; dev.old_bar=&old; dev.ns[0].ftl=&dev;
    for (int i=0;i<3;++i) {
        bar.u_cc=1;
        assert(swarmio_proc_bars(&d) && bar.csts.rdy);
        assert(!dev.dbs[0] && !dev.old_dbs[0] && !dev.dbs[1] && !dev.old_dbs[1]);
        dev.dbs[0]=1;
        assert(swarmio_proc_admin_queues(&d) && calls==i+1);
        dev.dbs[0]=dev.old_dbs[0]=4;
        dev.dbs[1]=dev.old_dbs[1]=4;
        bar.u_cc=0;
        assert(swarmio_proc_bars(&d) && !bar.csts.rdy && !dev.admin_q);
        assert(resets == i+1);
    }
}
"""
        self.run_c_check('\n'.join((stubs, source_function('src/dispatcher.c', 'swarmio_proc_bars'),
                                    source_function('src/dispatcher.c', 'swarmio_proc_admin_queues'),
                                    exercise)))

    @unittest.skipUnless(shutil.which('cc'), 'C compiler unavailable')
    def test_batch_reads_sqes_and_checks_each_nsid_before_dispatch(self):
        stubs = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
typedef uint32_t u32;
#define CONFIG_SWARMIO_DISP_COALESCE_SQE 1
#define CONFIG_SWARMIO_AGGREGATED_TIMING_UPDATE 1
#define NR_MAX_FETCH_SQE 1024
#define SWARMIO_ERROR(...) ((void)0)
#define le32_to_cpu(x) (x)
#define likely(x) (x)
#define unlikely(x) (x)
#define min(a,b) ((a) < (b) ? (a) : (b))
#define ktime_get_ns() (1ULL)
#define swarmio_trace_sqe(...) ((void)0)
static int batch_locked;
#define rftl_backpressured(f) false
#define rftl_batch_lock(f) do { assert(!batch_locked); batch_locked = 1; } while (0)
#define rftl_batch_unlock(f) do { assert(batch_locked); batch_locked = 0; } while (0)
static bool rftl_event_direct_dispatch(const void *f) { return false; }
struct nvme_command { struct { u32 nsid; } common; };
struct swarmio_dispatcher;
struct swarmio_nvme_ns {
    void *ftl;
    void (*sched_nvme_cmd_aggregated)(struct swarmio_nvme_ns *,
        struct nvme_command *, unsigned long long, unsigned long long *,
        uint16_t *, int, struct swarmio_dispatcher *);
};
struct nvme_submission_queue {
    int fetched_pos, queue_size;
    struct nvme_command *cmd_buffer, *source, *mapped;
    unsigned long long *nsecs_targets;
    uint16_t *statuses;
};
struct nvme_vdev {
    unsigned int num_ns;
    struct swarmio_nvme_ns *ns;
    struct nvme_submission_queue *sqes[2];
};
static struct nvme_vdev *vdev;
static int io_error, scheduled, dispatched, mmio_reads, blocked;
static void swarmio_io_fault(struct nvme_vdev *dev, int error) { io_error = error; }
static void memcpy_fromio(void *dst, const void *src, size_t bytes)
{
    ++mmio_reads;
    memcpy(dst, src, bytes);
}
static struct nvme_command *__sq_entry_at(struct nvme_submission_queue *sq, int i)
{
    return &sq->source[i];
}
static bool __dispatch_sq_entry(int qid, int slot, size_t *size,
                               struct swarmio_dispatcher *disp)
{
    if (blocked)
        return false;
    ++dispatched;
    return true;
}
static void schedule_batch(struct swarmio_nvme_ns *ns, struct nvme_command *cmds,
                           unsigned long long now, unsigned long long *targets,
                           uint16_t *statuses, int count, struct swarmio_dispatcher *disp)
{
    assert(ns == vdev->ns);
    if (ns->ftl) {
        assert(statuses);
        for (int i = 0; i < count; i++) {
            statuses[i] = cmds[i].common.nsid == 1 ? 0 : 11;
            targets[i] = now + scheduled + i;
        }
    }
    scheduled += count;
}
"""
        exercise = r"""
int main(void)
{
    struct swarmio_nvme_ns ns = { .sched_nvme_cmd_aggregated = schedule_batch };
    struct nvme_command source[4] = {0}, buffer[4] = {0};
    unsigned long long targets[4] = {0};
    struct nvme_submission_queue sq = {
        .queue_size = 4, .cmd_buffer = buffer, .source = source, .nsecs_targets = targets,
    };
    struct nvme_vdev dev = { .num_ns = 1, .ns = &ns, .sqes = {NULL, &sq} };
    vdev = &dev;

    assert(swarmio_dispatch_sq(1, 2, 0, NULL) == 0);
    assert(io_error == -EIO && sq.fetched_pos == 0 && scheduled == 0 && dispatched == 0);

    io_error = 0;
    source[0].common.nsid = 1;
    source[1].common.nsid = 2;
    assert(swarmio_dispatch_sq(1, 2, 0, NULL) == 0);
    assert(io_error == -EIO && sq.fetched_pos == 0 && scheduled == 0 && dispatched == 0);

    io_error = 0;
    struct nvme_command device_source[4] = {0};
    device_source[0].common.nsid = 1;
    device_source[1].common.nsid = 1;
    sq.mapped = device_source;
    assert(swarmio_dispatch_sq(1, 2, 0, NULL) == 2);
    assert(io_error == 0 && sq.fetched_pos == 2 && scheduled == 2 && dispatched == 2);
    assert(mmio_reads == 1);

    uint16_t statuses[4] = {0};
    ns.ftl = &dev;
    sq.statuses = statuses;
    device_source[2].common.nsid = 0;
    device_source[3].common.nsid = 1;
    blocked = 1;
    assert(swarmio_dispatch_sq(1, 0, 2, NULL) == 2);
    assert(sq.fetched_pos == 0 && scheduled == 4 && dispatched == 2);
    assert(statuses[2] == 11 && statuses[3] == 0 && targets[2] == 3);
    blocked = 0;
    assert(swarmio_dispatch_sq(1, 0, 2, NULL) == 0);
    assert(scheduled == 4 && dispatched == 4 && mmio_reads == 2);
    statuses[0] = 11;
    assert(swarmio_dispatch_sq(1, 1, 0, NULL) == 1);
    assert(statuses[0] == 0 && scheduled == 5 && dispatched == 5);
}
"""
        functions = ('swarmio_validate_sqe_nsid', 'swarmio_copy_sqes', 'swarmio_dispatch_sq')
        program = '\n'.join((stubs, *(source_function('src/dispatcher.c', fn) for fn in functions),
                             exercise))
        self.run_c_check(program)

    @unittest.skipUnless(shutil.which('cc'), 'C compiler unavailable')
    def test_dma_timeout_keeps_inflight_records(self):
        functions = (
            ('dsa/dsa.h', '__dsa_sync_wait'),
            ('dsa/single.c', 'dsa_dma_wait_one_single'),
            ('dsa/single.c', 'dsa_dma_single_idle'),
            ('dsa/batch.c', 'dsa_dma_wait_oldest_batch'),
            ('dsa/batch.c', 'dsa_dma_batch_idle'),
        )
        stubs = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint64_t u64;
typedef int64_t s64;
static unsigned long jiffies;
#define READ_ONCE(x) (x)
#define dma_rmb() ((void)0)
#define msecs_to_jiffies(x) (x)
#define time_after_eq(a,b) ((a) >= (b))
#define cpu_relax() (++jiffies)
#define cond_resched() ((void)0)
#define local_clock() (0)
#define clamp(v,lo,hi) (v)
#define unlikely(x) (x)
#define SWARMIO_WARN_RL(...) ((void)0)
#define SWARMIO_ERROR_RL(...) ((void)0)
#define SWARMIO_ERROR(...) ((void)0)
#define SWARMIO_DEBUG_RL(...) ((void)0)
#define DSA_COMP_NONE 0
#define DSA_COMP_SUCCESS 1
#define test_bit(i,a) ((a)[0] & (1UL << (i)))
#define clear_bit(i,a) ((a)[0] &= ~(1UL << (i)))
#define for_each_set_bit(i,a,n) for (i = 0; i < (n); ++i) if (test_bit(i,a))
struct completion_record { unsigned char status; };
struct idxd_wq { int id; };
struct idxd_desc { struct completion_record *completion; struct idxd_wq *wq; };
struct dsa_dma_ctx_single {
    struct idxd_desc **single_descs;
    unsigned long issued_mask[1], last_wait_time;
    int num_descs, curr_desc, timeout;
    void **data;
};
struct list_head { struct list_head *prev, *next; };
#define list_empty(h) ((h)->next == (h))
#define list_first_entry(h,t,m) ((t*)((char*)((h)->next) - offsetof(t,m)))
static void list_del(struct list_head *node)
{
    node->prev->next = node->next;
    node->next->prev = node->prev;
}
struct dsa_batch_desc {
    struct idxd_desc *idxd_desc;
    struct completion_record *lv2_compls;
    struct list_head node;
    int id, num_filled;
    void **data;
};
struct dsa_dma_ctx_batch {
    struct list_head issued_descs;
    struct dsa_batch_desc *batch_descs;
    unsigned long issued_mask[1];
    int num_descs, timeout;
    u64 last_wait_time;
    s64 batch_sync_timeout_ns;
};
"""
        exercise = r"""
static void complete(void *arg) { ++*(int *)arg; }

int main(void)
{
    int completed = 0;
    void *args[] = { &completed };
    struct completion_record record = { DSA_COMP_NONE };
    struct idxd_desc desc = { .completion = &record };
    struct idxd_desc *descs[] = { &desc };
    struct dsa_dma_ctx_single single = {
        .single_descs = descs, .issued_mask = {1},
        .num_descs = 1, .data = args, .timeout = 2
    };
    assert(dsa_dma_wait_one_single(&single, 0, complete) == -ETIMEDOUT);
    assert(single.issued_mask[0] == 1 && completed == 0);
    assert(!dsa_dma_single_idle(&single));
    record.status = DSA_COMP_SUCCESS;
    assert(dsa_dma_single_idle(&single));
    assert(dsa_dma_wait_one_single(&single, 0, complete) == 0);
    assert(single.issued_mask[0] == 0 && completed == 1);

    struct dsa_batch_desc work = {
        .idxd_desc = &desc, .lv2_compls = &record, .num_filled = 1, .data = args
    };
    struct dsa_dma_ctx_batch batch = {
        .batch_descs = &work, .issued_mask = {1}, .num_descs = 1, .timeout = 2
    };
    batch.issued_descs.next = batch.issued_descs.prev = &work.node;
    work.node.next = work.node.prev = &batch.issued_descs;
    record.status = DSA_COMP_NONE;
    assert(dsa_dma_wait_oldest_batch(&batch, complete) == -ETIMEDOUT);
    assert(batch.issued_mask[0] == 1 && work.num_filled == 1 && completed == 1);
    assert(!list_empty(&batch.issued_descs) && !dsa_dma_batch_idle(&batch));
    record.status = DSA_COMP_SUCCESS;
    assert(dsa_dma_batch_idle(&batch));
    assert(dsa_dma_wait_oldest_batch(&batch, complete) == 0);
    assert(batch.issued_mask[0] == 0 && work.num_filled == 0 && completed == 2);
    assert(list_empty(&batch.issued_descs));

    work.data[0] = &completed;
    work.num_filled = 1;
    batch.issued_mask[0] = 1;
    batch.issued_descs.next = batch.issued_descs.prev = &work.node;
    work.node.next = work.node.prev = &batch.issued_descs;
    record.status = 5;
    assert(dsa_dma_batch_idle(&batch));
    assert(dsa_dma_wait_oldest_batch(&batch, complete) == -EIO);
    assert(batch.issued_mask[0] == 0 && work.num_filled == 0 && completed == 2);
    assert(list_empty(&batch.issued_descs));
}
"""
        program = '\n'.join((stubs, *(source_function(*fn) for fn in functions), exercise))
        self.run_c_check(program)

    @unittest.skipUnless(shutil.which('cc'), 'C compiler unavailable')
    def test_quiesce_clears_work_only_after_hardware_stops(self):
        stubs = r"""
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#define CONFIG_SWARMIO_DSA 1
#define CONFIG_SWARMIO_WORKER_BATCH_IO 1
#define SWARMIO_STOP_TIMEOUT_MS 3
#define SWARMIO_ERROR(...) ((void)0)
#define msecs_to_jiffies(x) (x)
#define time_after_eq(a,b) ((a) >= (b))
#define dma_rmb() ((void)0)
static unsigned long jiffies;
static int complete_at, pause_error;
static void usleep_range(int min, int max) { ++jiffies; }
struct dsa_dma_ctx_single { bool reset; };
struct dsa_dma_ctx_batch { bool reset; };
struct swarmio_dispatcher { struct dsa_dma_ctx_single *dma_ctx; };
struct swarmio_worker {
    struct dsa_dma_ctx_batch *dma_ctx;
    struct { unsigned short head, tail; } local_queue;
};
struct read_ftl;
struct swarmio_nvme_ns { struct read_ftl *ftl; };
struct nvme_vdev {
    unsigned int num_service_units_initialized, num_workers_initialized;
    bool paused;
    struct swarmio_dispatcher *dispatchers;
    struct swarmio_worker *workers;
    struct swarmio_nvme_ns *ns;
};
static void rftl_event_drain(struct read_ftl *f, bool on) { (void)f; (void)on; }
static int swarmio_pause_io(struct nvme_vdev *dev)
{
    if (pause_error)
        return pause_error;
    dev->paused = true;
    return 0;
}
static void swarmio_resume_io(struct nvme_vdev *dev) { dev->paused = false; }
static bool swarmio_dma_idle(struct nvme_vdev *dev)
{
    assert(dev->paused);
    return complete_at >= 0 && jiffies >= (unsigned long)complete_at;
}
static void dsa_dma_single_reset(struct dsa_dma_ctx_single *ctx) { ctx->reset = true; }
static void dsa_dma_batch_reset(struct dsa_dma_ctx_batch *ctx) { ctx->reset = true; }
"""
        exercise = r"""
int main(void)
{
    struct dsa_dma_ctx_single single = {0};
    struct dsa_dma_ctx_batch batch = {0};
    struct swarmio_dispatcher disp = { .dma_ctx = &single };
    struct swarmio_worker worker = { .dma_ctx = &batch, .local_queue = {1, 7} };
    struct swarmio_nvme_ns ns = {0};
    struct nvme_vdev dev = {
        .num_service_units_initialized = 1, .num_workers_initialized = 1,
        .dispatchers = &disp, .workers = &worker, .ns = &ns
    };
    pause_error = -ETIMEDOUT;
    assert(swarmio_quiesce_io(&dev, true) == -ETIMEDOUT);
    assert(!dev.paused && !single.reset && !batch.reset && worker.local_queue.head == 1);
    pause_error = 0;
    complete_at = -1;
    assert(swarmio_quiesce_io(&dev, true) == -ETIMEDOUT);
    assert(!dev.paused && !single.reset && !batch.reset && worker.local_queue.head == 1);
    complete_at = jiffies + 1;
    assert(swarmio_quiesce_io(&dev, true) == 0);
    assert(dev.paused && single.reset && batch.reset && worker.local_queue.head == 7);
}
"""
        self.run_c_check('\n'.join((
            stubs, source_function('src/dispatcher.c', 'swarmio_quiesce_io'), exercise,
        )))

    @unittest.skipUnless(shutil.which('cc'), 'C compiler unavailable')
    def test_cpu_quiesce_works_without_dma_declarations(self):
        stubs = r"""
#include <assert.h>
#include <stdbool.h>
#define dma_rmb() ((void)0)
struct swarmio_worker { struct { unsigned short head, tail; } local_queue; };
struct read_ftl;
struct swarmio_nvme_ns { struct read_ftl *ftl; };
struct nvme_vdev {
    unsigned int num_workers_initialized;
    struct swarmio_worker *workers;
    struct swarmio_nvme_ns *ns;
};
static int swarmio_pause_io(struct nvme_vdev *dev) { return 0; }
static void rftl_event_drain(struct read_ftl *f, bool on) { (void)f; (void)on; }
"""
        exercise = r"""
int main(void)
{
    struct swarmio_worker worker = { .local_queue = {1, 7} };
    struct swarmio_nvme_ns ns = {0};
    struct nvme_vdev dev = { .num_workers_initialized = 1, .workers = &worker,
                             .ns = &ns };
    assert(swarmio_quiesce_io(&dev, true) == 0);
    assert(worker.local_queue.head == 7);
}
"""
        self.run_c_check('\n'.join((
            stubs, source_function('src/dispatcher.c', 'swarmio_quiesce_io'), exercise,
        )))

    def test_unload_requires_successful_drain(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            module = tmp / 'swarmio'
            param = module / 'parameters/prepare_unload'
            param.parent.mkdir(parents=True)
            param.touch()
            script_dir = tmp / 'scripts'
            script_dir.mkdir()
            script = script_dir / 'load.sh'
            script.write_text((ROOT / 'scripts/load.sh').read_text()
                              .replace('/sys/module/swarmio', str(module)))
            for name, contents in {
                'getopt': "printf '%s\\n' '-u --'\n",
                'sudo': 'printf "%s\\n" "$*" >> "$TEST_LOG"\n'
                        'if [ "$1" = tee ]; then cat > /dev/null; exit "$DRAIN_STATUS"; fi\n',
            }.items():
                mock = tmp / name
                mock.write_text('#!/bin/sh\n' + contents)
                mock.chmod(0o755)
            log = tmp / 'calls'
            for drain_status in (1, 0):
                log.write_text('')
                env = dict(os.environ, PATH=f"{tmp}:{os.environ['PATH']}",
                           TEST_LOG=str(log), DRAIN_STATUS=str(drain_status))
                run = subprocess.run(['bash', str(script), '-u'], env=env,
                                     capture_output=True, text=True, timeout=5)
                self.assertEqual(run.returncode, drain_status, run.stderr)
                expected = [f'tee {param}']
                if drain_status == 0:
                    expected.append('modprobe -r swarmio')
                self.assertEqual(log.read_text().splitlines(), expected)


if __name__ == '__main__':
    unittest.main()
