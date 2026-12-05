#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check native and HVC ADTs using the same generator as the kernel collection."""

import importlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parent
parse_tree = importlib.import_module('adt-dump').parse_tree
RESEARCH = Path(os.environ.get('UNIXNU_RESEARCH', Path.home() /
                               'Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research'))


class OryonAdtTests(unittest.TestCase):
    def cpus(self, method):
        with tempfile.TemporaryDirectory(prefix='piano-oryon-') as tmp:
            adt = Path(tmp) / 'test.adt'
            subprocess.run([
                sys.executable, TOOLS / 'make-piano-adt.py', adt,
                '--unique-chip-id', '1', '--no-bt-address', '--no-wifi-address',
                '--hw-serial', '', '--psci-method', method,
            ], check=True, capture_output=True)
            _, children = parse_tree(adt.read_bytes())
        return next(nodes for props, nodes in children
                    if dict(props)['name'] == b'cpus\x00')

    @unittest.skipUnless(shutil.which('dtc') and (RESEARCH / 'UniXNU/scripts/unixnu').is_dir()
                         and (RESEARCH / 'UniXNU-sm8750-common/dts').is_dir(),
                         'requires dtc and the Piano research checkout')
    def test_native_and_hvc_adt_topology(self):
        children = self.cpus('smc')
        for props, _ in children:
            self.assertEqual(dict(props).get('piano-oryon-cluster-type'), struct.pack('<I', ord('P')))
        actual = [(struct.unpack('<I', dict(cpu)['reg'])[0],
                   struct.unpack('<I', dict(cpu)['cluster-type'])[0])
                  for cpu, _ in children]
        self.assertEqual(actual, [(i << 8, ord('E')) for i in range(6)] +
                         [(0x10000, ord('P')), (0x10100, ord('P'))])

        for props, _ in self.cpus('hvc'):
            self.assertNotIn('piano-oryon-cluster-type', dict(props))


if __name__ == '__main__':
    unittest.main(verbosity=2)
