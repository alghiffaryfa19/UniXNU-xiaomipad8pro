#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only test for the HFS+ volume header parse (tooling/persist/common.py hfsx_volume_header) that the pad2 shared
checks use (maint-session.py shared-format, write-plan-pad2.py --shared-image): the header is big-endian, and the real
newfs_hfs -s -v Shared image must pass.

The fixture is the first 4 KiB of the real host-made image /Volumes/extssd2tb/scratch/pad2-pool/shared-data.img
(signature "HX" at 1024, blockSize 4096, totalBlocks 67110912, journalInfoBlock 0), bytes copied into
hfsx-shared-head-4k.dat; the 256 GiB image itself is not committed."""
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402

FIXTURE = Path(__file__).with_name('hfsx-shared-head-4k.dat')
IMAGE_BYTES = 67110912 * 4096   # the real partition size the header declares


def header_of(data):
    """The 512-byte HFS+ volume header 1024 bytes into the volume, from the fixture's 4 KiB head."""
    return data[1024:1536]


class TestHfsxVolumeHeader(unittest.TestCase):
    def test_real_image_header(self):
        data = FIXTURE.read_bytes()
        self.assertEqual(len(data), 4096)
        vh = header_of(data)
        self.assertEqual(vh[0:2], b'HX', 'the real image carries the case-sensitive HX signature at 1024')
        self.assertEqual(common.hfsx_volume_header(vh), (0, 4096, 67110912),
                         'journalInfoBlock 0 (non-journaled), blockSize 4096, totalBlocks 67110912')
        _, block_size, total_blocks = common.hfsx_volume_header(vh)
        self.assertEqual(total_blocks * block_size, IMAGE_BYTES,
                         'the header describes exactly the real image size, so shared-format accepts it')

    def test_little_endian_read_would_reject(self):
        # the bug (2026-12-01): '<I'/'<II' read the big-endian header as garbage and rejected the real newfs_hfs image
        vh = header_of(FIXTURE.read_bytes())
        bs_le, tb_le = struct.unpack_from('<II', vh, 40)
        self.assertNotEqual(bs_le * tb_le, IMAGE_BYTES)
        self.assertNotEqual(bs_le, 4096)

    def test_synthetic_be_header(self):
        # test-install-pad2.py make_shared_image's synthetic stand-in, packed big-endian like the real header
        blocks = 16384
        vh = bytearray(512)
        vh[0:2], vh[2:4] = b'HX', struct.pack('>H', 5)
        struct.pack_into('>III', vh, 4, 0x100, int.from_bytes(b'10.0', 'big'), 0)
        struct.pack_into('>III', vh, 40, 4096, blocks, blocks - 64)
        self.assertEqual(common.hfsx_volume_header(bytes(vh)), (0, 4096, blocks))
        self.assertEqual(blocks * 4096, 64 * 1024 * 1024, 'the synthetic volume covers its 64 MiB image')


if __name__ == '__main__':
    unittest.main(verbosity=2)
