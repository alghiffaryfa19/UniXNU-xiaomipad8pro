#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only tests of the storage SKUs (the 2026-12-07 storage-SKU design; REA-sku-storage-size §6, T1-T5 and T8).

Synthetic stock LUN 0 tables for 128 GB / 256 GB / 512 GB / 1 TB — the off-nominal counts of other UFS parts and the driver's
ceiling too — through the capacity bands (T1), the default policy (T2), the driver's name gate (T3), the GPT builder with
per-unit pins (T4, T5) and the unit profile loader (T8). Every GUID of a synthetic table is uuid5 of a fixed seed: never a
real unit's. Nothing here touches a device.

The 1 TB reference unit stays byte for byte: its committed template builds the table it always built, and with env
PIANO_PAD2_BUILT_GPT = a folder holding that unit's built new-primary.bin / new-backup.bin a rebuild from its own stock shape
(verified against the template's pins) is compared to those very bytes."""

import hashlib
import importlib.util
import json
import math
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import common  # noqa: E402
import unit_profile  # noqa: E402


def _load(name):
    spec = importlib.util.spec_from_file_location(name, HERE / f'{name}.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


layout, builder = _load('layout_pad2'), _load('build-gpt-pad2')
B, ENTRY = common.LBA, 128
TEMPLATE = json.loads((HERE / 'pad2-triple-os.template.json').read_text())
TEMPLATE_PINS = (TEMPLATE['stock_gpt']['head_sha256'], TEMPLATE['stock_gpt']['tail_sha256'])

# Every LUN 0 block count a class is built for: the four owner classes (the 128 GB one is an estimate), the three measured
# counts, off-nominal counts of other UFS parts, and the ceiling the driver's READ(10) allows (2^32 - 8 blocks).
SKUS = ((32083968, '128GB', 'full-disk-macos'), (64167936, '256GB', 'triple-os'), (124552192, '512GB', 'triple-os'),
        (257933312, '1TB', 'triple-os'))
OFF_NOMINAL = ((64000000, '256GB'), (125100000, '512GB'), (250000000, '1TB'), ((1 << 32) - 8, '2TB'))
ALL_BLOCKS = tuple(blocks for blocks, _, _ in SKUS) + tuple(blocks for blocks, _ in OFF_NOMINAL)

# The stock table of the model, entries 1-34 as dumped on a reference unit's stock tables: number, name, first, last, type
# GUID, attributes. Product facts — the same on every unit; userdata (#34) ends at LastUsable on every class. The unique
# GUIDs are per-unit random and are never kept here.
STOCK = (
    (1, 'switch', 6, 7, '6A4AFEF7-0D3F-453A-8A48-6373F67FFFF0', 0),
    (2, 'ssd', 8, 15, '2C86E742-745E-4FDD-BFD8-B6A7AC638772', 0),
    (3, 'dbg', 16, 23, '7B00B63B-DB10-4A44-B544-14D344F55DAC', 0),
    (4, 'bk01', 24, 31, '60CC1090-1FF1-4329-9FBA-7AA104F27F2B', 0),
    (5, 'secinfo', 32, 63, 'A2C69630-8BB1-4A8C-9D9F-38AB1D15C06C', 0),
    (6, 'bk03', 64, 127, '53E5B8DE-C6A6-4767-875F-6B72ECBED0B0', 0),
    (7, 'bk04', 128, 255, '30AEBF41-C0DB-4F61-B467-C454EFBE20C4', 0),
    (8, 'keystore', 256, 383, 'DE7D4029-0F5B-41C8-AE7E-F6C023A02B33', 0),
    (9, 'frp', 384, 511, '91B72D4D-71E0-4CBF-9B8E-236381CFF17A', 0),
    (10, 'countrycode_a', 512, 767, 'AE74A94E-A7D5-4A73-87C7-2A624E5C2733', 1125899906842624),
    (11, 'countrycode_b', 768, 1023, 'A2B8E08C-9071-459E-8CE1-12D875CA2F20', 0),
    (12, 'misc', 1024, 2047, '82ACC91F-357C-4A68-9C8F-689E1B1A23A1', 0),
    (13, 'bk05', 2048, 4095, '148A567D-D92F-4E05-B2D0-D425171C07DB', 0),
    (14, 'logfs', 4096, 6143, 'BC0330EB-3410-4951-A617-03898DBE3372', 0),
    (15, 'ffu', 6144, 8191, '7C7E2B25-D52C-4829-BA6E-76408DF1B3CF', 0),
    (16, 'vm-persist', 8192, 17919, '15F54A44-CB65-4CC5-92DE-38B13485BFDF', 0),
    (17, 'vm-bootsys_a', 17920, 23039, '7B034C58-8AFC-4974-9444-B03FBEE85236', 35747322042253312),
    (18, 'vm-bootsys_b', 23040, 28159, '77036CD4-03D5-42BB-8ED1-37E5A88BAA34', 70650219154374656),
    (19, 'mbnconfig', 28160, 36351, 'D96AA8FC-3B97-D9E6-1447-95A39CA79EC3', 0),
    (20, 'metadata', 36352, 52735, '988A98C9-2910-4123-AAEC-1CF6B1BC28F9', 0),
    (21, 'devinfo', 52736, 52737, '65ADDCF4-0C5C-4D9A-AC2D-D90B5CBFCD03', 1152921504606846976),
    (22, 'vbmeta_system_a', 52738, 52769, '1344859D-3A6A-4C14-A316-9E696B3A5400', 1154047404513689600),
    (23, 'vbmeta_system_b', 52770, 52801, 'FE3AB853-5B66-4D4A-BF85-8D90AF1C2C4A', 1152921504606846976),
    (24, 'bk07', 52802, 54015, '18E5CA2F-A642-48B8-82D3-96E444258252', 1152921504606846976),
    (25, 'charger', 54016, 54271, 'DEFDB200-D1CB-ACF2-2CE0-A112423B87D3', 0),
    (26, 'blackbox', 54272, 96255, '048E9437-3C11-4ED5-A9C1-2C3F42E1383A', 0),
    (27, 'oops', 96256, 100351, 'C549751F-0A51-4334-A85E-7D3F4FDB3127', 0),
    (28, 'rawdump', 100352, 177151, '66C9B323-F7FC-48B6-BF96-6F32E335A428', 0),
    (29, 'opconfig', 177152, 182271, '6690B4CE-70E9-4817-B9F1-25D64D888357', 0),
    (30, 'mem', 182272, 183295, '421884ED-C87B-4E42-8A93-DBA45EFF4F5C', 1152921504606846976),
    (31, 'mtdblk', 183296, 191487, '765D015E-F055-4F21-A741-74914A7A924D', 0),
    (32, 'rescue', 191488, 224255, '5594C694-C871-4B5F-90B1-690A6F68E0F7', 0),
    (33, 'super', 224256, 3632127, '89A12DE1-5E41-4CB3-8B4C-B1441EB5DA38', 0),
    (34, 'userdata', 3632128, None, '1B81E7E6-F50D-419B-A739-2AEEF8DA3335', 0),   # last = LastUsable of the unit
)


def synthetic_stock(blocks, seed, stock=STOCK):
    """A stock LUN 0 of BLOCKS 4 KiB blocks as the two 6-block bins of a backup set: sda-gpt-head.bin (LBAs 0-5: a zero
    protective MBR, the primary header, 64 entries, two padding blocks) and sda-gpt-tail.bin (LBAs B-6..B-1: userdata's last
    block, the backup entries, the backup header). Every GUID is uuid5 of SEED's namespace: deterministic, never a real unit's."""
    disk = uuid.uuid5(uuid.NAMESPACE_OID, f'piano synthetic stock {seed}')
    entries = bytearray(64 * ENTRY)
    for number, name, first, last, type_guid, attrs in stock:
        last = blocks - 6 if last is None else last
        raw = bytearray(ENTRY)
        raw[0:16] = uuid.UUID(type_guid).bytes_le
        raw[16:32] = uuid.uuid5(disk, f'piano synthetic: {name}').bytes_le
        struct.pack_into('<QQQ', raw, 32, first, last, attrs)
        name = name.encode('utf-16le')
        raw[56:56 + len(name)] = name
        entries[(number - 1) * ENTRY:number * ENTRY] = raw
    ecrc = zlib.crc32(entries) & 0xffffffff

    def header(my, alt, elba):
        h = bytearray(B)
        struct.pack_into('<8sIIIIQQQQ', h, 0, b'EFI PART', 0x10000, 92, 0, 0, my, alt, 6, blocks - 6)
        h[56:72] = disk.bytes_le
        struct.pack_into('<QII', h, 72, elba, 64, ENTRY)
        struct.pack_into('<I', h, 88, ecrc)
        struct.pack_into('<I', h, 16, zlib.crc32(h[:92]) & 0xffffffff)
        return bytes(h)

    # The backup GPT on a 4 KiB disk: the entry array (2 blocks) at B-5, two reserved blocks, the header at B-1; the stock
    # tail bin starts one block earlier, with userdata's last block.
    return (bytes(B) + header(1, blocks - 1, 2) + bytes(entries) + bytes(2 * B),
            bytes(B) + bytes(entries) + bytes(2 * B) + header(blocks - 1, 1, blocks - 5))


def pins_of(head, tail):
    """The consumers' convention (unit_profile._gpt_pins / install-pad2.sh): the head bin's sha256, the tail bin's LAST 5 LBAs."""
    return hashlib.sha256(head).hexdigest(), hashlib.sha256(tail[B:]).hexdigest()


def spans(table):
    return {e['name']: (e['first'], e['last']) for e in table['entries']}


class CapacityBands(unittest.TestCase):
    """T1: a class is a band over the live block count; an unmeasured count inside a band is a note, never a refusal."""

    def test_each_sample_and_its_class(self):
        for blocks, label, _ in SKUS:
            self.assertEqual(layout.capacity_of(blocks), label, blocks)
            self.assertEqual(layout.capacity_measured(blocks), blocks in layout.MEASURED, blocks)
        self.assertEqual(sorted(layout.MEASURED), [64167936, 124552192, 257933312])      # the committed registry: 3 counts
        for blocks, label in OFF_NOMINAL:
            self.assertEqual(layout.capacity_class(blocks), (label, False), blocks)      # "another UFS part": a class member

    def test_band_edges(self):
        edges = [int(math.sqrt(a * b) * 10 ** 9) // B for a, b in ((64, 128), (128, 256), (256, 512), (512, 1024), (1024, 2048))]
        self.assertEqual([low for _, low, _ in layout.BANDS], edges)                     # the geometric mean of neighbours
        self.assertEqual(edges[0], 22097086)
        self.assertEqual([label for label, _, _ in layout.BANDS], ['128GB', '256GB', '512GB', '1TB', '2TB'])
        self.assertEqual(layout.BANDS[-1][2], 1 << 32)                                    # the driver's READ(10) ceiling
        for i, (label, low, high) in enumerate(layout.BANDS):
            self.assertEqual(layout.capacity_of(low), label)
            self.assertEqual(layout.capacity_of(high - 1), label)
            if i:
                self.assertEqual(layout.capacity_of(low - 1), layout.BANDS[i - 1][0], 'edge %d: one block below' % i)
        # refusal only below the 128 GB band and at / above the ceiling
        self.assertEqual(layout.capacity_class(22097085), (None, False))
        self.assertEqual(layout.capacity_class(1 << 32), (None, False))
        self.assertEqual(layout.capacity_class((1 << 32) - 1), ('2TB', False))


class DefaultPolicy(unittest.TestCase):
    """T2: the bootable triple-OS table per class from the live block count; T3: only names the driver accepts."""

    def test_invariants_on_every_block_count(self):
        for blocks in ALL_BLOCKS:
            spec = layout.default_spec(blocks)
            t = layout.triple_os(spec)
            self.assertEqual((t['policy'], t['capacity']), (spec['policy'], layout.capacity_of(blocks)), blocks)
            by = spans(t)
            self.assertEqual(by['userdata'][0], layout.USERDATA_FIRST, blocks)
            ends = sorted(by.values())
            for (_, last), (first, _) in zip(ends, ends[1:]):
                self.assertLess(last, first, blocks)                                      # no overlap
            self.assertLessEqual(ends[-1][1], t['last_usable'], blocks)                  # inside the usable range
            self.assertGreaterEqual(t['tail_blocks'], layout.TAIL_MIN, blocks)           # the tail is a floor
            for e in t['entries'][1:]:                                                    # 8 MiB-aligned
                self.assertEqual((e['first'] % layout.ALIGN, e['blocks'] % layout.ALIGN), (0, 0), (blocks, e['name']))
            md = next(e for e in t['entries'] if e['name'] == 'macos_data')
            self.assertEqual(t['data_store_lba'], md['last'] + 1 - layout.STORE_RESERVE - t['window_blocks'], blocks)
            self.assertEqual(t['store_bounds'][1], md['last'])
            self.assertEqual(layout.uninstallable_names(t), [], blocks)                  # T3
            self.assertTrue({e['name'] for e in t['entries']} <= set(layout.DRIVER_NAMES), blocks)

    def test_the_class_tables(self):
        # The numbers the design's own rule gives (REA-sku-storage-size §5): sizes in GiB in the fixed v3 order.
        cases = {
            32083968: ('full-disk-macos', (16, 2, 80, None), {'userdata': (3632128, 7826431), 'esp': (7827456, 8351743),
                                                               'macos_data': (8351744, 31557631)}, 10323327),
            64167936: ('triple-os', (32, 2, 128, 32), {'userdata': (3632128, 12020735), 'esp': (12021760, 12546047),
                                                        'macos_data': (12546048, 46366719), 'linux_rootfs': (46366720, 54755327),
                                                        'shared_data': (54755328, 63641599)}, 12549119),
            124552192: ('triple-os', (64, 2, 128, 128), {'userdata': (3632128, 20409343), 'esp': (20410368, 20934655),
                                                          'macos_data': (20934656, 54755327), 'linux_rootfs': (54755328, 88309759),
                                                          'shared_data': (88309760, 124026879)}, 20937727),
            257933312: ('triple-os', (128, 2, 512, 128), {'userdata': (3632128, 37186559), 'esp': (37187584, 37711871),
                                                           'macos_data': (37711872, 172197887), 'linux_rootfs': (172197888, 205752319),
                                                           'shared_data': (205752320, 257406975)}, 37713919),
        }
        for blocks, (policy, sizes, want, dsl) in cases.items():
            spec = layout.default_spec(blocks)
            t = layout.triple_os(spec)
            self.assertEqual((spec['policy'], tuple(spec.get(k) for k in ('userdata_gib', 'esp_gib', 'pool_gib', 'linux_rootfs_gib'))),
                             (policy, sizes), blocks)
            self.assertEqual(spans(t), want, blocks)
            self.assertEqual(t['data_store_lba'], dsl, blocks)
            self.assertEqual((t['esp_blocks'], t['esp_first']), (524288, want['esp'][0]), blocks)   # 2 GiB on every class

    def test_128gb_refuses_clearly_when_the_minimums_do_not_fit(self):
        # Android + macOS only: the macOS minimum is a 16 GiB Data pool; the pool takes 8 GiB steps, macos_data the rest.
        spec = layout.default_spec(32083968)
        self.assertGreaterEqual(spec['pool_gib'], layout.SEED_GIB_MIN)
        with self.assertRaises(ValueError) as cm:
            layout.triple_os({**spec, 'pool_gib': 512})
        self.assertIn('full-disk-macos minimums do not fit', str(cm.exception))
        for bad in ({**spec, 'linux_rootfs_gib': 32}, {**spec, 'reserved_tail_blocks': 524288}):
            with self.assertRaises(ValueError, msg=bad):
                layout.triple_os(bad)                        # full-disk-macos has no Linux, no shared_data, no tail key

    def test_windows_reservation_and_the_explicit_tail(self):
        # a Windows tail is taken out first, in whole GiB; the 1 TB class then keeps a 256 GiB pool beside a 128 GiB Linux
        spec = layout.default_spec(257933312, windows_gib=199)
        self.assertEqual((spec['pool_gib'], spec['linux_rootfs_gib'], spec['reserved_tail_blocks']), (256, 128, 199 * layout.GIB))
        t = layout.triple_os(spec)
        self.assertGreaterEqual(t['tail_blocks'], 199 * layout.GIB)
        self.assertLess(t['tail_blocks'], 199 * layout.GIB + layout.ALIGN)
        self.assertEqual(spans(t)['macos_data'], (37711872, 105086975))               # the reference unit's own pool span
        # windows_gib is another spelling of the same tail inside a spec
        self.assertEqual(spans(layout.triple_os({**spec, 'windows_gib': 199, 'reserved_tail_blocks': None})), spans(t))
        for bad in (1, -1, True):
            with self.assertRaises(ValueError, msg=bad):
                layout.default_spec(257933312, windows_gib=bad)
        with self.assertRaises(ValueError) as cm:
            layout.default_spec(64167936, windows_gib=240)
        self.assertIn('nothing is left for a pool', str(cm.exception))

    def test_the_reference_unit_keeps_its_own_table(self):
        # The committed 1 TB template builds exactly what it always built (installed on the unit) — the default policy is
        # for units WITHOUT a profile. With the same 199 GiB Windows reservation the default differs from the template only
        # in shared_data / the tail: the template's tail (52,180,987 blocks) is the size-rule leftover, not a whole number
        # of GiB, so the whole-GiB default leaves shared_data 12,288 blocks (48 MiB) longer and the tail as much shorter.
        want = layout.triple_os(TEMPLATE['layout_spec'])
        self.assertEqual(spans(want), {'userdata': (3632128, 37186559), 'esp': (37187584, 37711871),
                                       'macos_data': (37711872, 105086975), 'linux_rootfs': (105086976, 138641407),
                                       'shared_data': (138641408, 205752319)})
        self.assertEqual((want['data_store_lba'], want['tail_blocks']), (37713919, 52180987))
        d = layout.triple_os(layout.default_spec(257933312, windows_gib=199))
        self.assertEqual({k: v for k, v in spans(d).items() if k != 'shared_data'},
                         {k: v for k, v in spans(want).items() if k != 'shared_data'})
        self.assertEqual(spans(d)['shared_data'][1] - spans(want)['shared_data'][1], 12288)    # 48 MiB
        self.assertEqual(want['tail_blocks'] - d['tail_blocks'], 12288)

    def test_the_size_rule_is_not_installable(self):
        # T3: the test twin of RootLayout.h — the store partition names are parsed from the header, so the two cannot drift.
        header = (HERE.parents[1] / 'package/NativeUfs/RootLayout.h').read_text()
        found = re.search(r'kStorePartitionNames\[\]\s*=\s*\{([^}]*)\}', header)
        self.assertIsNotNone(found, 'RootLayout.h: kStorePartitionNames moved')
        self.assertEqual(tuple(re.findall(r'"([a-z_]+)"', found.group(1))), layout.DRIVER_STORE_PARTS)
        self.assertEqual(layout.uninstallable_names(layout.table(257933312)),
                         ['linux_area', 'macos_root_a', 'macos_root_b', 'macos_store'])
        for blocks in ALL_BLOCKS:
            self.assertTrue(layout.uninstallable_names(layout.table(blocks)), blocks)   # never a default, never installable


class SyntheticStockGpt(unittest.TestCase):
    """T4 / T5: the GPT builder from each synthetic stock table, with each unit's own pins."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def stock_dir(self, blocks, seed='unit-a', stock=STOCK):
        head0, tail0 = synthetic_stock(blocks, seed, stock)
        d = self.root / f'{seed}-{blocks}-{len(stock)}-{stock[32][3] if len(stock) > 32 else 0}'
        d.mkdir()
        (d / builder.STOCK_HEAD).write_bytes(head0)
        (d / builder.STOCK_TAIL).write_bytes(tail0)
        return d, pins_of(head0, tail0)

    def build(self, d, pins, table):
        head0, tail0, h1, entries, blocks, first, last = builder.read_stock(d, pins)
        return blocks, builder.build_tables(head0, tail0, h1, entries, blocks, first, last, {}, table)

    def assert_only_the_plan_changed(self, head0, tail0, head, tail):
        """Every byte that differs from the stock bins is userdata's EndingLBA (entry index 33), an appended entry, or one
        of the two CRCs of either copy: nothing outside the allowed plan is ever written."""
        for copy, old, new, eoff, hoff in (('primary', head0, head, 2 * B, B), ('backup', tail0, tail, B, 5 * B)):
            for off in (i for i in range(len(new)) if new[i] != old[i]):
                if eoff <= off < eoff + 64 * ENTRY:
                    index, inner = divmod(off - eoff, ENTRY)
                    self.assertGreaterEqual(index, 33, (copy, off))
                    if index == 33:
                        self.assertTrue(40 <= inner < 48, (copy, off))         # userdata keeps every byte but its end
                else:
                    self.assertIn(off - hoff, (16, 17, 18, 19, 88, 89, 90, 91), (copy, off))

    def test_every_sku_builds_and_parses_back(self):
        for blocks in ALL_BLOCKS:
            with self.subTest(blocks=blocks):
                d, pins = self.stock_dir(blocks)
                table = layout.triple_os(layout.default_spec(blocks))
                n, (head, tail, old, new, new_parts, t, ecrc, lines) = self.build(d, pins, table)
                head0, tail0 = (d / builder.STOCK_HEAD).read_bytes(), (d / builder.STOCK_TAIL).read_bytes()
                self.assertEqual(n, blocks)
                self.assert_only_the_plan_changed(head0, tail0, head, tail)
                self.assertEqual(head[2 * B:2 * B + 33 * ENTRY], head0[2 * B:2 * B + 33 * ENTRY])   # entries 1-33 as they were
                for blob, hoff, eoff, my, alt, elba in ((head, B, 2 * B, 1, blocks - 1, 2),
                                                        (tail, 5 * B, B, blocks - 1, 1, blocks - 5)):
                    h = builder.header(blob[hoff:hoff + B])                                          # parses back
                    self.assertEqual(builder.header_crc(blob[hoff:hoff + B], 92), h['header_crc32'])
                    self.assertEqual(zlib.crc32(blob[eoff:eoff + 64 * ENTRY]) & 0xffffffff, h['entries_crc32'])
                    self.assertEqual((h['my_lba'], h['alternate_lba'], h['entries_lba']), (my, alt, elba))
                self.assertEqual(builder.entries_of(tail[B:5 * B], 64), new)                          # both copies agree
                self.assertEqual([(p['name'], p['first'], p['last']) for p in new_parts],
                                 [(e['name'], e['first'], e['last']) for e in table['entries'][1:]])
                plan = {(e['name'], e['first'], e['last']) for e in table['entries']}
                for e in new:                                       # userdata and exactly the plan's entries, nothing else
                    self.assertTrue(e['number'] <= 33 or (e['name'], e['first_lba'], e['last_lba']) in plan, e)
                self.assertEqual((new[33]['name'], new[33]['first_lba'], new[33]['last_lba']),
                                 ('userdata', 3632128, table['entries'][0]['last']))

    def test_a_second_unit_of_the_same_class_builds_with_its_own_pins(self):
        # the old module-wide pins accepted ONE tablet: a second 1 TB unit (another disk GUID) was refused
        a, pins_a = self.stock_dir(257933312, 'unit-a')
        b, pins_b = self.stock_dir(257933312, 'unit-b')
        self.assertNotEqual(pins_a, pins_b)
        table = layout.triple_os(layout.default_spec(257933312))
        guids = []
        for d, pins, other in ((a, pins_a, pins_b), (b, pins_b, pins_a)):
            _, (head, tail, *_rest) = self.build(d, pins, table)
            guids.append(builder.header(head[B:2 * B])['disk_guid'])
            for wrong in (other, None):                             # another unit's pins, or none at all
                with self.assertRaises(SystemExit, msg=wrong):
                    builder.read_stock(d, wrong)
        self.assertNotEqual(*guids)
        # the same through a profile: its stock_gpt pins are the layout's, and the CLI refuses another unit's bins
        profile = self.root / 'unit-b.json'
        profile.write_text(json.dumps({'layout_kind': layout.TRIPLE_OS_MARKER, 'serial': '',
                                       'layout_spec': layout.default_spec(257933312), 'layout': json.loads(json.dumps(table)),
                                       'stock_gpt': dict(zip(('head_sha256', 'tail_sha256'), pins_b))}))
        self.assertEqual(unit_profile.profile_of(profile).gpt_old_pins, pins_b)
        r = subprocess.run([sys.executable, '-B', str(HERE / 'build-gpt-pad2.py'), '--backup-dir', str(a), '--profile',
                            str(profile), '--out', str(self.root / 'out')], capture_output=True, text=True, timeout=120)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('not this unit\'s stock table', r.stderr)
        self.assertFalse((self.root / 'out').exists())

    def test_another_stock_prefix_refuses_naming_the_entry(self):
        last = 257933312 - 6
        variants = {
            'entry index 32 is not super ending at 3632127': tuple(
                (n, name, first, 3632126 if name == 'super' else last_, g, a) for n, name, first, last_, g, a in STOCK),
            'entry index 33 is not userdata 3632128-': tuple(
                (n, name, 3632129 if name == 'userdata' else first, last_, g, a) for n, name, first, last_, g, a in STOCK),
            '35 stock entries used': tuple(
                (n, name, first, last - 2052 if name == 'userdata' else last_, g, a) for n, name, first, last_, g, a in STOCK)
            + ((35, 'extra', last - 2051, last, STOCK[0][4], 0),),
        }
        table = layout.triple_os(layout.default_spec(257933312))
        for message, stock in variants.items():
            with self.subTest(message=message):
                d, pins = self.stock_dir(257933312, 'unit-a', stock)
                with self.assertRaises(SystemExit) as cm:
                    self.build(d, pins, table)
                self.assertIn(message, str(cm.exception))


class UnitProfile(unittest.TestCase):
    """T8: a profile of any class round-trips; an unknown serial is refused by path; pad1's kind is untouched."""

    def test_profiles_of_every_class_round_trip(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            for blocks, label, policy in SKUS:
                spec = layout.default_spec(blocks)
                out = root / f'{label}.json'
                r = subprocess.run([sys.executable, '-B', str(HERE / 'layout_pad2.py'), '--blocks', str(blocks),
                                    '--json', str(out)], capture_output=True, text=True, timeout=120)
                self.assertEqual(r.returncode, 0, r.stderr)
                p = json.loads(out.read_text())
                self.assertEqual((p['layout_kind'], p['serial'], p['layout_spec']), (layout.TRIPLE_OS_MARKER, '', spec))
                self.assertNotIn('stock_gpt', p)                    # the pins are recorded later, from the unit's own backup
                ul = unit_profile.profile_of(out)
                want = layout.triple_os(spec)
                self.assertEqual((ul.lun0_blocks, ul.esp_first, ul.esp_blocks, ul.data_store_lba, ul.installable),
                                 (blocks, want['esp_first'], want['esp_blocks'], want['data_store_lba'], (True, [])), label)
                self.assertEqual(ul.root_parts, ('linux_rootfs',) if policy == 'triple-os' else (), label)
            ruled = root / 'ruled.json'
            r = subprocess.run([sys.executable, '-B', str(HERE / 'layout_pad2.py'), '--blocks', '64167936',
                                '--policy', 'size-rule', '--json', str(ruled)], capture_output=True, text=True, timeout=120)
            self.assertIn('NOT INSTALLABLE', r.stdout)
            self.assertIs(json.loads(ruled.read_text())['installable'], False)

    def test_an_unknown_serial_is_refused_and_pad1_stays_pad1(self):
        with tempfile.TemporaryDirectory() as td:
            saved = unit_profile.PROFILES_DIR
            try:
                unit_profile.PROFILES_DIR = Path(td)
                with self.assertRaises(ValueError) as cm:
                    unit_profile.resolve(None, 'nosuchunit')
                self.assertIn(str(Path(td) / 'nosuchunit.json'), str(cm.exception))
                pad1, source = unit_profile.resolve(None, None)
                self.assertEqual((pad1.kind, pad1.esp_first, pad1.esp_blocks, pad1.lun0_blocks),
                                 ('pad1', common.ESP_FIRST, common.ESP_BLOCKS, common.LUN0_BLOCKS))   # the pad1 kind, untouched
                self.assertEqual(pad1.gpt_old_pins, (common.GPT_PRIMARY_SHA256, common.GPT_BACKUP_SHA256))
            finally:
                unit_profile.PROFILES_DIR = saved

    def test_a_profile_is_never_taken_for_another_unit(self):
        """A profile's ESP LBA and Data span are one unit's: when a unit is named (its out/profiles/<serial>.json, or
        --profile with --serial) the profile's own nonempty serial must be it. Unit A's slot holding unit B's profile of
        another storage class, and a completed template that names no serial, are refused; a size-rule profile the same."""
        def profile(serial, blocks):
            spec = layout.default_spec(blocks)
            return {'layout_kind': layout.TRIPLE_OS_MARKER, 'serial': serial, 'layout_spec': spec,
                    'layout': json.loads(json.dumps(layout.triple_os(spec)))}
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            saved = unit_profile.PROFILES_DIR
            try:
                unit_profile.PROFILES_DIR = root
                b = profile('bbbb0002', 257933312)                        # the 1 TB unit's
                files = {'aaaa0001.json': b,                              # the 128 GB unit's slot: another unit's profile
                         'bbbb0002.json': b,
                         'cccc0003.json': profile('', 64167936),          # a completed template names no serial
                         'dddd0004.json': {'layout_kind': unit_profile.MARKER, 'serial': 'bbbb0002',
                                           'layout': json.loads(json.dumps(layout.table(257933312)))}}
                for name, value in files.items():
                    (root / name).write_text(json.dumps(value))
                for serial, text in (('aaaa0001', 'the profile is unit bbbb0002\'s, not unit aaaa0001\'s'),
                                     ('cccc0003', 'the profile names no serial, so it cannot be taken for unit cccc0003'),
                                     ('dddd0004', 'the profile is unit bbbb0002\'s, not unit dddd0004\'s')):
                    with self.subTest(serial=serial), self.assertRaises(ValueError) as cm:
                        unit_profile.resolve(None, serial)
                    self.assertIn(text, str(cm.exception))
                foreign = root / 'aaaa0001.json'
                with self.assertRaises(ValueError) as cm:
                    unit_profile.resolve(foreign, 'aaaa0001')            # --profile with --serial is bound the same way
                self.assertIn('not unit aaaa0001\'s', str(cm.exception))
                # the unit's own profile is that unit's layout, whichever file names it; --profile alone is the operator's choice
                own, _ = unit_profile.resolve(None, 'bbbb0002')
                self.assertEqual((own.serial, own.esp_first, own.lun0_blocks), ('bbbb0002', 37187584, 257933312))
                self.assertEqual(unit_profile.resolve(foreign, 'bbbb0002')[0].esp_first, 37187584)
                self.assertEqual(unit_profile.resolve(foreign, None)[0].serial, 'bbbb0002')
            finally:
                unit_profile.PROFILES_DIR = saved


@unittest.skipUnless(os.environ.get('PIANO_PAD2_BUILT_GPT'), 'env PIANO_PAD2_BUILT_GPT: the 1 TB reference unit\'s built '
                     'new-primary.bin / new-backup.bin (never committed: a real unit\'s GUIDs)')
class ReferenceUnitRebuild(unittest.TestCase):
    def test_rebuild_is_byte_identical(self):
        """The reference unit's built tables are rebuilt from the stock shape they were built from (entries 1-33 as they are,
        userdata back to LastUsable, the appended entries zeroed, the CRCs of that): the reconstruction must hash to the
        template's own pins, and the builder's output must be those very bytes."""
        d = Path(os.environ['PIANO_PAD2_BUILT_GPT'])
        primary, backup = (d / 'new-primary.bin').read_bytes(), (d / 'new-backup.bin').read_bytes()
        self.assertEqual((len(primary), len(backup)), (6 * B, 5 * B))
        blocks = builder.header(primary[B:2 * B])['alternate_lba'] + 1
        self.assertEqual(blocks, TEMPLATE['layout_spec']['lun0_blocks'])
        entries = bytearray(primary[2 * B:2 * B + 64 * ENTRY])
        struct.pack_into('<Q', entries, 33 * ENTRY + 40, blocks - 6)
        entries[34 * ENTRY:] = bytes(30 * ENTRY)
        ecrc = zlib.crc32(entries) & 0xffffffff

        def stock_copy(keep, entries_at, header_at):
            """A stock bin: the KEEPed blocks of a built one as they are (the MBR, the padding, a header block whose
            every field but its two CRCs is the stock one), the stock entries and the CRCs of those."""
            out = bytearray(6 * B)
            for offset, data in keep.items():
                out[offset:offset + len(data)] = data
            out[entries_at:entries_at + 64 * ENTRY] = entries
            struct.pack_into('<I', out, header_at + 88, ecrc)
            struct.pack_into('<I', out, header_at + 16, 0)
            struct.pack_into('<I', out, header_at + 16, zlib.crc32(out[header_at:header_at + 92]) & 0xffffffff)
            return bytes(out)

        # the tail bin's first block is userdata's last stock block, which no built file holds: zeros (the builder only
        # checks that it is left alone, and the consumers' tail pin covers the LAST 5 LBAs only)
        head0 = stock_copy({0: primary[:B], B: primary[B:2 * B], 4 * B: primary[4 * B:]}, 2 * B, B)
        tail0 = stock_copy({3 * B: backup[2 * B:]}, B, 5 * B)
        self.assertEqual(pins_of(head0, tail0), TEMPLATE_PINS)     # the reconstruction IS the unit's pinned stock shape
        want = layout.triple_os(TEMPLATE['layout_spec'])
        self.assertEqual({(e['name'], e['first_lba'], e['last_lba']) for e in builder.entries_of(primary[2 * B:4 * B], 64)
                         if e['number'] >= 34}, {(e['name'], e['first'], e['last']) for e in want['entries']})
        head, tail, *_rest = builder.build_tables(head0, tail0, builder.header(head0[B:2 * B]), head0[2 * B:4 * B], blocks,
                                                  6, blocks - 6, {}, want)
        self.assertEqual(head, primary)
        self.assertEqual(tail[B:], backup)


if __name__ == '__main__':
    unittest.main(verbosity=1)
