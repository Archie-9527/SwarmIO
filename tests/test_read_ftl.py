"""Run the actual scheduler, command adapter, and CQ writers without a device."""
from pathlib import Path
import configparser
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def run_c(source):
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test'
        subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-Werror', '-Wno-unused-variable',
                        '-Isrc/ftl', '-Itests', '-pthread', 'src/ftl/model.c',
                        'src/ftl/event.c', 'src/ftl/cache.c',
                        '-x', 'c', '-', '-o', exe], input=source, cwd=ROOT,
                       text=True, check=True)
        subprocess.run([exe], check=True, timeout=30)


@unittest.skipUnless(shutil.which('cc'), 'C compiler unavailable')
class ReadFtlTests(unittest.TestCase):
    def test_model(self):
        run_c((ROOT / 'tests/read_ftl_test.c').read_text())

    def test_event_engine_and_caches(self):
        run_c((ROOT / 'tests/event_ftl_test.c').read_text())

    def test_event_opt2(self):
        run_c((ROOT / 'tests/event_opt2_test.c').read_text())

    def test_snapshot_format(self):
        source = (ROOT / 'src/ftl/read_ftl.c').read_text()
        run_c(r'''
#include "profile.h"
#include "event.h"
#include <assert.h>
#include <stdio.h>
#include <stdarg.h>
#define kmalloc(size, flags) malloc(size)
#define kfree free
#define seq_puts(out, text) seq_printf(out, "%s", text)
struct seq_file { char buf[8192]; };
static const char *mapping_policy = "random", *preload = "existing";
static void seq_printf(struct seq_file *out, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void seq_printf(struct seq_file *out, const char *fmt, ...) {
    size_t used = strlen(out->buf);
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out->buf + used, sizeof(out->buf) - used, fmt, ap);
    va_end(ap);
    assert(n > 0 && used + n < sizeof(out->buf));
}
#define module_param_named(...)
#define module_param_string(...)
''' + source[source.index("static struct rftl_options"):source.index("int read_ftl_configure")] + source[source.index("static void show_profile"):] + r'''
int main(void) {
    struct rftl_geometry g = {1,1,1,1,8,4096,16384,4000,500,2048000000ULL,
                              64000000000ULL,true,true,true,RFTL_RANDOM,42,4096};
    struct read_ftl f;
    struct seq_file out = {0};
    u64 t;
    u32 left = 0;
    assert(!parse_event_options());
    assert(!rftl_init(&f, &g, 131072, 0, true, 1));
    rftl_add(&f, 0, 0, 512, 0, &t);
    rftl_finish(&f, 0, 0);
    read_ftl_show(&out, &f);
    assert(strstr(out.buf, "mapping_mode=table mapping_seed=42 nand_output_granularity_bytes=4096"));
    assert(strstr(out.buf, "stats_sample_rate=0"));
    assert(strstr(out.buf, "host_reads=1 host_bytes=512"));
    assert(strstr(out.buf, "channel_bytes=4096"));
    assert(strstr(out.buf, "array_bytes=16384 requested_bytes=512"));
    assert(strstr(out.buf, "model_latency_ns=6508"));
    f.profile = calloc(1, sizeof(*f.profile));
    spin_lock_init(&f.profile->lock);
    f.profile->interval = 1;
    rftl_completion(&f, &left, 0, t, 100, 200, t+5);
    out.buf[0] = 0;
    read_ftl_show(&out, &f);
    assert(strstr(out.buf, "metric=lateness samples=1 sum_ns=5 max_ns=5 p50_ns=5"));
    assert(strstr(out.buf, "ftl_timing_engine=legacy"));
    rftl_destroy(&f);
    strcpy(channel_schedule_policy, "invalid");
    assert(parse_event_options() == -EINVAL);
    strcpy(channel_schedule_policy, "ready_first");
    strcpy(ftl_timing_engine, "event_driven");
    strcpy(dram_cache_fill_policy, "physical_page");
    options.enable_dram_cache = options.enable_l2p_cache = true;
    options.dram_cache_capacity_mb = 1;
    assert(!parse_event_options());
    assert(!rftl_init(&f, &g, 131072, 0, true, 1));
    assert(!rftl_event_init(&f, &options, 0, 0));
    assert(rftl_submit(&f, 0, 0, 512, 0, &t));
    rftl_advance(&f, 30000);
    out.buf[0] = 0;
    read_ftl_show(&out, &f);
    assert(strstr(out.buf, "ftl_timing_engine=event_driven"));
    assert(strstr(out.buf, "channel_schedule_policy=ready_first"));
    assert(strstr(out.buf, "submitted=1 completed=1"));
    assert(strstr(out.buf, "event_parallel_channels=1 event_pool_backpressure=1 event_measure_runtime=0"));
    assert(strstr(out.buf, "event_engine=global event_channel_assignment=static event_workers=0"));
    assert(strstr(out.buf, "enable_single_page_fastpath=0 enable_event_batch=0 event_batch_size=128"));
    assert(strstr(out.buf, "enable_pcie_batch=0 event_pcie_batch_size=32 event_profile=0"));
    assert(strstr(out.buf, "completion_mode=shared_sort bulk_reclaim=0 lookup_ordered_append=0"));
    assert(strstr(out.buf, "generation_fast_poll=0 pcie_cross_ready_batch=0"));
    assert(strstr(out.buf, "enable_owner_lookup_flush=0 lookup_owner_flushes=0"));
    assert(strstr(out.buf, "enable_direct_channel_dispatch=0 direct_dispatchers=0"));
    assert(strstr(out.buf, "enable_dedicated_nand_workers=0 nand_workers=0"));
    assert(strstr(out.buf, "event_workers=0 event_workers_requested=0"));
    assert(strstr(out.buf, "completion_lock_calls="));
    assert(strstr(out.buf, "heap_overflow=0"));
    assert(strstr(out.buf, "timestamps="));
    assert(strstr(out.buf, "issue_checks=1 ready_checks=1"));
    assert(strstr(out.buf, "advance_calls=1 advance_ns=0 detach_ns=0"));
    assert(strstr(out.buf, "data_hits=0 data_misses=1"));
    assert(strstr(out.buf, "fill_bytes=16384 map_hits=0 map_misses=1"));
    rftl_destroy(&f);
}
''')

    def test_mixed_commands(self):
        src = (ROOT / 'src/ftl/read_ftl.c').read_text()
        adapter = src[src.index('static u16 read_status'):src.index('static void schedule_profiled')]
        run_c(r'''
#include "model.h"
#include <assert.h>
#define LBA_SIZE 512
#define NVME_CMD_FUSE_FIRST 1
#define NVME_CMD_FUSE_SECOND 2
#define NVME_CMD_SGL_ALL 192
#define U32_MAX UINT32_MAX
#define le16_to_cpu(n) (n)
#define le32_to_cpu(n) (n)
#define le64_to_cpu(n) (n)
enum {nvme_cmd_flush, nvme_cmd_write, nvme_cmd_read, nvme_cmd_write_uncor,
      nvme_cmd_write_zeroes, nvme_cmd_dsm};
enum {NVME_SC_SUCCESS, NVME_SC_INVALID_NS, NVME_SC_NS_WRITE_PROTECTED,
      NVME_SC_LBA_RANGE, NVME_SC_UNWRITTEN_BLOCK, NVME_SC_INVALID_FIELD,
      NVME_SC_INVALID_OPCODE, NVME_SC_DNR=0x4000};
struct nvme_command {
    struct {u32 opcode, nsid, flags;} common;
    struct {u64 slba; u16 length;} rw;
};
''' + adapter + r'''
int main(void) {
    struct read_ftl f = {0};
    struct rftl_geometry g = {1,1,1,1,8,4096,16384,4000,500,2048000000ULL,
                              64000000000ULL,true,true,true,RFTL_CHANNEL_FIRST,42,512};
    struct nvme_command cmds[] = {
        {{nvme_cmd_read, 1}, {0, 0}},
        {{nvme_cmd_flush, U32_MAX}},
        {{nvme_cmd_read, 1}, {0, 0}},
        {{nvme_cmd_read, 2}, {0, 0}},
        {{nvme_cmd_write, 1}},
        {{nvme_cmd_read, 1}, {UINT64_MAX, 0}},
        {{nvme_cmd_read, 1}, {7, 1}},
        {{nvme_cmd_read, 1}, {0, 256}},
        {{255, 1}},
    };
    u64 t[9];
    u16 status[9];
    assert(!rftl_init(&f, &g, 131072, 4096, false, 1));
    schedule_reads(&f, 0, cmds, 9, 100, t, status);
    assert(!status[0] && !status[1] && !status[2]);
    assert(t[0] == 4858 && t[1] == 100 && t[2] == 5108);
    for (int i=3; i<9; i++) {
        assert(status[i] == (NVME_SC_DNR | (i-2)));
        assert(t[i] == 100);
    }
    assert(f.host_reads == 2 && f.host_bytes == 1024);
    assert(f.channels->stats.groups == 2 && f.channels->stats.inflight == 1);
    cmds[0].common.flags = NVME_CMD_SGL_ALL;
    assert(read_status(&f, cmds) == (NVME_SC_DNR | NVME_SC_INVALID_FIELD));
    rftl_destroy(&f);
}
''')

    def test_dma_callback_waits_for_event_target(self):
        source = (ROOT / "src/worker.c").read_text()
        functions = [re.search(r"^static inline (?:void|bool) " + name + r"\(.*?^\}",
                               source, re.M | re.S).group()
                     for name in ("__swarmio_complete", "__swarmio_mark_copied",
                                  "__swarmio_target_ready", "__swarmio_dma_cb")]
        run_c(r'''
#include "event.h"
#include <assert.h>
#define smp_load_acquire(p) __atomic_load_n(p, __ATOMIC_ACQUIRE)
struct swarmio_io_work { u64 nsecs_target; bool is_copied, is_internal, is_completed; };
struct ns { struct read_ftl *ftl; };
static struct { struct ns ns[1]; } dev, *vdev = &dev;
static u64 now;
static int completions;
static u64 ktime_get_ns(void) { return now; }
static bool __fill_cq_result(struct swarmio_io_work *w) { completions++; return true; }
''' + "\n".join(functions) + r'''
int main(void) {
    struct read_ftl f;
    struct rftl_options o = RFTL_OPTIONS_DEFAULT;
    struct rftl_geometry g = {1,1,1,1,8,4096,16384,4000,500,2048000000ULL,
                              64000000000ULL,true,true,true,RFTL_CHANNEL_FIRST,42,512};
    struct swarmio_io_work w = {0};
    dev.ns[0].ftl = &f;
    o.event_driven = true;
    assert(!rftl_init(&f, &g, 131072, 0, false, 1));
    assert(!rftl_event_init(&f, &o, 0, 0));
    assert(rftl_submit(&f, 0, 0, 512, 0, &w.nsecs_target));
    now = 100;
    __swarmio_dma_cb(&w);
    assert(w.is_copied && !w.is_completed && !completions);
    now = 4750;
    rftl_advance(&f, now);
    assert(__swarmio_target_ready(&w) && w.nsecs_target == 4758);
    __swarmio_complete(&w);
    assert(!completions);
    now = 4758;
    __swarmio_complete(&w);
    assert(w.is_completed && completions == 1);
    w = (struct swarmio_io_work){0};
    assert(rftl_submit(&f, 0, 0, 512, now, &w.nsecs_target));
    now = 10000;
    rftl_advance(&f, now);
    assert(!w.is_copied && !w.is_completed);
    __swarmio_dma_cb(&w);
    assert(w.is_completed && completions == 2);
    rftl_destroy(&f);
}
''')

    def test_cq_retry_and_phase_wrap(self):
        for path, kind in [('worker', 'swarmio_io_work'), ('committer', 'swarmio_commit_desc')]:
            with self.subTest(path=path):
                source = (ROOT / f'src/{path}.c').read_text()
                writer = re.search(r'^static (?:inline )?bool __fill_cq_result\(.*?^\}',
                                   source, re.S | re.M).group()
                run_c(r'''
#include "model.h"
#include <assert.h>
#define SWARMIO_INFO(...)
#define SWARMIO_DEBUG_RL(...)
#define READ_ONCE(x) 0
#define test_bit(...) 0
#define test_and_set_bit(...) 0
#define unlikely(x) (x)
#define cpu_to_le16(x) (x)
#define swarmio_io_fault(...) abort()
#define __cq_entry_at(cq, n) (&out[n])
struct nvme_completion {u64 result; u16 sq_head, sq_id, command_id, status;} out[2];
struct work {int cqid; struct nvme_completion cqe;};
struct nvme_submission_queue {u16 sq_head;} sq;
struct nvme_completion_queue {int cq_tail, cq_head, phase, queue_size, interrupt_ready;} cq;
static struct {
    int dbs[4], old_dbs[4];
    struct nvme_submission_queue *sqes[2];
    struct nvme_completion_queue *cqes[2];
} dev, *vdev = &dev;
''' + writer.replace(kind, 'work') + r'''
int main(void) {
    struct work w = {.cqid=1, .cqe={0, 0, 1, 37, 0x8040}};
    dev.sqes[1]=&sq; dev.cqes[1]=&cq;
    cq.queue_size=2; cq.phase=1; cq.cq_head=1;
    assert(!__fill_cq_result(&w) && !out[0].status);
    cq.cq_head=0;
    assert(__fill_cq_result(&w) && out[0].status==0x8041 && out[0].command_id==37);
    dev.dbs[3]=1;
    w.cqe.status=0;
    assert(__fill_cq_result(&w) && out[1].status==1 && !cq.phase);
    dev.dbs[3]=0;
    w.cqe.status=0x8040;
    assert(__fill_cq_result(&w) && out[0].status==0x8040);
}
''')


class LoadTests(unittest.TestCase):
    def test_opt4_topology_validation(self):
        spec = importlib.util.spec_from_file_location(
            's6_opt4_options', ROOT / 's6-opt4/s6-149/s6_options.py')
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        config = configparser.ConfigParser(interpolation=None)
        config.read(ROOT / 'configs/read-ftl-opt4-4d4w8n1c.conf')
        values = dict(config['load'])
        self.assertEqual(values['cpus'], '0-19,40-59')
        self.assertEqual(values['dispatcher_cpus'], '1-4')
        self.assertEqual(values['dma_worker_cpus'], '5-8')
        self.assertEqual(values['nand_worker_cpus'], '9-16')
        self.assertEqual(values['coordinator_cpu'], '17')
        module.validate(values, 128)
        for key, value in (('direct_retry_filter', '2'), ('direct_batch_size', '33'), ('coordinator_batch_limit', '0'),
                           ('event_active_poll', '2'), ('coordinator_max_wait_ns', '4294967296')):
            with self.assertRaises(ValueError):
                module.validate(dict(values, **{key: value}), 128)
        values.update(num_service_units='8', num_workers_per_service_unit='1',
                      dsa_num_devs='2', dsa_num_grps_per_dev='4',
                      dsa_wq_sizes='2,15', dsa_num_wqs_per_grp='2',
                      num_dma_descs_per_worker='15',
                      dispatcher_cpus='32-39', dma_worker_cpus='40-47',
                      nand_worker_cpus='48-55', coordinator_cpu='56',
                      cpus='32-47')
        module.validate(values, 128)
        values['nand_worker_cpus'] = '40-47'
        with self.assertRaises(ValueError):
            module.validate(values, 128)

    def test_ablation_configs(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp) / "s6.conf"
            out = Path(tmp) / "variants"
            base.write_text((ROOT / "configs/read-ftl.conf").read_text()
                            .replace("dsa_wq_sizes=2,32", "dsa_wq_sizes=2,30")
                            .replace("enable_dram_cache=0", "enable_dram_cache=1"))
            cmd = [sys.executable, "-B", ROOT / "scripts/read_ftl_ablation.py",
                   "--base", base, "--out", out]
            subprocess.run(cmd, check=True, capture_output=True)
            groups = {}
            for path in out.glob("*.conf"):
                config = configparser.ConfigParser()
                config.read(path)
                self.assertEqual(config["build"]["coalesce_sqe"], "1")
                load = dict(config["load"])
                self.assertEqual(load["mapping_mode"], "table")
                self.assertEqual(load["preload"], "existing")
                self.assertEqual(load["dsa_wq_sizes"], "2,30")
                groups[path.stem] = load
            self.assertEqual(len(groups), 42)
            for a, b, key in [
                ("legacy", "event", "ftl_timing_engine"),
                ("event", "ready", "channel_schedule_policy"),
                ("ready", "backfill", "enable_channel_backfill"),
                ("slots", "pipeline", "enable_nand_pipeline"),
                ("event", "data", "enable_dram_cache"),
                ("local4_opt3_all", "local4_opt4_owner_flush",
                 "enable_owner_lookup_flush"),
                ("local4_opt4_owner_flush", "local4_opt4_direct",
                 "enable_direct_channel_dispatch"),
                ("local4_opt4_direct", "local4_opt4_c",
                 "enable_dedicated_coordinator"),
                ("local4_opt4_direct", "local4_opt4_n4",
                 ("enable_dedicated_nand_workers", "nand_workers")),
                ("local4_opt4_n4", "local4_opt4_n4_c",
                 "enable_dedicated_coordinator"),
                ("local4_opt4_n8_incoming", "local4_opt4_n8_c",
                 "enable_direct_channel_dispatch"),
                ("data", "both", "enable_l2p_cache"),
                ("mapping", "both", "enable_dram_cache"),
                ("both", "fill_merge", "enable_dram_fill_merge"),
                ("both", "dram_timing", "enable_dram_timing"),
                ("dram_timing", "dram_contention", "enable_dram_contention"),
            ]:
                expected = {key} if isinstance(key, str) else set(key)
                self.assertEqual({k for k in groups[a] if groups[a][k] != groups[b][k]}, expected)
            self.assertEqual(groups["combined"]["enable_channel_backfill"], "1")
            self.assertEqual(groups["combined"]["enable_dram_fill_merge"], "1")
            for a, b, key in [
                ("event", "fastpath", "enable_single_page_fastpath"),
                ("event", "event_batch", "enable_event_batch"),
                ("event", "pcie_batch", "enable_pcie_batch"),
                ("local4", "local4_fastpath", "enable_single_page_fastpath"),
                ("local4", "local4_batch", "enable_event_batch"),
                ("local4", "local4_pcie_batch", "enable_pcie_batch"),
            ]:
                self.assertEqual({k for k in groups[a] if groups[a][k] != groups[b][k]}, {key})
            self.assertEqual(groups["local4"]["event_engine"], "channel_local")
            self.assertEqual(groups["local4"]["event_workers"], "4")
            self.assertEqual(groups["local4_all"]["enable_channel_backfill"], "1")
            for a, b, key in [
                ("local4_all", "local4_opt3_private_sort", "completion_mode"),
                ("local4_all", "local4_opt3_private_merge", "completion_mode"),
                ("local4_all", "local4_opt3_bulk_reclaim", "bulk_reclaim"),
                ("local4_all", "local4_opt3_lookup_ordered", "lookup_ordered_append"),
                ("local4_all", "local4_opt3_local_accounting", "local_accounting"),
                ("local4_all", "local4_opt3_fast_poll", "generation_fast_poll"),
                ("local4_all", "local4_opt3_pcie_cross", "pcie_cross_ready_batch"),
            ]:
                self.assertEqual({k for k in groups[a] if groups[a][k] != groups[b][k]}, {key})
            self.assertNotEqual(subprocess.run(cmd, capture_output=True).returncode, 0)

    def test_config_and_override(self):
        with tempfile.TemporaryDirectory() as tmp:
            # BSD getopt does not support the GNU options used by load.sh.
            for name, body in {
                'getopt': 'while [ "$1" != "--" ]; do shift; done; shift; echo "$@" --',
                'sudo': 'echo "$@"',
                'modinfo': 'exit 0',
                'bc': 'echo 9',
            }.items():
                tool = Path(tmp, name)
                tool.write_text('#!/bin/bash\n' + body + '\n')
                tool.chmod(0o755)

            scripts = Path(tmp) / 'scripts'
            scripts.mkdir()
            loader = scripts / 'load.sh'
            loader.write_text((ROOT / 'scripts/load.sh').read_text().replace(
                '/sys/module/swarmio', str(Path(tmp) / 'module')))

            def args(*options):
                proc = subprocess.run(['bash', loader, *options], cwd=ROOT,
                                      env=dict(os.environ, PATH=f"{tmp}:{os.environ['PATH']}"),
                                      capture_output=True, text=True, timeout=10)
                self.assertEqual(proc.returncode, 0, proc.stderr)
                return proc.stdout.splitlines()[-1].split()

            (Path(tmp) / 'configs').symlink_to(ROOT / 'configs')
            opt4 = args('-i', 'configs/read-ftl-opt4-4d4w8n1c.conf')
            for arg in ('direct_retry_filter=1', 'direct_batch_size=32', 'coordinator_batch_limit=768',
                        'coordinator_max_wait_ns=100000', 'event_active_poll=1'):
                self.assertIn(arg, opt4)
            ftl = args('-i', 'configs/read-ftl.conf')
            self.assertIn('model_type=read_ftl', ftl)
            self.assertIn('mapping_mode=auto', ftl)
            self.assertIn('ftl_timing_engine=legacy', ftl)
            self.assertIn('enable_dram_cache=0', ftl)
            self.assertIn('enable_l2p_cache=0', ftl)
            trial = Path(tmp) / 'event.conf'
            config = (ROOT / 'configs/read-ftl.conf').read_text()
            trial.write_text(config.replace('ftl_timing_engine=legacy', 'ftl_timing_engine=event_driven')
                             .replace('enable_dram_cache=0', 'enable_dram_cache=1'))
            loaded = args('-i', trial)
            self.assertIn('ftl_timing_engine=event_driven', loaded)
            self.assertIn('enable_dram_cache=1', loaded)
            for line in trial.read_text().split('[load]')[1].split('memmap_start=')[0].splitlines():
                if '=' in line and not line.startswith('#'):
                    self.assertIn(line, loaded)
            self.assertIn('stats_sample_rate=0', ftl)
            self.assertIn('mapping_seed=42', ftl)
            self.assertIn('nand_output_granularity_bytes=512', ftl)
            self.assertIn('pcie_bytes_per_sec=64000000000', ftl)
            self.assertIn('enable_inflight_merge=1', ftl)
            self.assertFalse(any(k.startswith('read_sched_delay=') for k in ftl))
            simple = args('-i', 'configs/baseline-single-dsa.conf')
            self.assertIn('model_type=simple', simple)
            self.assertIn('read_sched_delay=200', simple)
            self.assertIn('read_min_delay=49800', simple)
            override = args('--model-type', 'simple', '-i', 'configs/read-ftl.conf')
            self.assertIn('model_type=simple', override)
            self.assertNotIn('num_channels=8', override)

    def test_bam_range_preflight(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            scripts = tmp / 'scripts'
            scripts.mkdir()
            proc = tmp / 'ftl'
            proc.write_text('model_type=read_ftl valid_bytes=65536 max_io_bytes=131072\n')
            bench = scripts / 'run_bam-block-bench.sh'
            bench.write_text((ROOT / 'scripts/run_bam-block-bench.sh').read_text().replace(
                '/proc/swarmio/read_ftl', str(proc)))
            for name, body in {
                'getopt': 'while [ "$1" != "--" ]; do shift; done; shift; echo "$@" --',
                'numfmt': 'echo "$2"',
                'sudo': 'echo called',
            }.items():
                tool = tmp / name
                tool.write_text('#!/bin/bash\n' + body + '\n')
                tool.chmod(0o755)
            for size, length, allowed in [(65536, 512, True), (65536, 4096, False),
                                          (61440, 4096, True), (65536, 262144, False)]:
                run = subprocess.run(['bash', bench, '-l', str(length)], cwd=ROOT,
                                     env=dict(os.environ, PATH=f"{tmp}:{os.environ['PATH']}",
                                              BAM_DATA_SIZE=str(size), BAM_CACHE_SIZE='524288',
                                              BAM_RANDOM='true'),
                                     capture_output=True, text=True, timeout=5)
                self.assertEqual(run.returncode == 0, allowed, run.stderr)
                self.assertEqual('called' in run.stdout, allowed)


class StageOneCounters(unittest.TestCase):
    def test_s6_snapshot_units_and_delta(self):
        # Only exercise the pure snapshot reader, independent of CUDA/BaM.
        source = (ROOT / "s6_bam_readftl.py").read_text()
        scope = {}
        for start, end in (("def require(", "def output("), ("def fields(", "def runtime("),
                           ("def counters(", "def run_one(")):
            exec(source[source.index(start):source.index(end)], scope)

        def snapshot(n, output, legacy=False):
            row = (f"host_reads={n} host_bytes={512*n} fragments={n} groups={n} "
                   f"array_reads={n} hits=0 inflight=0 channel_bytes={output}\n")
            if legacy:
                return row
            return ("nand_output_granularity_bytes=4096\n" + row +
                    f"array_bytes={16384*n} requested_bytes={512*n} "
                    f"model_latency_ns={6508*n} max_model_latency_ns=6508\n"
                    f"pending=0 max_advance_ns={n*14}\n"
                    f"issue_checks={n*2} advance_ns={n*10}\n")

        counters = scope["counters"]
        s, mode = counters(snapshot(1, 4096), snapshot(3, 12288), 2, 512, 0)
        self.assertEqual((s['issue_checks'], s['advance_ns']), (4, 20))
        self.assertNotIn('max_advance_ns', s)
        self.assertEqual((mode, s["channel_read_amp"], s["array_read_amp"],
                          s["mean_model_ns"]), ("delta", 8, 32, 6508))
        with self.assertRaises(ValueError):
            counters(snapshot(0, 0), snapshot(2, 12288), 2, 512, 0)
        with self.assertRaises(ValueError):
            counters(snapshot(0, 0), snapshot(2, 1536), 2, 512, 0)
        s, mode = counters(snapshot(0, 0, True), snapshot(2, 1024, True), 2, 512, 0)
        self.assertEqual((mode, s["channel_read_amp"]), ("post", 1))

        def event_snapshot(n, hits):
            return ("ftl_timing_engine=event_driven enable_dram_cache=1 flash_page_bytes=16384\n"
                    "nand_output_granularity_bytes=512\n"
                    f"host_reads={n} host_bytes={n*512} fragments=1 groups=1 array_reads=1 "
                    "hits=0 inflight=0 channel_bytes=16384\n"
                    "array_bytes=16384 requested_bytes=512 model_latency_ns=20000\n"
                    f"submitted={n} completed={n} retries=0\n"
                    f"data_hits={hits} data_misses=1 fill_bytes=16384\n"
                    f"timestamps={2*n} profile_admit_ns={3*n} profile_admit_calls={n}\n"
                    f"peak_pending_at_boundary={5*n} peak_active_at_boundary={n}\n"
                    f"completion_lock_calls={7*n} completion_records_private={n}\n")

        def direct(n):
            return event_snapshot(n, n - 1) + (
                f"enable_direct_channel_dispatch=1 direct_entries={n} direct_owner_entries={n} "
                f"window_open_ns={n} window_owners_ns={13*n} window_merge_publish_ns={20*n} window_close_ns={n}\n"
                f"direct_batch_attempts={2*n} direct_empty_batches={n} direct_retry_skips={7*n} "
                f"direct_batch_prepared={3*n} direct_batch_accepted={n} "
                f"direct_requests={n} direct_commits={n} direct_pending_fragments=0 direct_peak_queue={n}\n"
                f"coordinator_timeout_opens={n} coordinator_hold_ns={n * 40}\n")

        stats, mode = counters(direct(1), direct(3), 2, 512, 0)
        self.assertEqual((stats['window_owners_ns'], stats['window_merge_publish_ns']), (26, 40))
        self.assertEqual((stats['direct_retry_skips'], stats['direct_batch_attempts'],
                          stats['direct_empty_batches'], stats['direct_batch_prepared'],
                          stats['direct_batch_accepted']), (14, 4, 2, 6, 2))
        self.assertEqual((mode, stats['direct_entries'], stats['direct_peak_queue'],
                          stats['coordinator_hold_ns']), ('delta', 2, 3, 80))
        with self.assertRaises(ValueError):
            counters(direct(1), direct(3).replace('direct_owner_entries=3', 'direct_owner_entries=2'),
                     2, 512, 0)
        s, mode = counters(event_snapshot(1, 0), event_snapshot(3, 2), 2, 512, 0)
        self.assertEqual((mode, s["channel_read_amp"], s["data_hits"]), ("delta", 0, 2))
        self.assertEqual((s["timestamps"], s["profile_admit_ns"],
                          s["profile_admit_calls"], s["completion_lock_calls"],
                          s["completion_records_private"]), (4, 6, 2, 14, 2))
        self.assertEqual((s["peak_pending_at_boundary"],
                          s["peak_active_at_boundary"]), (15, 3))
        s, mode = counters(event_snapshot(1, 0), event_snapshot(2, 1), 2, 512, 0)
        self.assertEqual((mode, s["array_read_amp"], s["data_hits"]), ("post", 16, 1))
