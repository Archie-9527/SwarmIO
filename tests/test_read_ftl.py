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

    def test_mixed_commands(self):
        src = (ROOT / 'src/ftl/read_ftl.c').read_text()
        adapter = src[src.index('static u16 read_status'):src.index('static bool read_single')]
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
                              64000000000ULL,true,true,true};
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
