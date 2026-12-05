#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the VM core patch train against a staged XNU source tree."""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


class KernelSourceTest(unittest.TestCase):
    xnu = None

    def source(self, path):
        return (self.xnu / path).read_text()

    def tunable(self, text, name, option):
        self.assertRegex(text, rf'TUNABLE\(bool, {name},\s*"{option}", false\);')

    def compile_and_run(self, text):
        with tempfile.TemporaryDirectory(prefix='piano-vm-core-') as scratch:
            binary = Path(scratch) / 'test'
            subprocess.run([
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=undefined', '-fno-sanitize-recover=all',
                '-x', 'c', '-', '-o', binary,
            ], input=text, text=True, check=True)
            subprocess.run([binary], check=True)


class HostStatsTests(KernelSourceTest):
    def test_opt_in_preserves_reply_and_caps_repeated_logs(self):
        src = self.source('osfmk/kern/host.c')
        self.tunable(src, 'piano_vm_stats_quiet', 'piano-vm-stats-quiet')
        guard = re.search(r'if \((!piano_vm_stats_quiet .*?)\) \{', src, re.S)
        self.assertIsNotNone(guard)
        self.assertIn('DTRACE_VM2(vm_stats_bad_count', src[guard.end():guard.end() + 1000])
        self.compile_and_run(r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#define os_atomic_load(p, order) (*(p))
#define os_atomic_inc_orig(p, order) ((*(p))++)
static unsigned int logs(bool piano_vm_stats_quiet) {
    unsigned int count = 0;
    uint32_t vm_stats_bad_count_logs = 0;
    for (int i = 0; i < 104; i++) {
        if (''' + guard[1] + r''') {
            count++;
        }
    }
    return count;
}
int main(void) {
    assert(logs(false) == 104);
    assert(logs(true) == 5);
}
''')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--xnu', required=True, type=Path)
    args, remaining = parser.parse_known_args()
    KernelSourceTest.xnu = args.xnu
    unittest.main(argv=[__file__, *remaining])
