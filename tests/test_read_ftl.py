"""Run the actual scheduler, command adapter, and CQ writers without a device."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def run_c(source):
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test'
        subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-Werror', '-Wno-unused-variable',
                        '-Isrc/ftl', '-Itests', '-pthread', 'src/ftl/model.c',
                        '-x', 'c', '-', '-o', exe], input=source, cwd=ROOT,
                       text=True, check=True)
        subprocess.run([exe], check=True, timeout=10)


@unittest.skipUnless(shutil.which('cc'), 'C compiler unavailable')
class ReadFtlTests(unittest.TestCase):
    def test_model(self):
        run_c((ROOT / 'tests/read_ftl_test.c').read_text())

    def test_snapshot_format(self):
        source = (ROOT / 'src/ftl/read_ftl.c').read_text()
        run_c(r'''
#include "profile.h"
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
''' + source[source.index("static void show_profile"):] + r'''
int main(void) {
    struct rftl_geometry g = {1,1,1,1,8,4096,16384,4000,500,2048000000ULL,
                              64000000000ULL,true,true,true,RFTL_RANDOM,42,4096};
    struct read_ftl f;
    struct seq_file out = {0};
    u64 t;
    u32 left = 0;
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
            ftl = args('-i', 'configs/read-ftl.conf')
            self.assertIn('model_type=read_ftl', ftl)
            self.assertIn('mapping_mode=auto', ftl)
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
                    f"model_latency_ns={6508*n} max_model_latency_ns=6508\n")

        counters = scope["counters"]
        s, mode = counters(snapshot(1, 4096), snapshot(3, 12288), 2, 512, 0)
        self.assertEqual((mode, s["channel_read_amp"], s["array_read_amp"],
                          s["mean_model_ns"]), ("delta", 8, 32, 6508))
        with self.assertRaises(ValueError):
            counters(snapshot(0, 0), snapshot(2, 12288), 2, 512, 0)
        with self.assertRaises(ValueError):
            counters(snapshot(0, 0), snapshot(2, 1536), 2, 512, 0)
        s, mode = counters(snapshot(0, 0, True), snapshot(2, 1024, True), 2, 512, 0)
        self.assertEqual((mode, s["channel_read_amp"]), ("post", 1))
