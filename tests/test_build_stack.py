"""Offline checks of stack build flags and side-effect-free command planning."""
import configparser
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / 'script/baseline/build_bam_swarmio.sh'


class BuildStackTests(unittest.TestCase):
    def test_plan_matches_both_baseline_build_sections(self):
        result = subprocess.run(['bash', str(SCRIPT), '--dry-run', '--install'],
                                cwd=ROOT, text=True, capture_output=True, check=True)
        commands = [shlex.split(line[2:]) for line in result.stdout.splitlines() if line.startswith('+ ')]
        build = next(c for c in commands if c[0] == 'make' and 'install' not in c)
        options = dict(part.split('=', 1) for part in build if '=' in part)
        for name in ('baseline-single-dsa.conf', 'baseline-dual-cpu-dsa.conf'):
            config = configparser.ConfigParser()
            config.read(ROOT / 'configs' / name)
            for key, value in config['build'].items():
                if key == 'clean':
                    continue  # Incremental Kbuild does not remove installed modules.
                self.assertEqual(options[key], {'1': 'y', '0': 'n'}.get(value, value), key)
        self.assertTrue(any(c[:2] == ['make', 'install'] for c in commands))
        self.assertFalse(any(c[0] in ('sudo', 'insmod', 'modprobe', 'rmmod') for c in commands))
        self.assertIn('Dry-run only', result.stdout)

    def test_explicit_cuda_and_driver_paths_are_preserved_as_arguments(self):
        env = dict(os.environ, CUDA_ROOT='/opt/cuda 13.2', CUDA_ARCH='120',
                   IDXD_INCLUDE='/src/idxd private', NVIDIA='/src/nvidia private',
                   NVIDIA_SYMVERS='/dkms/kernel/Module.symvers', JOBS='3')
        result = subprocess.run(['bash', str(SCRIPT), '--dry-run'], cwd=ROOT,
                                env=env, text=True, capture_output=True, check=True)
        commands = [shlex.split(line[2:]) for line in result.stdout.splitlines() if line.startswith('+ ')]
        cmake = next(c for c in commands if c[:2] == ['cmake', '-S'])
        for option in ('-DCMAKE_CUDA_COMPILER=/opt/cuda 13.2/bin/nvcc',
                       '-DCUDA_NVCC_EXECUTABLE=/opt/cuda 13.2/bin/nvcc',
                       '-Ddriver_include=/src/nvidia private',
                       '-DNVIDIA_SYMVERS=/dkms/kernel/Module.symvers',
                       '-DCMAKE_CUDA_ARCHITECTURES=120', '-Dno_module=OFF', '-Dno_cuda=OFF'):
            self.assertIn(option, cmake)
        self.assertFalse(any(c[:2] == ['make', 'install'] for c in commands))

    def test_wrong_directory_and_unknown_options_stop_before_building(self):
        with tempfile.TemporaryDirectory() as tmp:
            result = subprocess.run(['bash', str(SCRIPT), '--dry-run'], cwd=tmp,
                                    text=True, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('SwarmIO project directory', result.stderr)
        result = subprocess.run(['bash', str(SCRIPT), '--load'], cwd=ROOT,
                                text=True, capture_output=True)
        self.assertEqual(result.returncode, 2)
        self.assertNotIn('\n+ ', result.stdout)


if __name__ == '__main__':
    unittest.main()
