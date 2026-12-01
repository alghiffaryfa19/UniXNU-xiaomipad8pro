# SPDX-License-Identifier: GPL-2.0-or-later
"""Build an arm64 fileset envelope for host tests using only synthetic data."""
import plistlib
import struct

PAGE = 0x4000
BASE = 0xfffffff007004000


def prelink_plist(*bundles, fmt=plistlib.FMT_XML):
    entries = [{'CFBundleIdentifier': bundle} for bundle in bundles]
    return plistlib.dumps({'_PrelinkInfoDictionary': entries}, fmt=fmt)


def kc_bytes(plist, text_data=b''):
    assert len(plist) < PAGE
    text = struct.pack('<II16s4Q4I', 0x19, 72, b'__TEXT', BASE, PAGE, 0, PAGE, 1, 1, 0, 0)
    prelink = struct.pack('<II16s4Q4I', 0x19, 152, b'__PRELINK_INFO', BASE + PAGE, PAGE,
                          PAGE, PAGE, 1, 1, 1, 0)
    info = struct.pack('<16s16sQQ8I', b'__info', b'__PRELINK_INFO', BASE + PAGE, PAGE, PAGE, *([0] * 7))
    commands = text + prelink + info
    header = struct.pack('<8I', 0xfeedfacf, 0x0100000c, 2, 12, 2, len(commands), 0, 0)
    assert len(header + commands + text_data) <= PAGE
    return (header + commands + text_data).ljust(PAGE, b'\0') + plist.ljust(PAGE, b'\0')
