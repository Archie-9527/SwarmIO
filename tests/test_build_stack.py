"""Offline checks of stack build flags and side-effect-free command planning."""
import configparser
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / 'script/baseline/build_bam_swarmio.sh'


class BuildStackTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which('make'), 'make unavailable')
    def test_module_outputs_install_and_clean(self):
        # Emulate Linux 6.8 Kbuild, which writes all outputs underneath M.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            for file in ('Makefile', 'Kbuild'):
                shutil.copy2(ROOT / file, root)
            for folder in ('src', 'nvmev', 'dsa'):
                shutil.copytree(ROOT / folder, root / folder,
                                ignore=shutil.ignore_patterns('*.o', '*.cmd', '*.d'))
            kernel = root / 'kernel'
            kernel.mkdir()
            (kernel / 'Makefile').write_text(
                'src := $(M)\ninclude $(M)/Kbuild\n'
                'modules:\n'
                '\t@test -f $(M)/src/ftl/profile.h\n'
                '\t@for obj in $(swarmio-objs); do test -f $(M)/$${obj%.o}.c || exit 1; '
                'touch $(M)/$$obj; done\n'
                '\t@touch $(M)/src/.main.o.cmd $(M)/src/ftl/.model.o.cmd $(M)/Module.symvers\n'
                '\t@cat $(M)/src/main.c > $(M)/swarmio.ko\n')
            (root / 'depmod').write_text('#!/bin/sh\nexit 0\n')
            (root / 'depmod').chmod(0o755)

            def make(*args):
                subprocess.run(['make', '-s', '-j4', f'KERNELDIR={kernel}',
                                f'MODDIR={root}/installed', *args], cwd=root, check=True,
                               env=dict(os.environ, PATH=str(root) + os.pathsep + os.environ['PATH']))

            make()
            build = root / 'build'
            for file in ('src/main.o', 'src/.main.o.cmd', 'src/ftl/model.o',
                         'nvmev/pci.o', 'dsa/batch.o', 'Module.symvers', 'swarmio.ko'):
                self.assertTrue((build / file).is_file(), file)
                self.assertFalse((root / file).exists(), file)
            (root / 'src/main.c').write_text('second build')
            make('install')
            installed = root / 'installed/swarmio.ko'
            self.assertEqual(installed.read_text(), 'second build')
            legacy = ['swarmio.ko', '.swarmio.ko.cmd', 'src/ftl/.model.o.cmd', 'src/main.o']
            for file in legacy:
                (root / file).touch()
            (root / 'bam').mkdir()
            (root / 'bam/libnvm.ko').touch()
            make('clean')
            self.assertFalse(build.exists())
            self.assertFalse(any((root / file).exists() for file in legacy))
            self.assertTrue((root / 'bam/libnvm.ko').is_file())
            self.assertEqual(installed.read_text(), 'second build')
            make('SWARMIO_STAGED=1')
            self.assertEqual((root / 'swarmio.ko').read_text(), 'second build')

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
