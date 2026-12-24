# SPDX-License-Identifier: GPL-2.0-only
from pathlib import Path
import csv
import sys
import tempfile
import unittest
from unittest.mock import patch, MagicMock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'script/baseline'))
import branch_latency as b


class LatencyTests(unittest.TestCase):
    def test_export(self):
        for branch in b.CONFIG:
            with tempfile.TemporaryDirectory() as tmp:
                tree = b.stage(branch, Path(tmp))
                self.assertEqual((tree / 'src/ftl/read_ftl.c').exists(), branch == b.FTL)
                self.assertIn('sudo insmod "$module_path"', (tree / 'scripts/load.sh').read_text())
                self.assertTrue((tree / 'configs' / b.CONFIG[branch]).is_file())

    def simulate(self, fail=False):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            times = root / 'read_times'
            times.write_text('100 49900\n')
            for key, value in [('num_sched_insts','8'), ('io_unit_shift','9'), ('prepare_unload','0')]:
                (root / key).write_text(value)
            seen = []
            def run(cmd, log):
                seen.append(times.read_text())
                log.write_text('Actual QPs: 128 SQD: 512 CQD: 512\nCompare kernel: author\n'
                               'Elapsed Time: 6553.6 Number of Ops: 65536\nOps/sec: 10000000\nExtra READs: 0\n')
                return 1 if fail and len(seen) == 2 else 0
            runner = MagicMock()
            runner.build_id.return_value = 'mock'
            with patch.multiple(b, OUT=root, PROC=root, PARAMS=root, TIMES=times,
                                artifact=lambda branch: root, parameters=dict, output=lambda *a:'gpu',
                                check_controller=lambda *a: None, Runner=lambda *a:runner,
                                bar1_bytes=lambda gpu:(2**30,2**30), run_benchmark=run):
                args = MagicMock(binary=Path(__file__), threads=65536, qps=128, qd=512,
                                 ns=[5000], repeat=1, gpu=0, ops=65536)
                if fail:
                    with self.assertRaisesRegex(RuntimeError, '测试失败'):
                        b.sweep(args)
                else:
                    b.sweep(args)
                    rows = list(csv.DictReader(next(root.glob('run-*/summary.csv')).read_text().splitlines()))
                    self.assertEqual([r['median_main_miops'] for r in rows], ['10.0','10.0'])
                self.assertEqual(seen, ['100 49900\n', '100 4900\n'])
                self.assertEqual(times.read_text(), '100 49900\n')

    def test_success(self):
        self.simulate()

    def test_restore_after_error(self):
        self.simulate(True)
