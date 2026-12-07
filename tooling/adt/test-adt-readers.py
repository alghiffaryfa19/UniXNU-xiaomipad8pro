#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the offline ADT readers with malformed binary inputs."""
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent


def node(props, children=()):
    return (struct.pack('<II', len(props), len(children)) +
            b''.join(name.encode().ljust(32, b'\0') + struct.pack('<I', len(data)) + data +
                     bytes(-len(data) % 4) for name, data in props) + b''.join(children))


class AdtReaders(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.adt = Path(tmp.name) / 'test.adt'
        self.kc = Path(tmp.name) / 'test.kc'
        self.tree = node([], [node([
            ('name', b'chosen\0'), ('dram-base', struct.pack('<Q', 0x8c0000000)),
            ('dram-size', struct.pack('<Q', 0x340000000)), ('syscfg-v2-data', b'\xff' * 24),
            ('mac-address-wifi0', bytes.fromhex('025049414e01')),
        ])])
        self.adt.write_bytes(self.tree)

    def run_tool(self, tool, *args):
        return subprocess.run([sys.executable, str(TOOLS / tool), *map(str, args)],
                              capture_output=True, text=True)

    def test_syscfg_rejects_truncated_padding_and_trailing_bytes(self):
        self.assertEqual(self.run_tool('check-syscfg.py', self.adt).returncode, 0)
        for broken, reason in [(self.tree[:-1], 'property value or padding'),
                               (self.tree[:7], 'node header'),
                               (self.tree + b'\0', 'trailing bytes')]:
            with self.subTest(reason=reason):
                self.adt.write_bytes(broken)
                result = self.run_tool('check-syscfg.py', self.adt)
                self.assertEqual(result.returncode, 1)
                self.assertIn(reason, result.stdout + result.stderr)
                self.assertNotIn('Traceback', result.stderr)

    def test_window_rejects_segment_shorter_than_its_header(self):
        header = struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 12, 1, 72, 0, 0)
        segment = struct.pack('<II16sQQQQiiii', 0x19, 72, b'__TEXT', 0x100000000,
                              0x4000, 0, 0, 5, 5, 0, 0)
        self.kc.write_bytes(header + segment)
        args = ('--adt', self.adt, '--kc', self.kc)
        good = self.run_tool('check-ram-window.py', *args)
        self.assertEqual(good.returncode, 0, good.stderr)
        self.kc.write_bytes(header + struct.pack('<II', 0x19, 8) + segment[8:])
        bad = self.run_tool('check-ram-window.py', *args)
        self.assertEqual(bad.returncode, 1)
        self.assertIn('short LC_SEGMENT_64', bad.stdout + bad.stderr)

    def test_window_follows_the_skus_adt_and_the_units_ddr_top(self):
        """A 12g fixture ADT (tooling/adt/ram_profiles.py) predicts the row's window; with the DDR top of a smaller unit the
        ADT is refused naming the row that unit needs; the 16g fixture on a 12 GB unit shows today's image shrunk."""
        def adt(dram_size, window):
            return node([], [node([('name', b'chosen\0'), ('dram-base', struct.pack('<Q', 0x8c0000000)),
                                   ('dram-size', struct.pack('<Q', dram_size)),
                                   ('darwinboot-memory-size', struct.pack('<Q', window))])])

        header = struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 12, 1, 72, 0, 0)
        self.kc.write_bytes(header + struct.pack('<II16sQQQQiiii', 0x19, 72, b'__TEXT', 0x100004000, 0x4000, 0, 0, 5, 5, 0, 0))
        # 8g asks for less than the old DarwinBoot's 8 GiB: no new FD is needed for it.
        self.adt.write_bytes(adt(0x140000000, 0x13fc00000))
        good = self.run_tool('check-ram-window.py', '--adt', self.adt, '--kc', self.kc)
        self.assertEqual(good.returncode, 0, good.stdout + good.stderr)
        self.assertIn('DRAM 0x8c0000000..0xa00000000; FD bound 0x200000000', good.stdout, 'the run is the ADT\'s own')
        self.assertIn('RAM window 0x8c0004000..0x9ffc04000 (5116 MiB)', good.stdout)
        # 12g is above that bound: an FD with firmware/patches/darwinboot/0001 (its .ram-window stamp) takes it.
        import hashlib
        fd = self.adt.with_suffix('.fd')
        fd.write_bytes(b'fixture')
        fd.with_name(fd.name + '.ram-window').write_text(f'{hashlib.sha256(b"fixture").hexdigest()} 0x340000000')
        self.adt.write_bytes(adt(0x240000000, 0x23fc00000))
        args = ('--adt', self.adt, '--kc', self.kc, '--fd', fd)
        good = self.run_tool('check-ram-window.py', *args)
        self.assertEqual(good.returncode, 0, good.stdout + good.stderr)
        self.assertIn('RAM window 0x8c0004000..0xaffc04000 (9212 MiB)', good.stdout)
        bad = self.run_tool('check-ram-window.py', *args, '--unit-run-top', '0xa00000000')
        self.assertEqual(bad.returncode, 1)
        self.assertIn("PROBLEM: the ADT's DRAM 0x8c0000000..0xb00000000 is above the unit's DDR top 0xa00000000: a 8g unit: "
                      'make its ADT with make-piano-adt.py --ram 8g', bad.stdout)
        self.adt.write_bytes(adt(0x340000000, 0x33fc00000))
        bad = self.run_tool('check-ram-window.py', *args, '--unit-run-top', '0xb00000000')
        self.assertEqual(bad.returncode, 1)
        self.assertIn('window 0x8c0004000..0xaffe04000 (9214 MiB)', bad.stdout, 'DarwinBoot would shrink it to the largest run')
        self.assertIn('a 12g unit: make its ADT with make-piano-adt.py --ram 12g', bad.stdout)


if __name__ == '__main__':
    unittest.main()
