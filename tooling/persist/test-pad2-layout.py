#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only tests for the pad2 size rule and GPT builder (tooling/persist/layout_pad2.py, build-gpt-pad2.py) against the
design document's numbers (the 2026-11-30 pad2 design, LAYOUT.md) and the unit's stock GPT bins.

The stock bins come from env PIANO_PAD2_STOCK_GPT (a folder with sda-gpt-head.bin / sda-gpt-tail.bin), else from the newest
pad2 backup on the mounted NAS; they are copied to a temp dir and the NAS is never written. Without them the builder tests
skip; the pure size-rule tests always run."""
import hashlib
import importlib.util
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path

D = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402

spec = importlib.util.spec_from_file_location('layout_pad2', Path(__file__).with_name('layout_pad2.py'))
layout = importlib.util.module_from_spec(spec)
spec.loader.exec_module(layout)
spec = importlib.util.spec_from_file_location('builder', Path(__file__).with_name('build-gpt-pad2.py'))
builder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(builder)
B = common.LBA


def stock_dir():
    env = os.environ.get('PIANO_PAD2_STOCK_GPT')
    if env and (Path(env) / builder.STOCK_HEAD).exists():
        return Path(env)
    hits = sorted(Path(__import__('os').environ.get('PIANO_BACKUP_ROOT', '/nonexistent')).glob('pad2-*/backup-*/gpt'))
    return hits[-1] if hits and (hits[-1] / builder.STOCK_HEAD).exists() else None


HAVE_STOCK = stock_dir() is not None
# LAYOUT.md §2.2, the 1 TB instance, byte for byte.
DESIGN_1TB = {
    'userdata': (3632128, 37186559), 'esp': (37187584, 37711871), 'macos_root_a': (37711872, 46100479),
    'macos_root_b': (46100480, 54489087), 'macos_store': (54489088, 188975103), 'linux_area': (188975104, 205752319),
}
# LAYOUT.md "The three instances", per-capacity rows (userdata / esp / root_a / root_b / store / linux_area-or-None).
INSTANCES = {
    64167936: {'userdata': (3632128, 12020735), 'esp': (12021760, 12546047), 'macos_root_a': (12546048, 20934655),
               'macos_root_b': (20934656, 29323263), 'macos_store': (29323264, 63143935), 'linux_area': None,
               'seed_gib': 128, 'data_store_lba': 29326335, 'esp_first': 12021760, 'store_bounds': (29326335, 63143935),
               'tail_blocks': 1023995, 'entries_used': 38},
    124552192: {'userdata': (3632128, 20409343), 'esp': (20410368, 20934655), 'macos_root_a': (20934656, 29323263),
                'macos_root_b': (29323264, 37711871), 'macos_store': (37711872, 105086975),
                'linux_area': (105086976, 121864191), 'seed_gib': 256, 'data_store_lba': 37713919, 'esp_first': 20410368,
                'store_bounds': (37713919, 105086975), 'tail_blocks': 2687995, 'entries_used': 39},
    257933312: {'userdata': (3632128, 37186559), 'esp': (37187584, 37711871), 'macos_root_a': (37711872, 46100479),
                'macos_root_b': (46100480, 54489087), 'macos_store': (54489088, 188975103),
                'linux_area': (188975104, 205752319), 'seed_gib': 512, 'data_store_lba': 54491135, 'esp_first': 37187584,
                'store_bounds': (54491135, 188975103), 'tail_blocks': 52180987, 'entries_used': 39},
}
# LAYOUT.md "Layout v3 (triple-OS, owner 2026-12-01)": pad2's unit profile — pad1's structure with the owner's sizes,
# byte for byte. The reserved tail is the same region the superseded §2.2/01:0x tables left unallocated.
TRIPLE_OS_SPEC = {
    'lun0_blocks': 257933312, 'order': ['userdata', 'esp', 'macos_data', 'linux_rootfs', 'shared_data'],
    'userdata_gib': 128, 'esp_gib': 2, 'pool_gib': 256, 'linux_rootfs_gib': 128, 'reserved_tail_blocks': 52180987,
}
TRIPLE_OS_1TB = {
    'userdata': (3632128, 37186559), 'esp': (37187584, 37711871), 'macos_data': (37711872, 105086975),
    'linux_rootfs': (105086976, 138641407), 'shared_data': (138641408, 205752319),
}
TRIPLE_OS_TAIL = (205752320, 257933306, 52180987)
# The 1 TB reference unit's committed template: its stock_gpt pins are that unit's own (no pin lives in build-gpt-pad2.py
# since 2026-12-07, storage-SKU design D3) — the head bin's sha256 and the tail bin's LAST 5 LBAs.
TEMPLATE = json.loads(Path(__file__).with_name('pad2-triple-os.template.json').read_text())
TEMPLATE_PINS = (TEMPLATE['stock_gpt']['head_sha256'], TEMPLATE['stock_gpt']['tail_sha256'])


@unittest.skipUnless(HAVE_STOCK, 'no stock GPT bins (env PIANO_PAD2_STOCK_GPT or the pad2 NAS backup)')
class StockBins(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.src = stock_dir()
        cls.dir = Path(cls.tmp.name) / 'stock'
        cls.dir.mkdir()
        for name in (builder.STOCK_HEAD, builder.STOCK_TAIL):
            (cls.dir / name).write_bytes((cls.src / name).read_bytes())      # copied: the NAS is never written
        cls.head0, cls.tail0, cls.h1, cls.entries, cls.blocks, cls.first, cls.last = builder.read_stock(cls.dir, TEMPLATE_PINS)
        # the A/B size-rule table is passed explicitly: the builder's default is the installable policy since 2026-12-07
        cls.built = builder.build_tables(cls.head0, cls.tail0, cls.h1, cls.entries, cls.blocks, cls.first, cls.last, {},
                                         layout.table(cls.blocks))

    def test_the_reference_units_pins_are_the_consumers_convention(self):
        # the template's stock_gpt: the head bin's sha256 and the tail bin's LAST 5 LBAs — NOT the whole 6-LBA bin (unit_profile
        # ._gpt_pins / install-pad2.sh / maint-session read the live disk's last 5 LBAs)
        self.assertEqual(hashlib.sha256(self.head0).hexdigest(), TEMPLATE_PINS[0])
        self.assertEqual(hashlib.sha256(self.tail0[B:]).hexdigest(), TEMPLATE_PINS[1])
        self.assertNotEqual(hashlib.sha256(self.tail0).hexdigest(), TEMPLATE_PINS[1])

    def test_stock_bins_parse_to_the_design(self):
        # LAYOUT.md §2.1/§2.2 [fact]: geometry, the 34 stock entries, userdata at 3632128 ending at LastUsable.
        self.assertEqual((self.blocks, self.first, self.last), (257933312, 6, 257933306))
        self.assertEqual(str(uuid.UUID(bytes_le=self.h1['disk_guid'])).upper(), '8BD17FF0-167A-F9AC-FB43-0F815D576AFC')
        old = builder.entries_of(self.entries, 64)
        self.assertEqual(len(old), 34)
        by_no = {e['number']: e for e in old}
        self.assertEqual(by_no[33]['name'], 'super')
        self.assertEqual(by_no[33]['last_lba'], layout.SUPER_LAST)
        ud = by_no[34]
        self.assertEqual((ud['name'], ud['first_lba'], ud['last_lba'], ud['type'], ud['attributes']),
                         ('userdata', 3632128, 257933306, layout.USERDATA_TYPE, 0))
        self.assertNotIn(35, by_no)

    def test_builder_output_parses_back_and_matches_the_rule(self):
        head, tail_full, old, new, new_parts, t, ecrc, lines = self.built
        t1 = layout.table(257933312)
        self.assertEqual(t['entries'], t1['entries'])
        for copy, blob, hoff, eoff, my in (('primary', head, B, 2 * B, 1), ('backup', tail_full, 5 * B, B, self.blocks - 1)):
            h = builder.header(blob[hoff:hoff + B])
            self.assertEqual(builder.header_crc(blob[hoff:hoff + B], 92), h['header_crc32'], copy)
            self.assertEqual(zlib.crc32(blob[eoff:eoff + 64 * builder.ENTRY]) & 0xffffffff, h['entries_crc32'], copy)
            self.assertEqual(h['my_lba'], my)
            self.assertEqual(h['disk_guid'], self.h1['disk_guid'])
            self.assertEqual((h['first_usable_lba'], h['last_usable_lba'], h['entry_count'], h['entry_size']),
                             (self.h1['first_usable_lba'], self.h1['last_usable_lba'], 64, builder.ENTRY))
        self.assertEqual(head[2 * B:3 * B], tail_full[B:2 * B])            # both copies carry the same entries
        self.assertEqual(head[:B], self.head0[:B])                         # the protective MBR unchanged
        self.assertEqual(head[4 * B:], self.head0[4 * B:])                 # padding unchanged
        self.assertEqual(tail_full[:B], self.tail0[:B])                    # userdata's last block untouched

    def test_entries_1_to_33_are_byte_identical(self):
        head, tail_full = self.built[0], self.built[1]
        new_entries = head[2 * B:2 * B + 33 * builder.ENTRY]
        self.assertEqual(new_entries, self.entries[:33 * builder.ENTRY])
        self.assertEqual(tail_full[B:B + 33 * builder.ENTRY], self.tail0[B:B + 33 * builder.ENTRY])

    def test_userdata_entry_only_its_end_moves(self):
        head = self.built[0]
        old_ud = self.entries[33 * builder.ENTRY:34 * builder.ENTRY]
        new_ud = head[2 * B + 33 * builder.ENTRY:2 * B + 34 * builder.ENTRY]
        self.assertEqual(new_ud[:40], old_ud[:40])                          # type, GUID, start
        self.assertEqual(struct.unpack_from('<Q', new_ud, 40)[0], 37186559)  # shrunk end
        self.assertEqual(new_ud[48:], old_ud[48:])                          # attributes + name

    def test_new_entries_carry_the_rule(self):
        head, tail_full, old, new, new_parts, t, ecrc, lines = self.built
        self.assertEqual(new_parts[0]['name'], 'esp')
        self.assertEqual((new_parts[0]['first'], new_parts[0]['last']), DESIGN_1TB['esp'])
        for part, (first, last) in zip(new_parts, (DESIGN_1TB[k] for k in ('esp', 'macos_root_a', 'macos_root_b',
                                                                           'macos_store', 'linux_area'))):
            self.assertEqual((part['first'], part['last']), (first, last))
        self.assertEqual([p['type'] for p in new_parts],
                         [layout.ESP_TYPE] + [layout.DATA_TYPE] * 3 + [layout.LINUX_TYPE])
        disk = uuid.UUID(bytes_le=self.h1['disk_guid'])
        esp = [p for p in new_parts if p['name'] == 'esp'][0]
        self.assertEqual(esp['guid'], str(layout.unique_guid(disk, 'esp', 35)).upper())
        blob = head[2 * B + 34 * builder.ENTRY:2 * B + 39 * builder.ENTRY]
        for i, p in enumerate(new_parts):
            e = blob[i * builder.ENTRY:(i + 1) * builder.ENTRY]
            self.assertEqual(str(uuid.UUID(bytes_le=e[16:32])).upper(), p['guid'])
            self.assertEqual(e[56:128].decode('utf-16le').rstrip('\0'), p['name'])
            self.assertEqual(struct.unpack_from('<QQQ', e, 32), (p['first'], p['last'], 0))
        self.assertEqual(head[2 * B + 39 * builder.ENTRY:2 * B + 64 * builder.ENTRY], bytes(25 * builder.ENTRY))  # 40..64 stay zero

    def test_guid_overrides_and_determinism(self):
        ruled = layout.table(self.blocks)
        again = builder.build_tables(self.head0, self.tail0, self.h1, self.entries, self.blocks, self.first, self.last, {},
                                     ruled)
        self.assertEqual(again[1][2 * B:], self.built[1][2 * B:])            # same inputs -> the same tables
        custom = uuid.uuid4()
        over = builder.build_tables(self.head0, self.tail0, self.h1, self.entries, self.blocks, self.first, self.last,
                                    {'esp': custom}, ruled)
        self.assertEqual(str(uuid.UUID(bytes_le=over[0][2 * B + 34 * builder.ENTRY + 16:
                                                     2 * B + 34 * builder.ENTRY + 32])).upper(), str(custom).upper())
        self.assertEqual(over[0][2 * B:2 * B + 34 * builder.ENTRY], self.built[0][2 * B:2 * B + 34 * builder.ENTRY])

    def test_cli_outputs_and_refusals(self):
        # --profile is required (no layout is a module default) and carries this unit's stock_gpt pins
        script = str(Path(__file__).with_name('build-gpt-pad2.py'))
        no_profile = Path(self.tmp.name) / 'out-noprofile'
        r = subprocess.run([sys.executable, script, '--backup-dir', str(self.dir), '--out', str(no_profile)],
                           capture_output=True, text=True, timeout=120)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('--profile is required', r.stderr)
        self.assertFalse(no_profile.exists())
        profile = Path(self.tmp.name) / 'reference.json'
        profile.write_text(json.dumps({**TEMPLATE, 'layout': json.loads(json.dumps(layout.triple_os(TEMPLATE['layout_spec'])))}))
        out = Path(self.tmp.name) / 'out'
        r = subprocess.run([sys.executable, script, '--backup-dir', str(self.dir), '--profile', str(profile), '--out', str(out)],
                           capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stderr)
        primary, backup = (out / 'new-primary.bin').read_bytes(), (out / 'new-backup.bin').read_bytes()
        self.assertEqual((len(primary), len(backup)), (6 * B, 5 * B))
        record = json.loads((out / 'pad2-gpt.json').read_text())
        self.assertEqual(record['layout_kind'], 'pad2-triple-os')
        self.assertEqual((record['data_store_lba'], record['seed_gib']), (37713919, 256))
        self.assertEqual(record['new-backup.bin']['lba'], 257933307)
        self.assertIn('seek=257933307', record['new-backup.bin']['dd'])
        self.assertEqual(record['stock_gpt_pins'], {builder.STOCK_HEAD: TEMPLATE_PINS[0],
                                                    f'{builder.STOCK_TAIL} (last 5 LBAs)': TEMPLATE_PINS[1]})
        self.assertEqual(hashlib.sha256(primary).hexdigest(), record['new-primary.bin']['sha256'])
        self.assertEqual(hashlib.sha256(backup).hexdigest(), record['new-backup.bin']['sha256'])
        # A mutated stock bin, another unit's pins and no pins at all refuse; an --out inside the backup dir refuses.
        bad = Path(self.tmp.name) / 'bad'
        bad.mkdir()
        (bad / builder.STOCK_HEAD).write_bytes(self.head0[:B] + bytes([1]) + self.head0[B + 1:])
        (bad / builder.STOCK_TAIL).write_bytes(self.tail0)
        for pins in (TEMPLATE_PINS, None, ('ab' * 32, TEMPLATE_PINS[1])):
            with self.assertRaises(SystemExit, msg=pins):
                builder.read_stock(bad, pins)
        for pins in (None, ('ab' * 32, TEMPLATE_PINS[1]), (TEMPLATE_PINS[0], 'cd' * 32)):
            with self.assertRaises(SystemExit, msg=pins):
                builder.read_stock(self.dir, pins)          # unpinned, or not this unit's pins: never accepted
        r = subprocess.run([sys.executable, script, '--backup-dir', str(self.dir), '--profile', str(profile),
                            '--out', str(self.dir / 'nested')], capture_output=True, text=True, timeout=120)
        self.assertNotEqual(r.returncode, 0)
        self.assertFalse((self.dir / 'nested').exists())

    def test_full_sparse_image_parse_back(self):
        """Phase-1 rehearsal shape: the tables in a sparse LUN0-sized image parse back clean (CRCs, entries 1..33 byte-identical,
        alternate GPT valid) without materializing the 1 TB."""
        head, tail_full = self.built[0], self.built[1]
        img = Path(self.tmp.name) / 'lun0.img'
        with open(img, 'wb') as f:
            f.truncate(self.blocks * B)
            f.write(head)                                                   # LBAs 0-5
            os.pwrite(f.fileno(), self.tail0[:B], (self.blocks - 6) * B)    # userdata's last block, stock
            os.pwrite(f.fileno(), tail_full[B:], (self.blocks - 5) * B)     # new-backup.bin, LBAs B-5..B-1
        self.assertLess(os.stat(img).st_blocks * 512, 2 ** 20)              # sparse: ~64 KiB, not 1 TB
        with open(img, 'rb') as f:
            tail = os.pread(f.fileno(), 6 * B, (self.blocks - 6) * B)
        h1, h2 = builder.header(head[B:2 * B]), builder.header(tail[5 * B:])
        self.assertEqual(builder.header_crc(head[B:2 * B], 92), h1['header_crc32'])
        self.assertEqual(builder.header_crc(tail[5 * B:], 92), h2['header_crc32'])
        self.assertEqual(h1['entries_crc32'], h2['entries_crc32'])
        self.assertEqual(head[2 * B:3 * B], tail[B:2 * B])
        self.assertEqual(head[2 * B:2 * B + 33 * builder.ENTRY], self.entries[:33 * builder.ENTRY])
        new = builder.entries_of(head[2 * B:4 * B], 64)
        builder.check_table(new, 6, self.blocks - 6)          # raises SystemExit on any overlap or out-of-range entry
        self.assertEqual({e['number']: (e['name'], e['first_lba'], e['last_lba']) for e in new if e['number'] >= 34},
                         {34: ('userdata', 3632128, 37186559), 35: ('esp',) + DESIGN_1TB['esp'],
                          36: ('macos_root_a',) + DESIGN_1TB['macos_root_a'], 37: ('macos_root_b',) + DESIGN_1TB['macos_root_b'],
                          38: ('macos_store',) + DESIGN_1TB['macos_store'], 39: ('linux_area',) + DESIGN_1TB['linux_area']})
        self.assertEqual(h2['my_lba'], self.blocks - 1)
        self.assertEqual(h2['entries_lba'], self.blocks - 5)

    def test_triple_os_build_tables(self):
        """The unit profile's layout (Layout v3) against the stock bins: entries 1-33 byte-identical, userdata only its
        end moves, CRCs valid, and a sparse 1 TB parse-back whose alternate GPT is valid with NOTHING in the tail."""
        head, tail_full, old, new, new_parts, _, ecrc, lines = builder.build_tables(
            self.head0, self.tail0, self.h1, self.entries, self.blocks, self.first, self.last, {},
            layout.triple_os(TRIPLE_OS_SPEC))
        self.assertEqual([p['name'] for p in new_parts], ['esp', 'macos_data', 'linux_rootfs', 'shared_data'])
        for part, name in zip(new_parts, ('esp', 'macos_data', 'linux_rootfs', 'shared_data')):
            self.assertEqual((part['first'], part['last']), TRIPLE_OS_1TB[name])
        self.assertEqual([p['type'] for p in new_parts],
                         [layout.ESP_TYPE, layout.MACOS_DATA_TYPE, layout.LINUX_TYPE, layout.SHARED_TYPE])
        disk = uuid.UUID(bytes_le=self.h1['disk_guid'])
        for p in new_parts:
            self.assertEqual(p['guid'], str(layout.unique_guid(disk, p['name'], p['number'])).upper())
        for blob, off in ((head, 2 * B), (tail_full, B)):
            self.assertEqual(blob[off:off + 33 * builder.ENTRY], self.entries[:33 * builder.ENTRY])
        old_ud = self.entries[33 * builder.ENTRY:34 * builder.ENTRY]
        new_ud = head[2 * B + 33 * builder.ENTRY:2 * B + 34 * builder.ENTRY]
        self.assertEqual(new_ud[:40], old_ud[:40])                          # type, GUID, stock start
        self.assertEqual(struct.unpack_from('<Q', new_ud, 40)[0], 37186559)  # shrunk end
        self.assertEqual(new_ud[48:], old_ud[48:])                          # attributes + name
        self.assertEqual(tail_full[:B], self.tail0[:B])                     # userdata's last block untouched
        img = Path(self.tmp.name) / 'lun0-v3.img'
        with open(img, 'wb') as f:
            f.truncate(self.blocks * B)
            f.write(head)                                                   # LBAs 0-5
            os.pwrite(f.fileno(), self.tail0[:B], (self.blocks - 6) * B)    # userdata's last block, stock
            os.pwrite(f.fileno(), tail_full[B:], (self.blocks - 5) * B)     # new-backup.bin, LBAs B-5..B-1
        self.assertLess(os.stat(img).st_blocks * 512, 2 ** 20)              # sparse: ~64 KiB, not 1 TB
        with open(img, 'rb') as f:
            tail = os.pread(f.fileno(), 6 * B, (self.blocks - 6) * B)
        h1, h2 = builder.header(head[B:2 * B]), builder.header(tail[5 * B:])
        self.assertEqual(builder.header_crc(head[B:2 * B], 92), h1['header_crc32'])
        self.assertEqual(builder.header_crc(tail[5 * B:], 92), h2['header_crc32'])
        self.assertEqual(h1['entries_crc32'], h2['entries_crc32'])
        self.assertEqual(head[2 * B:3 * B], tail[B:2 * B])
        new = builder.entries_of(head[2 * B:4 * B], 64)
        builder.check_table(new, 6, self.blocks - 6)          # raises SystemExit on any overlap or out-of-range entry
        self.assertEqual({e['number']: (e['name'], e['first_lba'], e['last_lba']) for e in new if e['number'] >= 34},
                         {34: ('userdata',) + TRIPLE_OS_1TB['userdata'], 35: ('esp',) + TRIPLE_OS_1TB['esp'],
                          36: ('macos_data',) + TRIPLE_OS_1TB['macos_data'],
                          37: ('linux_rootfs',) + TRIPLE_OS_1TB['linux_rootfs'],
                          38: ('shared_data',) + TRIPLE_OS_1TB['shared_data']})
        for e in new:                                         # the reserved tail: nothing allocated there
            self.assertLessEqual(e['last_lba'], TRIPLE_OS_TAIL[0] - 1, e['name'])
        self.assertEqual((h2['my_lba'], h2['entries_lba']), (self.blocks - 1, self.blocks - 5))

    def test_cli_with_the_unit_profile(self):
        profile = Path(self.tmp.name) / 'unit.json'
        want = layout.triple_os(TRIPLE_OS_SPEC)
        profile.write_text(json.dumps({**json.loads(Path(__file__).with_name('pad2-triple-os.template.json').read_text()),
                                       'layout': json.loads(json.dumps(want))}))
        out = Path(self.tmp.name) / 'out-v3'
        r = subprocess.run([sys.executable, str(Path(__file__).with_name('build-gpt-pad2.py')), '--backup-dir', str(self.dir),
                            '--profile', str(profile), '--out', str(out)], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stderr)
        record = json.loads((out / 'pad2-gpt.json').read_text())
        self.assertEqual(record['layout_kind'], 'pad2-triple-os')
        self.assertEqual((record['data_store_lba'], record['esp_first'], record['seed_gib']), (37713919, 37187584, 256))
        self.assertEqual([(p['name'], p['first'], p['last']) for p in record['new_partitions']],
                         [(n,) + TRIPLE_OS_1TB[n] for n in ('esp', 'macos_data', 'linux_rootfs', 'shared_data')])
        # A profile built for another capacity refuses against this unit's stock tables.
        other = layout.triple_os({**TRIPLE_OS_SPEC, 'lun0_blocks': 124552192, 'userdata_gib': 64,
                                  'reserved_tail_blocks': 524288})
        with self.assertRaises(SystemExit):
            builder.build_tables(self.head0, self.tail0, self.h1, self.entries, self.blocks, self.first, self.last, {},
                                 other)


class SizeRule(unittest.TestCase):
    def test_instances_match_the_design(self):
        for blocks, want in INSTANCES.items():
            t = layout.table(blocks)
            by_name = {e['name']: (e['first'], e['last']) for e in t['entries']}
            self.assertEqual(by_name, {k: v for k, v in want.items() if k in
                                       ('userdata', 'esp', 'macos_root_a', 'macos_root_b', 'macos_store', 'linux_area')
                                       and v is not None}, f'{blocks} blocks')
            self.assertEqual((t['seed_gib'], t['data_store_lba'], t['esp_first']), (want['seed_gib'], want['data_store_lba'],
                                                                                    want['esp_first']))
            self.assertEqual(tuple(t['store_bounds']), want['store_bounds'])
            self.assertEqual((t['tail_blocks'], t['entries_used']), (want['tail_blocks'], want['entries_used']))
            self.assertEqual(t['window_blocks'], layout.window_blocks(want['seed_gib']))

    def test_windows(self):
        # LAYOUT.md "Size rule": W(D) = D*262144 + 8D + 1; W(200) reproduces pad1's installed window [fact-checked].
        self.assertEqual(layout.window_blocks(200), 52430401)
        self.assertEqual(layout.window_blocks(512), 134221825)
        for d in (16, 32, 64, 128, 256):
            self.assertEqual(layout.window_blocks(d), d * 262144 + 8 * d + 1)
            self.assertEqual(layout.window_blocks(d), common.store_blocks(d * 262144))

    def test_pad1_store_arithmetic_reproduces(self):
        # store_first = partition_last + 1 - reserve - W (NativeUfs.cpp:1748) gives pad1's installed 71859642 [fact-checked].
        self.assertEqual(common.DATA_LAST + 1 - common.RESERVE_BLOCKS - layout.window_blocks(200), 71859642)
        self.assertEqual(common.store_first(common.DATA_LAST, layout.window_blocks(200)), 71859642)

    def test_512_byte_columns(self):
        # LAYOUT.md §2.2's 512-byte sector columns (8 x the 4K LBAs).
        t = layout.table(257933312)
        by = {e['name']: e for e in t['entries']}
        self.assertEqual((by['userdata']['first'] * 8, by['userdata']['blocks'] * 8), (29057024, 268435456))
        self.assertEqual((by['esp']['first'] * 8, by['esp']['blocks'] * 8), (297500672, 4194304))
        self.assertEqual(by['macos_store']['blocks'] * B, 550854721536)     # 513.02 GiB

    def test_refuses_outside_every_class(self):
        # A class is a band over the live block count (2026-12-07 storage-SKU design D1): only below the 128 GB band and at
        # or above the driver's 2^32-block ceiling is a LUN 0 refused. What the old exact allowlist refused — one block beside
        # a measured count, 100,000,000, the 128 GB estimate — is a class member now.
        for blocks in (0, 22097085, 1 << 32):
            with self.assertRaises(ValueError, msg=blocks):
                layout.table(blocks)
        for blocks in (64167935, 124552193, 257933311, 100000000, 32083968):
            self.assertEqual(layout.table(blocks)['blocks'], blocks)


class TripleOs(unittest.TestCase):
    def test_pad2_profile_table(self):
        # LAYOUT.md "Layout v3", the 1 TB table byte for byte: pad1's triple-OS structure with the owner's sizes.
        t = layout.triple_os(TRIPLE_OS_SPEC)
        self.assertEqual({e['name']: (e['first'], e['last']) for e in t['entries']}, TRIPLE_OS_1TB)
        self.assertEqual([(e['number'], e['name'], e['type_guid']) for e in t['entries']],
                         [(34, 'userdata', layout.USERDATA_TYPE), (35, 'esp', layout.ESP_TYPE),
                          (36, 'macos_data', layout.MACOS_DATA_TYPE), (37, 'linux_rootfs', layout.LINUX_TYPE),
                          (38, 'shared_data', layout.SHARED_TYPE)])
        self.assertEqual(t['entries'][0].get('stock'), True)
        self.assertEqual((t['kind'], t['seed_gib'], t['entries_used'], t['capacity']),
                         (layout.TRIPLE_OS_MARKER, 256, 38, '1TB'))
        self.assertEqual(t['window_blocks'], 256 * 262144 + 8 * 256 + 1)           # W(256) = 67,110,913
        self.assertEqual(t['data_store_lba'], 37713919)                            # store_first + 2047
        self.assertEqual(tuple(t['store_bounds']), (37713919, 105086975))
        self.assertEqual((t['esp_first'], t['esp_blocks']), (37187584, 524288))
        by = {e['name']: e for e in t['entries']}
        self.assertEqual(by['macos_data']['blocks'],
                         layout.align8(layout.STORE_FRONT_PAD + layout.window_blocks(256) + layout.STORE_RESERVE))
        self.assertEqual(by['macos_data']['blocks'] * B, 275968425984)             # 257.02 GiB
        self.assertEqual(by['shared_data']['blocks'] * B, 274886295552)            # 256.01 GiB, the owner's ~256
        for e in t['entries'][1:]:                                                 # userdata keeps its stock start
            self.assertEqual((e['first'] % layout.ALIGN, e['blocks'] % layout.ALIGN), (0, 0), e['name'])

    def test_pad1_store_rule_reproduces(self):
        # The rule Layout v3 states (cutover kit / TRIPLE-OS-DISK-ARCHITECTURE.md §5.1): the bound store is W(D) blocks,
        # placed end-derived below the 1 GiB reserve; pad1's installed numbers reproduce [fact-checked].
        self.assertEqual(layout.window_blocks(128), 33555457)
        self.assertEqual(124552186 + 1 - layout.STORE_RESERVE - layout.window_blocks(128), 90734586)
        # pad2 v3 SIZES macos_data by the same rule: align8(2047 + W(256) + reserve); the window lands at +2047.
        self.assertEqual(layout.align8(layout.STORE_FRONT_PAD + layout.window_blocks(256) + layout.STORE_RESERVE), 67375104)
        self.assertEqual(105086975 + 1 - layout.STORE_RESERVE - layout.window_blocks(256), 37713919)

    def test_reserved_tail_guard(self):
        t = layout.triple_os(TRIPLE_OS_SPEC)
        self.assertEqual((t['reserved_tail']['first'], t['reserved_tail']['last'], t['reserved_tail']['blocks']),
                         TRIPLE_OS_TAIL)
        self.assertEqual(t['tail_blocks'], TRIPLE_OS_TAIL[2])
        for e in t['entries']:
            self.assertLess(e['last'], t['reserved_tail']['first'], e['name'])
        self.assertEqual(t['reserved_tail']['last'], t['last_usable'])
        # The tail is a floor: shared_data is floored to 8 MiB, so the real tail is never smaller than asked.
        odd = layout.triple_os({**TRIPLE_OS_SPEC, 'reserved_tail_blocks': TRIPLE_OS_TAIL[2] - 1})
        self.assertEqual((odd['reserved_tail']['blocks'], odd['entries'][-1]['blocks']),
                         (TRIPLE_OS_TAIL[2], t['entries'][-1]['blocks']))
        smaller = layout.triple_os({**TRIPLE_OS_SPEC, 'reserved_tail_blocks': 60 * 262144})
        self.assertGreaterEqual(smaller['reserved_tail']['blocks'], 60 * 262144)
        self.assertGreater(smaller['entries'][-1]['blocks'], t['entries'][-1]['blocks'])

    def test_spec_refusals(self):
        bad = ['not a dict',
               {**TRIPLE_OS_SPEC, 'order': ['userdata', 'esp', 'linux_rootfs', 'macos_data', 'shared_data']},
               {**TRIPLE_OS_SPEC, 'lun0_blocks': 999},
               {**TRIPLE_OS_SPEC, 'userdata_gib': 8}, {**TRIPLE_OS_SPEC, 'userdata_gib': 130},
               {**TRIPLE_OS_SPEC, 'esp_gib': 0}, {**TRIPLE_OS_SPEC, 'esp_gib': 32},
               {**TRIPLE_OS_SPEC, 'pool_gib': 8}, {**TRIPLE_OS_SPEC, 'pool_gib': 1024},
               {**TRIPLE_OS_SPEC, 'linux_rootfs_gib': 16},
               {**TRIPLE_OS_SPEC, 'reserved_tail_blocks': 1024},
               {**TRIPLE_OS_SPEC, 'reserved_tail_blocks': 257933307},
               {**TRIPLE_OS_SPEC, 'pool_gib': 512}]        # 512 + 128 + 128 leaves nothing for shared_data
        for spec in bad:
            with self.assertRaises(ValueError, msg=spec):
                layout.triple_os(spec)

    def test_template_builds_the_pad2_table(self):
        # The committed template (no serial) is the pad2 unit profile's spec.
        template = json.loads(Path(__file__).with_name('pad2-triple-os.template.json').read_text())
        self.assertEqual((template['layout_kind'], template['serial']), (layout.TRIPLE_OS_MARKER, ''))
        # The pins are the consumers' convention (unit_profile._gpt_pins / install-pad2.sh / maint-session): the head bin's
        # sha256, and the tail bin's LAST 5 LBAs — NOT the whole 6-LBA bin (2026-12-01 pad2-a4: the first capture recorded it
        # and every consumer refused). Since 2026-12-07 no pin lives in build-gpt-pad2.py: these are the reference unit's own,
        # and StockBins.test_the_reference_units_pins_are_the_consumers_convention checks them against the real bins.
        for key in ('head_sha256', 'tail_sha256'):
            self.assertRegex(template['stock_gpt'][key], r'^[0-9a-f]{64}$')
        t = layout.triple_os(template['layout_spec'])
        self.assertEqual({e['name']: (e['first'], e['last']) for e in t['entries']}, TRIPLE_OS_1TB)
        self.assertEqual((t['data_store_lba'], t['esp_first'], t['tail_blocks']), (37713919, 37187584, TRIPLE_OS_TAIL[2]))

    def test_unit_profile_round_trip(self):
        import unit_profile
        template = json.loads(Path(__file__).with_name('pad2-triple-os.template.json').read_text())
        want = layout.triple_os(template['layout_spec'])
        profile = {**template, 'serial': 'unit-xyz', 'layout': json.loads(json.dumps(want))}
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / 'p.json'
            path.write_text(json.dumps(profile))
            ul = unit_profile.profile_of(path)
            self.assertEqual((ul.kind, ul.serial), ('pad2', 'unit-xyz'))
            self.assertEqual(ul.root_parts, ('linux_rootfs',))
            self.assertEqual((ul.esp_number, ul.esp_first, ul.esp_blocks), (35, 37187584, 524288))
            self.assertEqual((ul.data_store_lba, ul.store_last), (37713919, 105086975))
            self.assertEqual({k: v for k, v in ul.nodes.items() if not str(v).startswith('<')},
                             {'lun0': 'sda', 'userdata': 'sda34', 'esp': 'sda35', 'macos_data': 'sda36',
                              'linux_rootfs': 'sda37', 'shared_data': 'sda38'})
            self.assertEqual(ul.part_keys, {name: name for name in TRIPLE_OS_1TB})
            # the profile's stock_gpt pins are the layout's gpt_old_pins (the builder proves its bins against them)
            self.assertEqual(ul.gpt_old_pins, TEMPLATE_PINS)
            # Any drift between the stored layout and the spec is refused, never guessed.
            stale = {**profile, 'layout': {**profile['layout'], 'data_store_lba': 12345}}
            (Path(td) / 'stale.json').write_text(json.dumps(stale))
            with self.assertRaises(ValueError):
                unit_profile.profile_of(Path(td) / 'stale.json')
            (Path(td) / 'nospec.json').write_text(json.dumps({k: v for k, v in profile.items() if k != 'layout_spec'}))
            with self.assertRaises(ValueError):
                unit_profile.profile_of(Path(td) / 'nospec.json')
            (Path(td) / 'nomark.json').write_text(json.dumps({**profile, 'layout_kind': 'other'}))
            with self.assertRaises(ValueError):
                unit_profile.profile_of(Path(td) / 'nomark.json')

    def test_cli_writes_the_unit_profile(self):
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / 'profile.json'
            r = subprocess.run([sys.executable, str(Path(__file__).with_name('layout_pad2.py')),
                                '--triple-os', str(Path(__file__).with_name('pad2-triple-os.template.json')),
                                '--json', str(out)], capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stderr)
            import unit_profile
            ul = unit_profile.profile_of(out)
            self.assertEqual((ul.data_store_lba, ul.esp_first, ul.serial), (37713919, 37187584, ''))
            self.assertEqual({e['name']: (e['first'], e['last']) for e in ul.table['entries']}, TRIPLE_OS_1TB)
            bad = Path(td) / 'bad.json'
            bad.write_text(json.dumps({**TRIPLE_OS_SPEC, 'userdata_gib': 8}))
            r = subprocess.run([sys.executable, str(Path(__file__).with_name('layout_pad2.py')),
                                '--triple-os', str(bad)], capture_output=True, text=True, timeout=120)
            self.assertNotEqual(r.returncode, 0)


if __name__ == '__main__':
    unittest.main(verbosity=2)
