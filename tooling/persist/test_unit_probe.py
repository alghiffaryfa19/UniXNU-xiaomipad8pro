#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only tests for the live-unit probe (tooling/persist/unit_probe.py, op2 study §4 #2): the two
real single-pool shapes (the pad1 512 GiB post-cutover unit whose ESP has lived at LBA 90139648 since the
A2 pool move — the very case common.ESP_FIRST's 71527424 pin is stale for — and the pad2 1 TB triple-os
unit), the pad2 size-rule phase-a shape, a stock unit, every safety refusal (Android-prefix collision,
overlap, misaligned or undersized ESP, disagreement between fastboot and the map), the DRAM-map and panel
normalizers, deterministic JSON round trips, and --check-plan against a plan built for another unit's
numbers. All serials in the fixtures are synthetic (deadbeef, cafe0001); a real serial never enters this
repository. Nothing here touches a device or runs fastboot/tablet.sh: the fixtures are the saved outputs
those tools print."""
import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

D = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402
import unit_probe as up  # noqa: E402

spec = importlib.util.spec_from_file_location('layout_pad2', Path(__file__).with_name('layout_pad2.py'))
lp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lp)
B = common.LBA

# --- fixtures ----------------------------------------------------------------=================================================
# pad1 512 GiB single-pool, post-cutover (the installed daily): ESP sda37 at LBA 90139648 (the A2 pool
# move's -H), macos_data sda36 holding the bound store whose end-derived window lands at the documented
# data-store-lba 90734586 for the 128 GiB seed, linux_rootfs sda35 at the original install's LBAs.
PAD1_MAP = '\n'.join([
    'lun0=sda',
    'lun0_block_size=4096',
    'lun0_bytes=510165778432',           # 124552192 x 4096 (common.LUN0_BLOCKS)
    'mounted=0',
    'boot_a=sde6 94371840 196608',       # LUN 4 triplet: probed across disks, recorded, never judged
    'boot_b=sde7 94568448 196608',
    'vendor_boot_a=sde23 157286400 131072',
    'init_boot_a=sde28 234881024 131072',
    'userdata=sda34 29057024 397430400',           # 3632128..56060927 (200 GiB, stock start kept)
    'linux_rootfs=sda35 448487424 125829120',      # 56060928..71789567
    'macos_data=sda36 723214336 273203160',        # 90401792..124552186 (the ONE pool; store 90734586)
    'esp=sda37 721117184 2097152',                 # 90139648..90401791 (1 GiB, 4 MiB-aligned start)
    'linux_data=none', 'macos_root=none', 'macos_root_a=none', 'macos_root_b=none',
    'macos_store=none', 'linux_area=none', 'shared_data=none',
]) + '\n'
PAD1_FASTBOOT = ('(bootloader) serialno: cafe0001\n(bootloader) product: piano\n(bootloader) unlocked: yes\n'
                 '(bootloader) current-slot: a\n(bootloader) slot-unbootable:a: no\n'
                 '(bootloader) logical-block-size: 0x1000\n'
                 '(bootloader) partition-size:userdata: 0x2f609d0000\n')   # 397430400 x 512
PAD1_IOMEM = ('00040000-000cffff : privileged region\n'
              '80000000-bfffffff : System RAM\n'
              '  a5600000-a5f0ffff : reserved\n'
              '  85900000-85feffff : qcom,reserved\n'
              '9000000000-93bfffffff : System RAM\n'
              '  9000000000-90003fffff : kernel data\n'
              'b00000000-b00ffffff : qi,mmio\n')            # MMIO between the banks: ignored
PAD1_BANKS = [[0x80000000, 0xc0000000], [0x9000000000, 0x93c0000000]]  # 1 GiB + 15 GiB = the 16 GiB class
PAD2_BLOCKS = 257933312                                  # 1 TB (a measured count, layout_pad2.MEASURED)
PAD2_TRIPLE_OS_SPEC = {'lun0_blocks': PAD2_BLOCKS, 'userdata_gib': 128, 'esp_gib': 2, 'pool_gib': 256,
                       'linux_rootfs_gib': 128, 'reserved_tail_blocks': 52180987}


def pad2_triple_os_map():
    """The 1 TB single-pool unit as installed from PAD2_TRIPLE_OS_SPEC (LAYOUT.md Layout v3): esp #35,
    macos_data #36, linux_rootfs #37, shared_data #38 (the reserved tail is what remains above #38)."""
    t = lp.triple_os(PAD2_TRIPLE_OS_SPEC)
    rows = ['lun0=sda', 'lun0_block_size=4096', f'lun0_bytes={PAD2_BLOCKS * B}', 'mounted=0',
            'boot_a=sde6 94371840 196608']
    numbers = {'userdata': 34, 'esp': 35, 'macos_data': 36, 'linux_rootfs': 37, 'shared_data': 38}
    for name in ('userdata', 'esp', 'macos_data', 'linux_rootfs', 'shared_data'):
        e = next(e for e in t['entries'] if e['name'] == name)
        rows.append(f'{name}=sda{numbers[name]} {e["first"] * 8} {e["blocks"] * 8}')
    for name in ('linux_data', 'macos_root', 'macos_root_a', 'macos_root_b', 'macos_store', 'linux_area'):
        rows.append(f'{name}=none')
    return '\n'.join(rows) + '\n', t


def phase_a_map(blocks):
    """A pad2 size-rule unit's map, generated from the rule itself: the probe must reproduce the rule's
    table and call the unit phase-a without any seed flag (the rule knows the seed)."""
    t = lp.table(blocks)
    rows = ['lun0=sda', 'lun0_block_size=4096', f'lun0_bytes={blocks * B}', 'mounted=0',
            'boot_a=sde6 94371840 196608']
    for e in t['entries']:
        rows.append(f'{e["name"]}=sda{e["number"]} {e["first"] * 8} {e["blocks"] * 8}')
    for name in ('linux_data', 'macos_root', 'macos_data', 'shared_data'):
        if name not in {e['name'] for e in t['entries']}:
            rows.append(f'{name}=none')
    return '\n'.join(rows) + '\n', t


def stock_map(blocks=124552192):
    user_last = blocks - 6
    return '\n'.join(['lun0=sda', 'lun0_block_size=4096', f'lun0_bytes={blocks * B}', 'mounted=0',
                      'boot_a=sde6 94371840 196608', f'userdata=sda34 29057024 {(user_last - 3632128 + 1) * 8}',
                      'linux_rootfs=none', 'linux_data=none', 'macos_root=none', 'macos_data=none',
                      'macos_root_a=none', 'macos_root_b=none', 'macos_store=none', 'linux_area=none',
                      'esp=none', 'shared_data=none']) + '\n'


def probe_of(map_text, **extra):
    probe = {'serial': 'deadbeef', 'map': map_text, 'panel': {'vendor': 'BOE', 'panel_id': '0x12'}}
    probe.update(extra)
    return up.build_profile('json', probe, lp)


def refused(map_text, **extra):
    try:
        probe_of(map_text, **extra)
    except up.Refused as exc:
        return str(exc)
    raise AssertionError('expected a refusal')


def to512(first_lba, blocks):
    return f'{first_lba * 8} {blocks * 8}'


def swap_line(map_text, name, first_lba, blocks):
    lines = [f'{name}=sda37 {to512(first_lba, blocks)}' if line.split('=')[0] == name else line
             for line in map_text.splitlines()]
    return '\n'.join(lines) + '\n'


# --- the installed units ----------------------------------------------------------------------------------------------------------------
class TestPad1CutoverMap(unittest.TestCase):
    """The 512 GiB post-cutover unit: the probe must report the LIVE ESP at LBA 90139648 and derive the
    store window at the documented pad1 data-store-lba 90734586 — never common.ESP_FIRST's stale 71527424."""

    def test_overrides_are_the_live_numbers(self):
        p = probe_of(PAD1_MAP, seed_gib=128)
        self.assertEqual(p['layout_kind'], 'single-pool')
        ov = p['overrides']
        self.assertEqual(ov['esp_first'], 90139648)
        self.assertEqual(ov['esp_blocks'], 262144)
        self.assertEqual(ov['esp_number'], 37)
        self.assertEqual(ov['esp_node'], 'sda37')
        self.assertEqual(ov['lun0_blocks'], 124552192)
        self.assertEqual(p['partitions']['esp'], {'node': 'sda37', 'number': 37, 'first_lba': 90139648,
                                                  'last_lba': 90401791, 'blocks': 262144,
                                                  'bytes': 262144 * 4096})
        self.assertEqual(p['partitions']['macos_data']['node'], 'sda36')
        self.assertEqual(p['partitions']['macos_data']['first_lba'], 90401792)
        self.assertEqual(p['lun0']['bytes'], 510165778432)
        self.assertEqual(p['lun0']['capacity_class'], '512GB')

    def test_store_window_is_the_documented_pad1_place(self):
        p = probe_of(PAD1_MAP, seed_gib=128)
        ov = p['overrides']
        self.assertEqual(ov['data_store_lba'], 90734586)
        self.assertEqual(ov['store_bounds'], [90734586, 124290042])
        self.assertEqual(ov['window_blocks'], 33555457)
        self.assertEqual(ov['pool_partition'], 'macos_data')
        self.assertEqual((ov['pool_first'], ov['pool_last']), (90401792, 124552186))
        self.assertEqual(ov['seed_gib'], 128)

    def test_the_stale_pin_is_named_not_used(self):
        p = probe_of(PAD1_MAP, seed_gib=128)
        self.assertNotEqual(p['overrides']['esp_first'], common.ESP_FIRST)
        self.assertTrue(any('stale' in i and '90139648' in i for i in p['issues']))
        self.assertTrue(p['notes'])

    def test_other_luns_are_recorded_not_judged(self):
        p = probe_of(PAD1_MAP, seed_gib=128)
        self.assertEqual(p['boot_partitions'], {'boot_a': 'sde6', 'boot_b': 'sde7',
                                                'vendor_boot_a': 'sde23', 'init_boot_a': 'sde28'})
        self.assertNotIn('boot_a', p['partitions'])

    def test_full_probe_sections(self):
        p = up.build_profile('json', {'serial': 'cafe0001', 'map': PAD1_MAP, 'fastboot': PAD1_FASTBOOT,
                                      'dram': {'iomem_text': PAD1_IOMEM},
                                      'panel': {'vendor': 'BOE', 'panel_id': '0x12'}, 'seed_gib': 128}, lp)
        self.assertEqual(p['serial'], 'cafe0001')
        self.assertEqual(p['ram_class_gib'], 16)
        self.assertEqual(p['dram']['banks'], PAD1_BANKS)
        self.assertEqual(p['dram']['carved_out'],
                         [[0x85900000, 0x85ff0000], [0xa5600000, 0xa5f10000], [0x9000000000, 0x9000400000]])
        self.assertEqual(p['panel'], {'vendor': 'BOE', 'panel_id': '0x12'})
        self.assertEqual(p['dram']['source'], 'iomem')
        self.assertIsNone(p['ram_profile'], 'these synthetic banks show no hole-free run from 0x8c0000000: no SKU is read')

    def test_ram_profile_from_the_units_own_memory_ranges(self):
        """The RAM SKU (tooling/adt/ram_profiles.py) is the end of the /memory range that holds 0x8c0000000: the two fields
        every consumer reads (ram_profile, ram_run_top). A top no row describes, or a class that disagrees with it, is no
        profile and an issue; without a dram section both stay None."""
        low = [0x80000000, 0x40000000, 0x880000000, 0x2f6fd000, 0x8b0000000, 0x5500000, 0x8b5700000, 0x1e00000]
        for gib, run, name in ((16, 0x340000000, '16g'), (12, 0x240000000, '12g'), (8, 0x140000000, '8g')):
            with self.subTest(sku=name):
                p = probe_of(stock_map(), dram={'dt_reg': [hex(x) for x in low + [0x8c0000000, run]]})
                self.assertEqual((p['ram_profile'], p['ram_run_top'], p['ram_class_gib']), (name, 0x8c0000000 + run, gib))
                self.assertFalse([i for i in p['issues'] if 'RAM profile' in i or 'DDR run top' in i])
        # ABL's /memory splits the run where the DDR regions meet (the 16 GB unit's: 5120 MiB then 8192 MiB): still one run.
        p = probe_of(stock_map(), dram={'dt_reg': [hex(x) for x in low + [0x8c0000000, 0x140000000, 0xa00000000, 0x200000000]]})
        self.assertEqual((p['ram_profile'], p['ram_run_top']), ('16g', 0xc00000000))
        p = probe_of(stock_map(), dram={'dt_reg': [hex(x) for x in low + [0x8c0000000, 0x1c0000000]]})   # ends at 0xa80000000
        self.assertIsNone(p['ram_profile'])
        self.assertEqual(p['ram_run_top'], 0xa80000000)
        self.assertTrue(any('DDR run top 0xa80000000: no RAM profile' in i for i in p['issues']))
        p = probe_of(stock_map(), dram={'dt_reg': [hex(x) for x in low + [0x8c0000000, 0x240000000, 0x1000000000, 0x300000000]]})   # and 12 GiB elsewhere: the 24 GB class
        self.assertIsNone(p['ram_profile'], 'a 12 GB top whose banks add up to the 24 GB class: the views disagree')
        self.assertTrue(any('disagree' in i for i in p['issues']))
        p = probe_of(stock_map())
        self.assertEqual((p['ram_profile'], p['ram_run_top']), (None, None))


class TestPad2TripleOsMap(unittest.TestCase):
    """The 1 TB single-pool unit: esp #35 / macos_data #36 / linux_rootfs #37 / shared_data #38, verified
    exactly against its layout_spec, whose seed fills the store overrides."""

    def test_kind_and_overrides(self):
        text, t = pad2_triple_os_map()
        p = probe_of(text, layout_spec=PAD2_TRIPLE_OS_SPEC)
        self.assertEqual(p['layout_kind'], 'single-pool')
        ov = p['overrides']
        self.assertEqual(ov['esp_first'], t['esp_first'])
        self.assertEqual(ov['esp_blocks'], 524288)
        self.assertEqual(ov['esp_number'], 35)
        self.assertEqual(ov['pool_partition'], 'macos_data')
        self.assertEqual((ov['pool_first'], ov['pool_last']), (37711872, 105086975))
        self.assertEqual(ov['data_store_lba'], t['data_store_lba'])
        self.assertEqual(ov['store_bounds'], list(t['store_bounds']))
        self.assertEqual(ov['seed_gib'], 256)
        self.assertEqual(ov['window_blocks'], t['window_blocks'])
        self.assertEqual(p['lun0']['blocks'], PAD2_BLOCKS)
        self.assertEqual(p['lun0']['capacity_class'], '1TB')
        self.assertNotIn('data_store_lba', ' '.join(p['issues']))   # the spec knows it: no unknown-seed issue

    def test_spec_mismatch_refuses(self):
        text, _ = pad2_triple_os_map()
        spec = dict(PAD2_TRIPLE_OS_SPEC, esp_gib=4)   # the unit moved its ESP; the spec says 2 GiB
        with self.assertRaises(up.Refused) as cm:
            probe_of(text, layout_spec=spec)
        self.assertIn('not what this layout_spec builds', str(cm.exception))

    def test_unknown_seed_stays_null_and_says_so(self):
        text, _ = pad2_triple_os_map()
        p = probe_of(text)
        self.assertIsNone(p['overrides']['data_store_lba'])
        self.assertTrue(any('seed is unknown' in i for i in p['issues']))


class TestPhaseASizeRule(unittest.TestCase):
    """A pad2 size-rule unit: the probe reproduces the rule's table for the capacity and names the kind
    phase-a with the rule's own seed and store numbers — no seed flag needed."""

    def test_every_capacity_class(self):
        # The measured counts, the 128 GB estimate, off-nominal counts of other UFS parts and the driver's ceiling: a class
        # is a band over the live block count (2026-12-07 storage-SKU design D1), never an exact allowlist.
        for blocks in (*sorted(lp.MEASURED), 32083968, 64000000, 125100000, 250000000, (1 << 32) - 8):
            text, t = phase_a_map(blocks)
            p = probe_of(text)
            self.assertEqual(p['layout_kind'], 'phase-a', blocks)
            ov = p['overrides']
            self.assertEqual(ov['esp_first'], t['esp_first'])
            self.assertEqual(ov['data_store_lba'], t['data_store_lba'])
            self.assertEqual(ov['store_bounds'], list(t['store_bounds']))
            self.assertEqual(ov['seed_gib'], t['seed_gib'])
            self.assertEqual(ov['capacity_class'], lp.capacity_of(blocks))
            self.assertEqual(p['lun0']['capacity_class'], lp.capacity_of(blocks))
            # an unmeasured count inside a band is a note, never a refusal
            self.assertEqual(any('not a measured count' in issue for issue in p['issues']), not lp.capacity_measured(blocks),
                             blocks)

    def test_shifted_table_refuses(self):
        text, t = phase_a_map(PAD2_BLOCKS)
        shifted = swap_line(text, 'esp', t['esp_first'] + 2048, 524288)
        with self.assertRaises(up.Refused) as cm:
            probe_of(shifted)
        self.assertIn('size rule', str(cm.exception))


class TestStockUnit(unittest.TestCase):
    def test_stock_kind_and_null_overrides(self):
        p = probe_of(stock_map())
        self.assertEqual(p['layout_kind'], 'stock')
        ov = p['overrides']
        for key in ('esp_first', 'esp_blocks', 'pool_partition', 'data_store_lba'):
            self.assertIsNone(ov[key])
        self.assertEqual(p['partitions']['userdata']['last_lba'], 124552186)

    def test_no_probe_sections_become_issues_not_guesses(self):
        p = up.build_profile('json', {'serial': 'deadbeef', 'map': stock_map()}, lp)
        self.assertIsNone(p['panel'])
        self.assertTrue(any('panel vendor is unknown' in i for i in p['issues']))
        self.assertTrue(any('no dram section' in i for i in p['issues']))
        self.assertIsNone(p['ram_class_gib'])

    def test_truncated_userdata_is_neither_stock_nor_known(self):
        text = stock_map()
        user = [line for line in text.splitlines() if line.startswith('userdata=')][0]
        node, start, size = user.split('=')[1].split()
        text = text.replace(user, f'userdata={node} {start} {int(size) // 2}')
        with self.assertRaises(up.Refused):
            probe_of(text)

    def test_shifted_android_prefix_refused_even_when_stock(self):
        """The weekly-review P2 #16 regression: stock classification checked only userdata's end and geometry
        validation returned before its required start, so a stock map with userdata at LBA 4096 was accepted.
        Start, alignment and full extent are validated BEFORE the stock early return now."""
        text = stock_map()
        user = [line for line in text.splitlines() if line.startswith('userdata=')][0]
        shifted = text.replace(user, f'userdata=sda34 {4096 * 8} {(124552192 - 6 - 4096 + 1) * 8}')
        self.assertIn('not the stock 3632128', refused(shifted))
        misaligned = text.replace(user, f'userdata=sda34 {3632128 * 8 + 4} {(124552192 - 6 - 3632128) * 8}')
        self.assertIn('not whole 4 KiB LBAs', refused(misaligned))

    def test_stock_userdata_must_run_through_last_usable(self):
        """Direct validate_geometry check: a stock map whose userdata stops short of (or passes) the last
        usable LBA is refused even though its start is the stock one."""
        blocks = 124552192
        exact = ('sda34', 3632128 * 8, (blocks - 6 - 3632128 + 1) * 8)
        up.validate_geometry({'userdata': exact}, blocks, 'stock')                 # the true stock extent passes
        for size in ((blocks - 6 - 3632128) * 8, (blocks - 6 - 3632128 + 2) * 8):
            with self.assertRaises(up.Refused) as cm:
                up.validate_geometry({'userdata': ('sda34', 3632128 * 8, size)}, blocks, 'stock')
            self.assertIn('through the last usable LBA', str(cm.exception))


# --- the safety invariants ---------------------------------------------------------------------------------------------------------------
class TestSafetyRefusals(unittest.TestCase):
    """Every invariant the probe refuses on, each with the live pad1 map as the otherwise-healthy base."""

    def test_android_prefix_moved(self):
        # userdata no longer at the stock LBA 3632128: partitions #1..#33 are not verifiably untouched
        moved = swap_line(PAD1_MAP, 'userdata', 3632128 + 2048, 397430400 - 2048).replace(
            'userdata=sda37', 'userdata=sda34')
        self.assertIn('not verifiably untouched', refused(moved, seed_gib=128))

    def test_esp_below_one_gib(self):
        small = swap_line(PAD1_MAP, 'esp', 90139648 + 131072, 131072)   # still clear of macos_data
        self.assertIn('below the 1 GiB floor', refused(small, seed_gib=128))

    def test_esp_misaligned(self):
        odd = swap_line(PAD1_MAP, 'esp', 90139648 - 64, 262144)     # -64 LBAs: off the 4 MiB boundary
        self.assertIn('aligned', refused(odd, seed_gib=128))

    def test_esp_overlaps_the_pool(self):
        overlap = swap_line(PAD1_MAP, 'esp', 90401792 + 8, 262144)  # inside macos_data
        self.assertIn('overlaps esp', refused(overlap, seed_gib=128))

    def test_android_partition_collision(self):
        # an installed partition starting inside userdata (i.e. at/below its end, in the Android area)
        hit = swap_line(PAD1_MAP, 'esp', 3632128, 262144).replace('userdata=sda37', 'userdata=sda34')
        self.assertIn('inside userdata', refused(hit, seed_gib=128))

    def test_pool_past_last_usable(self):
        big = swap_line(PAD1_MAP, 'macos_data', 90401792, 124552186 - 90401792 + 1 + 2048)
        self.assertIn('outside the usable range', refused(big, seed_gib=128))

    def test_lun0_mounted(self):
        self.assertIn('mounted', refused(PAD1_MAP.replace('mounted=0', 'mounted=2'), seed_gib=128))

    def test_not_4k_native(self):
        self.assertIn('4096-byte native', refused(PAD1_MAP.replace('lun0_block_size=4096', 'lun0_block_size=512')))

    def test_seed_does_not_fit_the_pool(self):
        self.assertIn('does not fit', refused(PAD1_MAP, seed_gib=512))

    def test_fastboot_view_disagrees(self):
        bad = dict(serial='deadbeef', map=PAD1_MAP, seed_gib=128,
                   fastboot='(bootloader) partition-size:userdata: 0x10000000\n')
        with self.assertRaises(up.Refused) as cm:
            up.build_profile('json', bad, lp)
        self.assertIn('two views of this unit disagree', str(cm.exception))

    def test_fastboot_block_size_disagrees(self):
        bad = dict(serial='deadbeef', map=PAD1_MAP, seed_gib=128,
                   fastboot='(bootloader) logical-block-size: 0x800\n')
        with self.assertRaises(up.Refused) as cm:
            up.build_profile('json', bad, lp)
        self.assertIn('logical-block-size', str(cm.exception))

    def test_esp_without_pool_and_both_pools_refuse(self):
        esp_only = PAD1_MAP.replace('macos_data=sda36 723214336 273203160', 'macos_data=none')
        self.assertIn('without a pool partition', refused(esp_only, seed_gib=128))
        both = PAD1_MAP.replace('macos_store=none', 'macos_store=sda38 1472204288 1073741824')
        self.assertIn('ONE pool partition', refused(both, seed_gib=128))

    def test_non_hex_serial_refuses(self):
        with self.assertRaises(up.Refused):
            probe_of(PAD1_MAP, serial='unit-7', seed_gib=128)


# --- the DRAM and panel normalizers ------------------------------------------------------------------------------------------------------
class TestDramAndPanel(unittest.TestCase):
    def test_dt_reg_pairs(self):
        banks = up.dt_reg_pairs(['0x80000000', '0x40000000', '0x9000000000', '0x3c0000000'])
        self.assertEqual(banks, PAD1_BANKS)

    def test_carve_out_outside_a_bank_refuses(self):
        with self.assertRaises(up.Refused):
            up.normalize_dram({'banks': PAD1_BANKS, 'carved_out': [[0xf0000000, 0xf0001000]]})

    def test_bank_merge_dedupes(self):
        # overlapping/duplicate bank rows merge; a carve-out outside every bank is what refuses
        self.assertEqual(up.normalize_dram({'banks': PAD1_BANKS + [PAD1_BANKS[0]]})['banks'], PAD1_BANKS)

    def test_ram_class_tolerance(self):
        banks = [[0x80000000, 0xc0000000], [0x9000000000, 0xa300000000]]      # 1 + 76 = 77 GiB: no class
        self.assertIsNone(up.normalize_dram({'banks': banks})['ram_class_gib'])
        near = [[0x80000000, 0xc0000000], [0x9000000000, 0x9400000000]]       # 1 + 16 = 17 GiB: class 16
        self.assertEqual(up.normalize_dram({'banks': near})['ram_class_gib'], 16)

    def test_panel_normalization_and_issues(self):
        p = probe_of(PAD1_MAP, panel={'vendor': 'csot', 'panel_id': '0x9f'}, seed_gib=128)
        self.assertEqual(p['panel'], {'vendor': 'CSOT', 'panel_id': '0x9f'})
        odd = probe_of(PAD1_MAP, panel={'vendor': ' BOE '}, seed_gib=128)
        self.assertEqual(odd['panel']['vendor'], 'BOE')
        unknown = probe_of(PAD1_MAP, panel={'vendor': 'Sharp'}, seed_gib=128)
        self.assertTrue(any('SHARP' in i and 'never guessed' in i for i in unknown['issues']))
        cli = up.normalize_panel(None, 'csot', '0x1')
        self.assertEqual(cli, {'vendor': 'CSOT', 'panel_id': '0x1'})


# --- deterministic JSON, the CLI, and --check-plan ----------------------------------------------------------------------------------------
class TestRoundTripAndCli(unittest.TestCase):
    def test_deterministic_round_trip(self):
        text, _ = pad2_triple_os_map()
        p = probe_of(text, layout_spec=PAD2_TRIPLE_OS_SPEC,
                     dram={'banks': PAD1_BANKS, 'carved_out': [[0x85900000, 0x85ff0000]]})
        again = up.build_profile('json', json.loads(json.dumps(
            {'serial': 'deadbeef', 'map': text, 'layout_spec': PAD2_TRIPLE_OS_SPEC,
             'panel': {'vendor': 'BOE', 'panel_id': '0x12'},
             'dram': {'banks': PAD1_BANKS, 'carved_out': [[0x85900000, 0x85ff0000]]}})), lp)
        self.assertEqual(json.loads(json.dumps(p, sort_keys=True)), json.loads(json.dumps(again, sort_keys=True)))
        blob = json.dumps(p, sort_keys=True, indent=1) + '\n'
        self.assertEqual(json.loads(blob), p)

    def test_cli_map_file_and_refusal_exit_code(self):
        with tempfile.TemporaryDirectory() as tmp:
            map_file = Path(tmp) / 'map.txt'
            map_file.write_text(PAD1_MAP)
            r = subprocess.run([sys.executable, str(Path(__file__).with_name('unit_probe.py')),
                                '--from-map-file', str(map_file), '--serial', 'deadbeef',
                                '--seed-gib', '128', '--out', str(Path(tmp) / 'unit.json')],
                               capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stderr)
            unit = json.loads((Path(tmp) / 'unit.json').read_text())
            self.assertEqual(unit['overrides']['esp_first'], 90139648)
            bad = Path(tmp) / 'bad.txt'
            bad.write_text(PAD1_MAP.replace('mounted=0', 'mounted=1'))
            r2 = subprocess.run([sys.executable, str(Path(__file__).with_name('unit_probe.py')),
                                 '--from-map-file', str(bad)], capture_output=True, text=True, timeout=120)
            self.assertEqual(r2.returncode, 2)
            self.assertIn('REFUSED', r2.stderr)


class TestCheckPlan(unittest.TestCase):
    """--check-plan against a write-plan (write-plan-pad2.py's shape): this unit's own numbers pass, a
    plan built against the stale common.ESP_FIRST pin (or any other unit's numbers) refuses."""

    def plan_for(self, esp_first, esp_blocks, store_bounds, data_store_lba, extra_writes=None):
        writes = {'gpt': [{'file': 'new-backup.bin', 'first_lba': PAD2_BLOCKS - 5, 'blocks': 5},
                          {'file': 'new-primary.bin', 'first_lba': 0, 'blocks': 6}],
                  'store': [{'what': 'the pool pages', 'first_lba': data_store_lba, 'blocks': 4096}],
                  'esp': [{'what': 'the ESP image', 'first_lba': esp_first, 'blocks': 4096}]}
        if extra_writes:
            writes.update(extra_writes)
        return {'layout': {}, 'writes': writes,
                'esp_args': {'esp_first': esp_first, 'esp_blocks': esp_blocks,
                             'store_bounds': store_bounds, 'data_store_lba': data_store_lba}}

    def unit(self):
        text, _ = pad2_triple_os_map()
        return probe_of(text, layout_spec=PAD2_TRIPLE_OS_SPEC)

    def test_own_plan_passes(self):
        p = self.unit()
        ov = p['overrides']
        plan = self.plan_for(ov['esp_first'], ov['esp_blocks'], ov['store_bounds'], ov['data_store_lba'])
        ok, message = up.check_plan(p, _as_plan(plan))
        self.assertTrue(ok, message)
        self.assertIn('matches this unit', message)

    def test_stale_esp_first_refuses(self):
        p = self.unit()
        ov = p['overrides']
        plan = self.plan_for(common.ESP_FIRST, ov['esp_blocks'], ov['store_bounds'], ov['data_store_lba'])
        ok, message = up.check_plan(p, _as_plan(plan))
        self.assertFalse(ok)
        self.assertIn('another unit', message)

    def test_wrong_store_window_refuses(self):
        p = self.unit()
        ov = p['overrides']
        plan = self.plan_for(ov['esp_first'], ov['esp_blocks'], [ov['pool_first'], ov['pool_last']],
                             ov['data_store_lba'])
        ok, message = up.check_plan(p, _as_plan(plan))
        self.assertFalse(ok)
        self.assertIn('probed window', message)

    def test_write_into_userdata_refuses(self):
        p = self.unit()
        ov = p['overrides']
        plan = self.plan_for(ov['esp_first'], ov['esp_blocks'], ov['store_bounds'], ov['data_store_lba'],
                             extra_writes={'oops': [{'what': 'a stray image', 'first_lba': 3632128,
                                                     'blocks': 8}]})
        ok, message = up.check_plan(p, _as_plan(plan))
        self.assertFalse(ok)
        self.assertIn('never written', message)

    def test_write_outside_any_partition_refuses(self):
        p = self.unit()
        ov = p['overrides']
        plan = self.plan_for(ov['esp_first'], ov['esp_blocks'], ov['store_bounds'], ov['data_store_lba'],
                             extra_writes={'tail': [{'what': 'into the reserved tail',
                                                     'first_lba': 205752320, 'blocks': 8}]})
        ok, message = up.check_plan(p, _as_plan(plan))
        self.assertFalse(ok)
        self.assertIn('inside no partition', message)

    def test_wrong_gpt_regions_refuse(self):
        p = self.unit()
        ov = p['overrides']
        plan = self.plan_for(ov['esp_first'], ov['esp_blocks'], ov['store_bounds'], ov['data_store_lba'])
        plan['writes']['gpt'][0]['first_lba'] = PAD2_BLOCKS - 12   # not this unit's backup-GPT tail
        ok, message = up.check_plan(p, _as_plan(plan))
        self.assertFalse(ok)
        self.assertIn('GPT regions', message)


def _as_plan(plan):
    """A plan dict through a temp file, the way --check-plan reads one."""
    tmp = tempfile.NamedTemporaryFile('w', suffix='.json', delete=False)
    json.dump(plan, tmp)
    tmp.close()
    return Path(tmp.name)


if __name__ == '__main__':
    unittest.main()
