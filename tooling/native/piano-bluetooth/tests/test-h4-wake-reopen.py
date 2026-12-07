#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the wake patch's generated ARM64 branches without Apple inputs."""
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'patcher'))
import native_macos27 as native


def image():
    fixture = native.NativeImage.__new__(native.NativeImage)
    fixture.cursor = native.CAVE
    fixture.entries, fixture.patches = {}, []
    fixture.stubs = {'_read': 0x1008cf474, '___error': 0x1008cda44, '__exit': 0x1008cdb24}
    fixture.segments = [('read site', 0x1000d6848, 16, 0, 16), ('tail', native.CAVE, 88, 16, 88)]
    fixture.data = bytearray(struct.pack('<4I', 0x941fe30b, 0xaa0003f4, 0x7100069f, 0x5400016b) + bytes(88))
    return fixture


class WakeReopenTests(unittest.TestCase):
    def setUp(self):
        self.fixture = image().h4_wake_reopen()
        self.entry = int(self.fixture.entries['h4_wake_reopen'], 16)

    def check_branch(self, pc, opcode, target, bits, shift=0):
        mask = (1 << bits) - 1
        word = self.fixture.word(pc)
        self.assertEqual(word & ~(mask << shift), opcode)
        offset = ((word >> shift) & mask)
        if offset & (1 << (bits - 1)):
            offset -= 1 << bits
        self.assertEqual(pc + 4 * offset, target)

    def test_data_keeps_the_original_path(self):
        self.check_branch(0x1000d684c, 0x14000000, self.entry, 26)
        self.assertEqual(self.fixture.word(self.entry), 0x7100041f)  # cmp w0,#1
        self.check_branch(self.entry + 4, 0x5400000b, self.entry + 16, 19, 5)  # b.lt
        self.assertEqual(self.fixture.word(self.entry + 8), 0xaa0003f4)  # mov x20,x0
        self.check_branch(self.entry + 12, 0x14000000, 0x1000d6850, 26)

    def test_eof_native_shutdown_and_other_errors_keep_the_original_path(self):
        self.check_branch(self.entry + 16, 0x34000000, self.entry + 72, 19, 5)  # cbz w0
        adrp, load = self.fixture.here(self.entry + 20, 2)
        self.assertEqual(adrp & 0x9f00001f, 0x90000008)
        self.assertEqual(load & 0xffc003ff, 0xb9400108)
        pages = ((adrp >> 29) & 3) | ((adrp >> 3) & 0x1ffffc)
        if pages & (1 << 20):
            pages -= 1 << 21
        self.assertEqual(((self.entry + 20) & ~4095) + pages * 4096 + ((load >> 10) & 4095) * 4, 0x100bace40)
        self.check_branch(self.entry + 28, 0x35000008, self.entry + 72, 19, 5)  # cbnz w8
        self.check_branch(self.entry + 60, 0x54000001, self.entry + 72, 19, 5)  # b.ne
        self.assertEqual(self.fixture.here(self.entry + 72, 2), [0xaa0003f4, 0x7100069f])  # original result and flags
        self.check_branch(self.entry + 80, 0x14000000, 0x1000d6880, 26)

    def test_eagain_goes_back_to_select(self):
        self.assertEqual(self.fixture.word(self.entry + 48), 0x71008d1f)
        self.check_branch(self.entry + 52, 0x54000000, self.entry + 84, 19, 5)  # b.eq
        self.check_branch(self.entry + 84, 0x14000000, 0x1000d67ec, 26)

    def test_estale_exits_nonzero(self):
        self.assertEqual(self.fixture.word(self.entry + 56), 0x7101191f)  # cmp w8,#70
        self.assertEqual(self.fixture.word(self.entry + 64), 0x52800020)  # mov w0,#1
        self.check_branch(self.entry + 68, 0x14000000, 0x1008cdb24, 26)  # b __exit

    def test_errno_lookup_preserves_read_result_and_stack(self):
        self.assertEqual(self.fixture.word(self.entry + 32), 0xf81f0fe0)  # str x0,[sp,#-16]!
        self.check_branch(self.entry + 36, 0x94000000, 0x1008cda44, 26)  # bl ___error
        self.assertEqual(self.fixture.here(self.entry + 40, 2), [0xb9400008, 0xf84107e0])  # errno, ldr x0,[sp],#16

    def test_requires_the_reviewed_read_site(self):
        for offset in range(0, 16, 4):
            with self.subTest(offset=offset):
                fixture = image()
                fixture.data[offset] ^= 1
                with self.assertRaisesRegex(ValueError, 'H4 read-result site differs'):
                    fixture.h4_wake_reopen()
                self.assertFalse(fixture.entries)


if __name__ == '__main__':
    unittest.main()
