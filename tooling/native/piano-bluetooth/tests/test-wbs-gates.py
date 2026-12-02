#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the opt-in WBS gates' byte guards against the locked 27.3 words, without Apple inputs."""
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'patcher'))
import native_macos27 as native

W1, W1_ORIGINAL, W1_PATCHED = native.WBS_HOST_GATE, 0x12000100, 0x52800020          # and w0,w8,#1 -> mov w0,#1
W2, W2_ORIGINAL, W2_PATCHED = native.WBS_FIRMWARE_GATE, 0x34000088, 0xd503201f      # cbz w8 -> nop
TEXT_END = W1 - 0x100000000 + 4


def image():
    fixture = native.NativeImage.__new__(native.NativeImage)
    fixture.entries, fixture.patches = {}, []
    # The locked slice maps __TEXT with file offset = VA - 0x100000000 (verified against the real arm64e output).
    fixture.segments = [('__TEXT', 0x100000000, TEXT_END, 0, TEXT_END)]
    fixture.data = bytearray(TEXT_END)
    for va, word in ((W1, W1_ORIGINAL), (W2, W2_ORIGINAL)):
        struct.pack_into('<I', fixture.data, va - 0x100000000, word)
    return fixture


class WbsGateTests(unittest.TestCase):
    def test_matching_words_patch_both_sites(self):
        fixture = image().wbs_gates()
        self.assertEqual(fixture.word(W1), W1_PATCHED)   # mov w0,#1
        self.assertEqual(fixture.word(W2), W2_PATCHED)   # nop
        self.assertEqual(fixture.patches, [
            dict(address=hex(W1), original=[hex(W1_ORIGINAL)], patched=[hex(W1_PATCHED)]),
            dict(address=hex(W2), original=[hex(W2_ORIGINAL)], patched=[hex(W2_PATCHED)]),
        ])
        self.assertIn('wbs_gates', fixture.entries)

    def test_default_run_leaves_both_gates_original(self):
        fixture = image()
        self.assertEqual(fixture.word(W1), W1_ORIGINAL)
        self.assertEqual(fixture.word(W2), W2_ORIGINAL)
        self.assertEqual(fixture.patches, [])

    def test_wrong_host_word_fails_closed_with_zero_writes(self):
        for offset in range(4):
            with self.subTest(offset=offset):
                fixture = image()
                fixture.data[W1 - 0x100000000 + offset] ^= 1
                with self.assertRaisesRegex(ValueError, 'WBS host gate differs'):
                    fixture.wbs_gates()
                self.assertEqual(fixture.word(W1), W1_ORIGINAL ^ (1 << (8 * offset)))
                self.assertEqual(fixture.word(W2), W2_ORIGINAL)
                self.assertEqual(fixture.patches, [])
                self.assertNotIn('wbs_gates', fixture.entries)

    def test_wrong_firmware_word_fails_closed_with_zero_writes(self):
        for offset in range(4):
            with self.subTest(offset=offset):
                fixture = image()
                fixture.data[W2 - 0x100000000 + offset] ^= 1
                with self.assertRaisesRegex(ValueError, 'WBS firmware gate differs'):
                    fixture.wbs_gates()
                # The host gate passes its check but must not be written: every guard is checked first.
                self.assertEqual(fixture.word(W1), W1_ORIGINAL)
                self.assertEqual(fixture.word(W2), W2_ORIGINAL ^ (1 << (8 * offset)))
                self.assertEqual(fixture.patches, [])
                self.assertNotIn('wbs_gates', fixture.entries)

    def test_non_cbz_or_shifted_cbz_at_the_firmware_gate_is_refused(self):
        for word, name in ((0xd503201f, 'nop'), (0x34000188, 'cbz to another target'),
                           (0xb4000088, 'cbz on x8 instead of w8'), (0x35000088, 'cbnz instead of cbz')):
            with self.subTest(word=hex(word)):
                fixture = image()
                struct.pack_into('<I', fixture.data, W2 - 0x100000000, word)
                with self.assertRaisesRegex(ValueError, 'WBS firmware gate differs'):
                    fixture.wbs_gates()
                self.assertEqual(fixture.patches, [])


if __name__ == '__main__':
    unittest.main(verbosity=2)
