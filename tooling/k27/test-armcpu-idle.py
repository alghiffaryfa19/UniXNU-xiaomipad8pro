#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the native ArmCpu patch plan with the pinned source and kernel recipes.

Set ARMCPU_SOURCE to a local ArmCpu Git mirror and K27_RECIPE_DIR to native
kernel compiler recipes. ARMCPU_PORT_REPO selects a different Piano revision.
"""
import importlib
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

REPO = Path(os.environ.get('ARMCPU_PORT_REPO', Path(__file__).resolve().parents[2])).resolve()
sys.path.insert(0, str(REPO / 'tooling/kernel'))
driver = importlib.import_module('build-kernel')


class ArmCpuHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch = TemporaryDirectory(prefix='armcpu-host-')
        cls.addClassCleanup(scratch.cleanup)
        cls.root = Path(scratch.name)
        pins = driver.inputs.source_pins()
        mirror = cls.root / 'mirror'
        mirror.mkdir()
        (mirror / 'ArmCpu').symlink_to(Path(os.environ['ARMCPU_SOURCE']).resolve())
        cls.checkout = cls.root / 'ArmCpu'
        driver.materialize_pin(cls.checkout, 'ArmCpu', pins, mirror)
        for entry in driver.source.patch_plan(None, 'k273', 'native-options', 66):
            if entry['path'].startswith('armcpu/'):
                patch = driver.source.verified_patch(entry, None, None)
                subprocess.run([*driver.source.GIT, '-C', cls.checkout, 'apply', '--index', '-'],
                               input=patch, env=driver.source.GIT_ENV, check=True)
        cls.text = (cls.checkout / 'ArmCpu.cpp').read_text()

    def test_darwin_instruction_order(self):
        obj = self.root / 'asm-objects'
        subprocess.run([sys.executable, REPO / 'tooling/k27/build-native-kext.py',
                        'ArmCpu', self.checkout / 'ArmCpu.cpp', '--out', obj], check=True)
        assembly = subprocess.check_output(['xcrun', 'otool', '-tv', obj / 'ArmCpu.o'], text=True).lower()
        instructions = '\n'.join(re.sub(r'^\s*[0-9a-f]+\s+', '', line).replace('\t', ' ')
                                 for line in assembly.splitlines())
        self.assertRegex(instructions, r'isb\nmrs x[0-9]+, cntvct_el0')
        self.assertRegex(instructions, r'msr icc_igrpen1_el1, x[0-9]+\ndsb sy\nisb')
        self.assertRegex(instructions, r'dsb ishst\nmsr icc_sgi1r_el1, x[0-9]+\nisb')
        self.assertRegex(instructions, r'msr cntv_ctl_el0, x[0-9]+\nisb')
        self.assertNotRegex(self.text, r'__asm__ volatile \("[^"]*;')
        self.assertIn(r'msr icc_sgi1r_el1, %1\n\tisb\n\tmrs %0, cntvct_el0', self.text)


if __name__ == '__main__':
    unittest.main()
