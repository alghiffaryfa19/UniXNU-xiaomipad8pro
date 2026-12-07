#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The RAM SKU table (tooling/adt/ram_profiles.py) and the tools that read it, for 8g, 12g and 16g (REA-12g-ram-profile.md).

Hermetic (always): the rows reproduce today's 16 GB literals and the config files' (board.toml, both identity tables, the
installer's window); each row's derived values satisfy the invariants the panic-region audit and DarwinBoot's own window
functions state (WindowSize.h transcribed); detection maps a unit's DDR run top to a row and refuses what no row describes;
the command line. With dtc and the research tree (tooling/adt/make-piano-adt.py's needs; skipped otherwise): the ADTs of
the three SKUs for both identity tables: the default ADT and the --ram 16g ADT are byte-identical (and to main's script's,
where `main` resolves), a 12g / 8g ADT differs from the 16g one in exactly /chosen dram-size, darwinboot-memory-size and
/pram reg, and check-ram-window.py, common.py and build-esp.py's argument line follow the table.
"""
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path

try:
    import tomllib
except ModuleNotFoundError:
    sys.modules['tomllib'] = __import__('tomli')

TOOLS = Path(__file__).resolve().parent
DEVICE = TOOLS.parents[1]
RESEARCH = Path(os.environ.get('UNIXNU_RESEARCH', Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research'))
MIB, GIB = 1 << 20, 1 << 30
WINDOW_MIN, WINDOW_MAX, WINDOW_FLOOR = 0x10000000, 0x340000000, 0x200000000   # WindowSize.h
BLOCK = 0x200000


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ram = load('ram_profiles', TOOLS / 'ram_profiles.py')
common = load('persist_common', DEVICE / 'tooling/persist/common.py')
CHIP = ('--unique-chip-id', '47554e5941480001', '--data', '--trust', '--hw-serial', '00112233', '--clock-floor', '1765056000')
IDENTITIES = {'k27': (), 'k273': ('--identity', 'configs/k273-adt.toml', '--serial-number', 'DVMPIANO001')}


def darwin_window_fit(request, avail):
    """firmware/patches/darwinboot/0001 WindowSize.h DarwinWindowFit, as it is written."""
    fit = avail & ~0x1fffff
    if avail >= request:
        return request
    if request <= WINDOW_FLOOR or fit < WINDOW_FLOOR:
        return 0
    return fit


def toml_value(path, dotted):
    """A dotted value of a TOML file (load_toml is all the tools need of it)."""
    value = tomllib.loads(path.read_text())
    for key in dotted.split('.'):
        value = value[key]
    return int(str(value), 0) if isinstance(value, str) else value


def reg_bytes(*pairs, cells=(2, 2)):
    """/sys/firmware/devicetree/base/<node>/reg as the kernel shows it: big-endian (address, size) cell pairs."""
    return b''.join(address.to_bytes(4 * cells[0], 'big') + size.to_bytes(4 * cells[1], 'big') for address, size in pairs)


def adt_node(props, children=()):
    out = struct.pack('<II', len(props), len(children))
    for name, value in props:
        out += name.encode().ljust(32, b'\0') + struct.pack('<I', len(value)) + value + bytes(-len(value) % 4)
    return out + b''.join(children)


def sku_adt(run, window, pram_base, *, dram=True, pram=True):
    """A minimal ADT carrying one geometry: /chosen dram-base + dram-size (unless dram is off), darwinboot-memory-size, and
    /pram's reg (unless pram is off) — the nodes and properties make-piano-adt.py writes for a RAM profile."""
    chosen = [('name', b'chosen\0')]
    if dram:
        chosen += [('dram-base', struct.pack('<Q', ram.RUN_BASE)), ('dram-size', struct.pack('<Q', run))]
    chosen += [('darwinboot-memory-size', struct.pack('<Q', window))]
    return adt_node([('name', b'\0')], [adt_node(chosen)] + (
        [adt_node([('name', b'pram\0'), ('reg', struct.pack('<QQ', pram_base, ram.PRAM_SIZE))])] if pram else []))


# The 16 GB unit's ABL /memory (docs/hyp-evidence/memory-map-running-dt.txt: RAM rows "0xSTART 0xEND ... RAM"): the run
# that holds the hole-free base, and the lower ranges around the firmware holes.
RUNNING_DT = DEVICE / 'docs/hyp-evidence/memory-map-running-dt.txt'
MEMORY_12G = [(0x80000000, 0x20000000), (0x880000000, 0x2f6fd000), (0x8b0000000, 0x5500000),
              (0x8b5700000, 0x1e00000), (0x8c0000000, 0x240000000)]
MEMORY_8G = [(0x80000000, 0x20000000), (0x880000000, 0x2f6fd000), (0x8b0000000, 0x5500000),
             (0x8b5700000, 0x1e00000), (0x8c0000000, 0x140000000)]


class Table(unittest.TestCase):
    """The rows, their invariants and what today's files say: no build, no device."""

    def test_16g_is_todays_literals(self):
        row = ram.get('16g')
        self.assertEqual((row.run_top, row.run, row.owned, row.window_mib, row.pram_base, row.gpu_cap_mib),
                         (0xc00000000, 0x340000000, 0x33fc00000, 13308, 0xbffe00000, 10240))
        self.assertTrue(row.measured)
        self.assertEqual(toml_value(DEVICE / 'board.toml', 'payload.dram_size'), row.run)
        self.assertEqual(toml_value(DEVICE / 'board.toml', 'payload.adt.owned_memory_size'),
                         0x33fe00000, 'board.toml still carries its shadowed 13310 MiB request (configs override it)')
        for name in ('k27-adt.toml', 'k273-adt.toml'):
            table = DEVICE / 'configs' / name
            self.assertEqual(toml_value(table, 'payload.adt.owned_memory_size'), row.owned, name)
            self.assertLessEqual(toml_value(table, 'adt.chosen.u32.embedded-panic-log-size'), ram.PRAM_SIZE, name)
        text = (DEVICE / 'dts/piano.dts').read_text()
        self.assertRegex(text, r'memory@8c0000000\s*\{[^}]*reg = <0x8 0xc0000000 0x3 0x40000000>', 'the DTS is the 16 GB unit\'s')
        # The builder's own constants are the 16g row (read as text: importing it needs the research tree).
        builder = (TOOLS / 'make-piano-adt.py').read_text()
        pram = re.search(r'^PRAM_BASE, PRAM_SIZE = (0x[0-9a-f]+), (0x[0-9a-f]+)', builder, re.M)
        dts = re.search(r'^DTS_REG = \((.*)\)', builder, re.M)
        self.assertEqual((int(pram[1], 16), int(pram[2], 16)), (row.pram_base, ram.PRAM_SIZE))
        self.assertEqual([int(x, 0) for x in dts[1].split(',')][2:], [row.run >> 32, row.run & 0xffffffff])
        installer = (DEVICE / 'tooling/w49-ultimate-installer/pad_install.py').read_text()
        self.assertEqual(int(re.search(r'^RAM_WINDOW = (\d+) \* MIB', installer, re.M)[1]) * MIB, row.owned)

    def test_12g_and_8g_rows(self):
        twelve, eight = ram.get('12g'), ram.get('8g')
        self.assertEqual((twelve.gib, twelve.run_top, twelve.run, twelve.owned, twelve.window_mib, twelve.pram_base, twelve.gpu_cap_mib),
                         (12, 0xb00000000, 0x240000000, 0x23fc00000, 9212, 0xaffe00000, 6144))
        self.assertEqual((eight.gib, eight.run_top, eight.run, eight.owned, eight.window_mib, eight.pram_base, eight.gpu_cap_mib),
                         (8, 0xa00000000, 0x140000000, 0x13fc00000, 5116, 0x9ffe00000, 2048))
        self.assertFalse(twelve.measured, 'no 12 GB piano unit was ever read: the installer wants --unverified-ram')
        self.assertFalse(eight.measured, 'no 8 GB piano map was ever read')
        self.assertEqual(ram.names(), ('8g', '12g', '16g'))
        self.assertEqual(ram.DEFAULT, '16g')
        self.assertIn('NOT verified on a real unit', ram.status(twelve))

    def test_row_invariants(self):
        for row in ram.PROFILES:
            with self.subTest(sku=row.name):
                self.assertEqual(row.run_top, ram.HIGH_DRAM_BASE + row.gib * GIB, 'DDR top = 0x800000000 + the nominal class')
                self.assertEqual(row.run, row.run_top - ram.RUN_BASE)
                self.assertEqual(row.owned, row.run - ram.HEADROOM, 'the request leaves /pram and the collection offset')
                self.assertEqual(row.owned % BLOCK, 0, 'DarwinBoot takes 2 MiB steps')
                self.assertTrue(WINDOW_MIN <= row.owned <= WINDOW_MAX, 'inside DarwinWindowSizeValid')
                self.assertEqual(row.pram_base, row.run_top - ram.PRAM_BELOW_TOP)
                self.assertLess(ram.RUN_BASE + (BLOCK - 1) + row.owned, row.pram_base,
                                'the window ends below /pram at any collection offset')
                self.assertEqual(row.pram_base % BLOCK, 0, 'the region stays 2 MiB-aligned inside the run')
                self.assertGreaterEqual(row.pram_base, 1 << 32, 'above every 32-bit DSP address')
                self.assertLessEqual(row.bootstrap_pages, ram.BOOTSTRAP_PAGES, 'k27 0051: 2 + 2 x regions pages')
                self.assertEqual(row.gpu_cap_mib, max(1024, (row.window_mib - ram.GPU_FREE_MIB + 512) // 1024 * 1024))
                self.assertLess(row.gpu_cap_mib, row.window_mib - ram.GPU_FREE_MIB + 1024, 'the cap leaves the margin outside')
                self.assertLess(row.gpu_cap_mib, row.window_mib, 'the cap is a cap of this window')
                self.assertEqual(row.fits(row.run_top), True)
                self.assertEqual(row.fits(None), False, 'nothing known: nothing fits')
                self.assertEqual(row.as_dict()['ram_profile'], row.name)

    def test_darwinboot_takes_each_row_whole(self):
        """WindowSize.h as DarwinBoot runs it: a row's request fits its own run whole at the collection's block offset; a
        request at or below 8 GiB is never shrunk; the 16 GB request on a smaller unit shrinks to the run when that still
        reaches the floor, and draws no window below it."""
        self.assertEqual(darwin_window_fit(0x33fe00000, 0x33fffc000), 0x33fe00000, 'the patch\'s own assertion')
        self.assertEqual(darwin_window_fit(0x340000000, 0x1ffffc000), 0, 'the patch\'s own assertion')
        for row in ram.PROFILES:
            for offset in (0x4000, 0x1fffff, 0):
                avail = row.run_top - (ram.RUN_BASE + BLOCK + offset)
                self.assertEqual(darwin_window_fit(row.owned, avail), row.owned, f'{row.name}: taken whole at offset {offset:#x}')
        self.assertEqual(darwin_window_fit(ram.get('16g').owned, ram.get('12g').run_top - (ram.RUN_BASE + 0x4000)),
                         0x23fe00000, 'today\'s 16 GB image on a 12 GB unit: 9214 MiB, the largest run')
        self.assertEqual(darwin_window_fit(ram.get('16g').owned, ram.get('8g').run_top - (ram.RUN_BASE + 0x4000)), 0,
                         'the 16 GB image on an 8 GB unit: no window (the run is below the shrink floor)')
        self.assertEqual(darwin_window_fit(ram.get('12g').owned, ram.get('8g').run_top - (ram.RUN_BASE + 0x4000)), 0,
                         'a 12g request on an 8 GB unit is never shrunk: no window, a refusal')

    def test_fits_and_lookup(self):
        sixteen, twelve, eight = (ram.get(n) for n in ('16g', '12g', '8g'))
        self.assertEqual((sixteen.fits(0xb00000000), twelve.fits(0xb00000000), twelve.fits(0xc00000000),
                          eight.fits(0xa00000000), sixteen.fits(0xe00000000)), (False, True, True, True, True))
        self.assertEqual(ram.of_window(0x33fc00000).name, '16g')
        self.assertEqual(ram.of_window(0x23fc00000).name, '12g')
        self.assertEqual(ram.of_window(0x13fc00000).name, '8g')
        for window in (0x33fe00000, 0x200000000, None, 0):
            self.assertIsNone(ram.of_window(window), f'{window}: no profile\'s window')
        self.assertEqual(ram.of_dram(ram.RUN_BASE, 0x240000000).name, '12g')
        self.assertIsNone(ram.of_dram(0x80000000, 0x340000000), 'the run does not start at the base')
        self.assertIsNone(ram.get('24g'))
        with self.assertRaises(ram.Unknown):
            ram.require('24g')
        self.assertEqual(common.ram_profile_of_window(0x23fc00000), '12g')
        self.assertEqual(common.ram_record(0x33fc00000), {}, 'the 16g record gains no key')
        self.assertEqual(common.ram_record(0x23fc00000), {'ram_profile': '12g'})
        self.assertEqual(common.ram_record(None), {})

    def test_detect_from_the_ddr_run_top(self):
        twelve, sixteen, eight = (ram.get(n) for n in ('12g', '16g', '8g'))
        self.assertEqual(ram.detect(0xc00000000)[0], sixteen)
        self.assertEqual(ram.detect(0xb00000000)[0], twelve)
        self.assertEqual(ram.detect(0xa00000000)[0], eight)
        # Above every row: the 24 GB reference unit (MemTotal 23852148 kB) takes the largest row, its run contains that one.
        profile, how, problems = ram.detect(0xe00000000, memtotal_kib=23852148)
        self.assertEqual((profile, problems), (sixteen, []))
        self.assertIn('above 16g', how)
        for top in (0xa80000000, 0xb40000000, 0x90000000, 0x800000000, ram.RUN_BASE, ram.RUN_BASE - 1):
            profile, how, problems = ram.detect(top)
            self.assertIsNone(profile, hex(top))
            self.assertIn(hex(top), problems[-1])
            self.assertIn('known tops', problems[-1])
        self.assertEqual(ram.detect(None)[:2], (None, 'no DDR run top was read'))
        # The cross-checks: the two views of a unit must agree, they are never averaged.
        self.assertEqual(ram.detect(0xb00000000, memtotal_kib=11384616)[2], [])          # the 12 GB Ace 6's MemTotal
        self.assertEqual(ram.detect(0xb00000000, ddr_bytes=12 << 30)[2], [])
        self.assertEqual(ram.detect(0xa00000000, ddr_bytes=8 << 30, class_gib=8)[2], [])
        self.assertIn('disagree', ram.detect(0xb00000000, memtotal_kib=15705116)[2][0])   # the 16 GB unit's MemTotal
        self.assertIn('disagree', ram.detect(0xc00000000, ddr_bytes=12 << 30)[2][0])
        self.assertIn('disagree', ram.detect(0xa00000000, class_gib=12)[2][0])
        self.assertIn('not in 2 MiB steps', ram.detect(0xa0001000)[2][0])

    def test_run_top_of_the_units_own_memory_ranges(self):
        rows = [(int(m.group(1), 16), int(m.group(2), 16)) for m in re.finditer(
            r'^(0x[0-9a-f]+) (0x[0-9a-f]+)\s+\S+\s+RAM\s', RUNNING_DT.read_text(), re.M)]
        self.assertEqual(ram.run_top_of(rows), 0xc00000000, 'the reference unit\'s running DT')
        self.assertEqual(ram.run_top_of(ram.merge([[a, a + size] for a, size in MEMORY_12G])), 0xb00000000)
        self.assertEqual(ram.run_top_of(ram.merge([[a, a + size] for a, size in MEMORY_8G])), 0xa00000000)
        self.assertIsNone(ram.run_top_of([(0x80000000, 0x100000000)]), 'no range holds the run base')
        self.assertIsNone(ram.run_top_of([]))
        self.assertEqual(ram.dt_reg_pairs(reg_bytes((0x880000000, 0x2f6fd000), (0x8c0000000, 0x240000000))),
                         [[0x880000000, 0x8af6fd000], [0x8c0000000, 0xb00000000]])
        self.assertEqual(ram.dt_reg_pairs(reg_bytes((0x880000000, 0x2f6fd000), (0x8c0000000, 0x10000000), cells=(2, 1)), 2, 1),
                         [[0x880000000, 0x8af6fd000], [0x8c0000000, 0x8d0000000]], 'other cell sizes')
        with self.assertRaises(ValueError):
            ram.dt_reg_pairs(b'\0' * 15)
        self.assertEqual(ram.iomem_banks('00000000-3fffffff : System RAM\n  00000000-0000ffff : reserved\n'
                                         '8c0000000-bffffffff : System RAM\n90000000-90000fff : cdsp'), [[0, 0x40000000], [0x8c0000000, 0xc00000000]])

    def test_command_line(self):
        def run(*args):
            return subprocess.run([sys.executable, str(TOOLS / 'ram_profiles.py'), *map(str, args)],
                                  capture_output=True, text=True, cwd=DEVICE)
        with tempfile.TemporaryDirectory(prefix='ram-profiles-') as temp:
            tmp = Path(temp)
            (tmp / 'memory-reg.bin').write_bytes(reg_bytes(*MEMORY_12G))
            (tmp / 'region0.reg').write_bytes(reg_bytes((0x80000000, 0x80000000)))
            (tmp / 'region1.reg').write_bytes(reg_bytes((0x880000000, 0x100000000)))
            (tmp / 'region2.reg').write_bytes(reg_bytes((0x980000000, 0x180000000)))
            (tmp / 'meminfo-12').write_text('MemTotal:  11384616 kB\nMemFree:    1234 kB\n')
            (tmp / 'meminfo-16').write_text('MemTotal:  15705116 kB\n')
            result = run('--dt-reg', tmp / 'memory-reg.bin', '--ddr-reg', tmp / 'region0.reg', tmp / 'region1.reg',
                         tmp / 'region2.reg', '--meminfo', tmp / 'meminfo-12', '--out', tmp / 'unit.json')
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('DDR run top 0xb00000000 (from /memory/reg): RAM profile 12g: window 9212 MiB, /pram 0xaffe00000, '
                          'GPU cap 6144 MiB; NOT verified on a real unit', result.stdout)
            fact = json.loads((tmp / 'unit.json').read_text())
            self.assertEqual((fact['ram_profile'], fact['ram_run_top']), ('12g', 0xb00000000))
            self.assertEqual(ram.detect(fact['ram_run_top'])[0].name, fact['ram_profile'], 'the two fields a consumer reads')
            result = run('--dt-reg', tmp / 'memory-reg.bin', '--meminfo', tmp / 'meminfo-16', '--out', tmp / 'unit.json')
            self.assertEqual(result.returncode, 2, 'MemTotal disagrees with the run top: refused')
            self.assertIn('disagree', result.stdout)
            self.assertIn('REFUSED', result.stderr)
            self.assertIsNone(json.loads((tmp / 'unit.json').read_text())['ram_profile'], 'a refusal leaves no profile behind')
            (tmp / 'memory-reg.bin').write_bytes(reg_bytes((0x8c0000000, 0x1c0000000)))   # ends at 0xa80000000: no row
            result = run('--dt-reg', tmp / 'memory-reg.bin')
            self.assertEqual(result.returncode, 2)
            self.assertIn('REFUSED: DDR run top 0xa80000000', result.stderr)
            self.assertEqual(run('--unit-top', '0xc00000000').returncode, 0)
            self.assertEqual(run('--unit-top', '0xa00000000').stdout.count('RAM profile 8g'), 1)
            self.assertEqual(run('--dt-reg', tmp / 'memory-reg.bin', '--unit-top', '0xc00000000').returncode, 2, 'one source only')
            table = run('--show')
            self.assertEqual(table.returncode, 0)
            for name in ('8g', '12g', '16g'):
                self.assertRegex(table.stdout, rf'(?m)^{name}\s+0x[0-9a-f]+\s+\d+ GiB')
            self.assertEqual(run('--show', '12g').stdout.count('\n'), 2, 'the header and one row')
            self.assertNotEqual(run('--show', '24g').returncode, 0)

    def test_the_windows_row_needs_the_whole_geometry(self):
        """window_profile: the builders and the installer take the window's row only when the ADT's DRAM run and /pram are
        that row's too (review P1-3)."""
        sixteen, twelve, eight = (ram.get(n) for n in ('16g', '12g', '8g'))
        for row in ram.PROFILES:
            self.assertIs(ram.window_profile(row.owned, sku_adt(row.run, row.owned, row.pram_base)), row, row.name)
        # the review's ADT: `--ram 16g --ram-window 0x23fc00000` — 16g DRAM and /pram under 12g's window; by its window
        # alone it passed a 12 GB unit-profile fit check, with its /pram above that unit's DDR top
        cases = (
            (twelve.owned, sku_adt(sixteen.run, twelve.owned, sixteen.pram_base),
             f"a 12g window over another SKU's geometry: window {twelve.owned} is not 16g's 13308 MiB ({sixteen.owned:#x}); "
             "the window is 12g's but the DRAM run is 16g's"),
            (twelve.owned, sku_adt(twelve.run, twelve.owned, sixteen.pram_base),
             f"a 12g window over another SKU's geometry: /pram at {sixteen.pram_base} is not 12g's {twelve.pram_base:#x}"),
            (sixteen.owned, sku_adt(twelve.run, sixteen.owned, sixteen.pram_base),
             f"a 16g window over another SKU's geometry: window {sixteen.owned} is not 12g's 9212 MiB ({twelve.owned:#x}); "
             f"/pram at {sixteen.pram_base} is not 12g's {twelve.pram_base:#x}; the window is 16g's but the DRAM run is 12g's"),
            (twelve.owned, sku_adt(twelve.run, twelve.owned, twelve.pram_base, pram=False),
             "a 12g window over another SKU's geometry: /pram at None is not 12g's 0xaffe00000"),
            (twelve.owned, sku_adt(twelve.run, twelve.owned, twelve.pram_base, dram=False),
             "the ADT's /chosen dram-base is missing or not 8 bytes"),
            (sixteen.owned, sku_adt(0x1c0000000, sixteen.owned, sixteen.pram_base),
             "the window 0x33fc00000 is 16g's, but the ADT's DRAM is no RAM profile's run: DRAM 0x8c0000000 + "
             '0x1c0000000 is no RAM profile\'s run'),
        )
        for window, adt, text in cases:
            with self.subTest(text=text), self.assertRaises(ValueError) as cm:
                ram.window_profile(window, adt)
            self.assertIn(text, str(cm.exception))
        # a window of no row is not profile-driven: nothing is held against it, not even a missing DRAM
        for window in (0x33fe00000, 0x200000000, 256 * MIB, None, 0):
            self.assertIsNone(ram.window_profile(window, sku_adt(sixteen.run, window or 0, sixteen.pram_base, dram=False)), window)

    def test_the_builders_refuse_a_mismatched_adt(self):
        """P1-3, the consumers: build-esp.py (build-k273-esp.py reads through it) and build-ram-images.py take an ADT's
        RAM SKU from its whole geometry. The review's ADT (`--ram 16g --ram-window 0x23fc00000`) is refused where `--ram
        12g` and a 12 GB unit's fit check took its window alone; the 12g ADT is 12g's, a shrunk window of no row no SKU's."""
        build_esp = load('build_esp_geometry', DEVICE / 'tooling/persist/build-esp.py')
        images = load('build_ram_images_geometry', DEVICE / 'tooling/bootimg/build-ram-images.py')
        twelve, sixteen = ram.get('12g'), ram.get('16g')
        with tempfile.TemporaryDirectory(prefix='ram-profiles-adt-') as temp:
            tmp = Path(temp)
            for name, data in (('mixed.adt', sku_adt(sixteen.run, twelve.owned, sixteen.pram_base)),
                               ('12g.adt', sku_adt(twelve.run, twelve.owned, twelve.pram_base)),
                               ('shrunk.adt', sku_adt(sixteen.run, 0x200000000, sixteen.pram_base))):
                (tmp / name).write_bytes(data)
            for reader in (build_esp.ram_profile_of, lambda adt: images.ram_profile_of(common, adt)):
                self.assertEqual(reader(tmp / '12g.adt'), '12g')
                self.assertIsNone(reader(tmp / 'shrunk.adt'))
                with self.assertRaises(SystemExit) as cm:
                    reader(tmp / 'mixed.adt')
                self.assertIn(f'{tmp}/mixed.adt: a 12g window over another SKU\'s geometry: window {twelve.owned} is not 16g\'s '
                              f'13308 MiB ({sixteen.owned:#x}); the window is 12g\'s but the DRAM run is 16g\'s', str(cm.exception))


def research_ready():
    return bool(shutil.which('dtc')) and (RESEARCH / 'UniXNU/scripts/unixnu/config.py').exists() and \
        (RESEARCH / 'UniXNU-sm8750-common/dts').exists()


def flatten(tree, at=''):
    """{node path: {property: bytes}} of a parsed ADT tree (tooling/adt/adt-dump.py parse_tree)."""
    props, children = tree
    at = at + '/' + dict(props).get('name', b'').rstrip(b'\0').decode()
    out = {at: dict(props)}
    for child in children:
        out.update(flatten(child, at))
    return out


def adt_dump():
    return load('adt_dump', TOOLS / 'adt-dump.py')


class Adts(unittest.TestCase):
    """The generated ADTs of the three SKUs for both identity tables (dtc and the research tree)."""

    @classmethod
    def setUpClass(cls):
        if not research_ready():
            raise unittest.SkipTest(f'no dtc or research tree at {RESEARCH}: the generated-ADT checks need them')
        sandbox = tempfile.TemporaryDirectory(prefix='ram-profiles-adt-')
        cls.addClassCleanup(sandbox.cleanup)
        cls.tmp = Path(sandbox.name)
        # The generator seeds /chosen random-seed from os.urandom: fixed here, so two builds compare byte for byte.
        (cls.tmp / 'site').mkdir()
        (cls.tmp / 'site/sitecustomize.py').write_text(
            'import os, random\n_stream = random.Random(0x5049414e4f)\nos.urandom = lambda n: _stream.randbytes(n)\n')
        cls.env = {**os.environ, 'UNIXNU_RESEARCH': str(RESEARCH), 'PYTHONPATH': str(cls.tmp / 'site')}

    def build(self, tag, *extra, script=None, env=None):
        out = self.tmp / f'{tag}.adt'
        result = subprocess.run([sys.executable, str(script or TOOLS / 'make-piano-adt.py'), str(out), *CHIP, *extra],
                                capture_output=True, text=True, env=env or self.env, cwd=DEVICE)
        return out, result

    def mains_script(self):
        """main's make-piano-adt.py in a tree of its own (dts, configs and board.toml symlinked), or None where `main` does
        not resolve (a checkout without that ref): the bytes main's script builds are the reference the 16g ones must equal."""
        try:
            shown = subprocess.run(['git', '-C', str(DEVICE), 'show', 'main:tooling/adt/make-piano-adt.py'],
                                   capture_output=True, check=True)
        except (subprocess.CalledProcessError, OSError):
            return None
        tree = self.tmp / 'main'
        (tree / 'tooling/adt').mkdir(parents=True)
        for name in ('dts', 'configs'):
            (tree / name).symlink_to(DEVICE / name)
        (tree / 'board.toml').symlink_to(DEVICE / 'board.toml')
        script = tree / 'tooling/adt/make-piano-adt.py'
        script.write_bytes(shown.stdout)
        return script

    def test_16g_bytes_do_not_change(self):
        """The default ADT, --ram 16g, PIANO_RAM_PROFILE=16g and main's script build the same bytes (pad1's k27 line and the
        27.3 line's k273 identity, with the per-unit options both reference units get)."""
        script = self.mains_script()
        for identity, extra in IDENTITIES.items():
            with self.subTest(identity=identity):
                plain, result = self.build(f'{identity}-16g-default', *extra)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertNotIn('ram ', result.stderr, 'the 16g line stays as it was')
                reference = plain.read_bytes()
                for tag, more, env in ((f'{identity}-16g-flag', ('--ram', '16g'), None),
                                       (f'{identity}-16g-env', (), {**self.env, 'PIANO_RAM_PROFILE': '16g'})):
                    out, result = self.build(tag, *extra, *more, env=env)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(out.read_bytes(), reference, tag)
                if script is not None:
                    out, result = self.build(f'{identity}-16g-main', *extra, script=script)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(out.read_bytes(), reference, "main's script's bytes")

    def test_sku_adts_carry_their_row_and_nothing_else(self):
        dump = adt_dump()
        for identity, extra in IDENTITIES.items():
            plain, _ = self.build(f'{identity}-16g-plain', *extra)
            before = flatten(dump.parse_tree(plain.read_bytes()))
            for name in ('12g', '8g'):
                row = ram.get(name)
                with self.subTest(identity=identity, sku=name):
                    out, result = self.build(f'{identity}-{name}', *extra, '--ram', name)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn(f'ram {name}: DDR run 0x8c0000000..{row.run_top:#x} in {out.stem}.hw.dtb, window request '
                                  f'{row.window_mib} MiB of {row.window_mib}, /pram {row.pram_base:#x}; NOT verified on a real unit',
                                  result.stderr)
                    facts = ram.adt_facts(out.read_bytes())
                    self.assertEqual((facts['dram_base'], facts['dram_size'], facts['window'], facts['pram_base'], facts['pram_size']),
                                     (ram.RUN_BASE, row.run, row.owned, row.pram_base, ram.PRAM_SIZE))
                    profile, problems = ram.profile_of_adt(out.read_bytes())
                    self.assertEqual((profile.name, problems), (name, []))
                    after = flatten(dump.parse_tree(out.read_bytes()))
                    self.assertEqual(set(after), set(before), 'the same nodes')
                    changed = {path for path in after if after[path] != before[path]}
                    self.assertEqual(changed, {'/device-tree/chosen', '/device-tree/pram'}, 'nothing but those two nodes')
                    self.assertEqual({k for k in after['/device-tree/chosen'] if after['/device-tree/chosen'][k] != before['/device-tree/chosen'][k]},
                                     {'dram-size', 'darwinboot-memory-size'})
                    self.assertEqual(struct.unpack('<QQ', after['/device-tree/pram']['reg']), (row.pram_base, ram.PRAM_SIZE))
                    self.assertEqual(common.adt_ram_window(out.read_bytes()), row.owned)
                    got = subprocess.run(['fdtget', '-t', 'x', str(out.with_suffix('.hw.dtb')), '/memory@8c0000000', 'reg'],
                                         capture_output=True, text=True)
                    self.assertEqual([int(x, 16) for x in got.stdout.split()], [0x8, 0xc0000000, row.run >> 32, row.run & 0xffffffff],
                                     'the compiled dtb carries the SKU run')

    def test_ram_window_still_wins_over_the_row(self):
        out, result = self.build('k27-12g-window', '--ram', '12g', '--ram-window', '0x200000000')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('window request 8192 MiB (--ram-window, not the table\'s) of 9212', result.stderr)
        facts = ram.adt_facts(out.read_bytes())
        self.assertEqual((facts['dram_size'], facts['window'], facts['pram_base']), (0x240000000, 0x200000000, 0xaffe00000))
        profile, problems = ram.profile_of_adt(out.read_bytes())
        self.assertEqual(profile.name, '12g')
        self.assertEqual(len(problems), 1, 'the line is not a profile\'s: the readers say so')
        self.assertIn('window 8589934592 is not 12g\'s 9212 MiB', problems[0])

    def test_unknown_sku_is_refused(self):
        for tag, extra, env, message in (('choice', ('--ram', '24g'), None, "invalid choice: '24g'"),
                                         ('env', (), {**self.env, 'PIANO_RAM_PROFILE': '24g'}, '--ram 24g: unknown RAM profile')):
            with self.subTest(where=tag):
                out, result = self.build(f'k27-{tag}', *extra, env=env)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn(message, result.stderr)
                self.assertFalse(out.exists(), 'nothing is written for an unknown SKU')

    def test_check_ram_window_follows_the_adt_and_the_unit(self):
        kc, fd = self.tmp / 'min.kc', self.tmp / 'piano.fd'
        kc.write_bytes(struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 12, 1, 72, 0, 0) +
                       struct.pack('<II16sQQQQiiii', 0x19, 72, b'__TEXT', 0x100004000, 0x4000, 0, 0, 5, 5, 0, 0))
        fd.write_bytes(b'fixture')
        Path(str(fd) + '.ram-window').write_text(f'{hashlib.sha256(b"fixture").hexdigest()} 0x340000000\n')

        def check(adt, *extra):
            return subprocess.run([sys.executable, str(TOOLS / 'check-ram-window.py'), '--adt', str(adt), '--kc', str(kc),
                                   '--fd', str(fd), *extra], capture_output=True, text=True)

        def problem(adt, top, *texts):
            result = check(adt, '--unit-run-top', hex(top))
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            for text in texts:
                self.assertIn(text, result.stdout)
            return result

        for name in ('12g', '8g'):
            row = ram.get(name)
            adt, built = self.build(f'k27-{name}-check', '--ram', name)
            self.assertEqual(built.returncode, 0, built.stderr)
            result = check(adt)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn(f'DRAM 0x8c0000000..{row.run_top:#x}; FD bound 0x340000000', result.stdout)
            self.assertIn(f'RAM window 0x8c0004000..{0x8c0004000 + row.owned:#x} ({row.window_mib} MiB)', result.stdout)
            self.assertIn(f'{row.bootstrap_pages} of 48 bootstrap table pages', result.stdout)
        twelve, eight = (self.tmp / f'k27-{name}-check.adt' for name in ('12g', '8g'))
        sixteen, built = self.build('k27-16g-check', '--ram', '16g')
        self.assertEqual(built.returncode, 0, built.stderr)
        result = check(sixteen)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('window with the run whole: 0x8c0004000..0xbffc04000 (13308 MiB), 28 of 48 bootstrap table pages', result.stdout)
        # The unit's own DT (a 12 GB unit: DDR top 0xb00000000) against each SKU's ADT.
        result = problem(sixteen, 0xb00000000, 'window 0x8c0004000..0xaffe04000 (9214 MiB)',   # today's image, shrunk to the run
                         "/pram 0xbffe00000..0xbfff00000 is outside the unit's DDR run",
                         'is above the unit\'s DDR top 0xb00000000: a 12g unit: make its ADT with make-piano-adt.py --ram 12g')
        self.assertEqual(check(twelve, '--unit-run-top', '0xb00000000').returncode, 0, 'the 12g ADT fits its unit')
        self.assertEqual(check(twelve, '--unit-run-top', '0xc00000000').returncode, 0, 'and a larger one')
        problem(twelve, 0xa00000000, 'no window: DarwinBoot would draw NO WINDOW', "0xaffe00000..0xafff00000 is outside",
                'a 8g unit: make its ADT with make-piano-adt.py --ram 8g')
        self.assertEqual(check(sixteen, '--unit-run-top', '0xe00000000').returncode, 0, 'the 24 GB unit runs the 16g row')
        problem(sixteen, 0xa80000000, 'no RAM profile has that top')
        # An 8g ADT on a unit whose top no row describes is sound (its DRAM is below it): the tool checks the image, not the unit.
        self.assertEqual(check(eight, '--unit-run-top', '0xa80000000').returncode, 0)

    def test_readers_and_the_esp_argument_line(self):
        build_esp = load('build_esp', DEVICE / 'tooling/persist/build-esp.py')
        cap = common.GPU_CAP_ARG
        self.assertEqual(common.ram_gpu_cap_args('16g'), [])
        self.assertEqual(common.ram_gpu_cap_args(None), [], 'no profile: no token')
        self.assertEqual(common.ram_gpu_cap_args('12g'), [f'{cap}=6144'])
        self.assertEqual(common.ram_gpu_cap_args('8g'), [f'{cap}=2048'])
        self.assertEqual(common.ram_gpu_cap_args('12g', {cap}), [], 'a line that names the argument wins')

        def ns(**kw):
            return types.SimpleNamespace(**{'arg': [], 'drop_arg': [], 'rtc_offset': None, 'replace_data': None,
                                            'flatten_data': None, 'diag_reset_after': 240, 'boot_guard': None, 'fast_boot': None,
                                            'deny_exec': [], 'cat_a': None, 'layer': None, 'source': self.tmp / 'src',
                                            'ram_profile': None, 'ram': None, 'kc': None, 'adt': None, 'trust': None,
                                            'seed': None, **kw})
        daily = build_esp.PROFILES['daily']
        for name, value in (('12g', '6144'), ('8g', '2048')):
            for entry, line in build_esp.args_of(ns(ram_profile=name), daily, 0).items():
                self.assertEqual([x for x in line.split() if x.startswith(cap)],
                                 [f'{cap}={value}'] if entry != 'fastboot' else [], entry)   # the fastboot entry has no piano-* argument
        for name in ('16g', None):
            for entry, line in build_esp.args_of(ns(ram_profile=name), daily, 0).items():
                self.assertEqual([x for x in line.split() if x.startswith(cap)], [], entry)
        line = build_esp.args_of(ns(ram_profile='12g', arg=[f'{cap}=4096']), daily, 0)['macos']
        self.assertEqual([x for x in line.split() if x.startswith(cap)], [f'{cap}=4096'], '--arg replaces the row\'s value')
        # --ram without --adt takes the SKU's own ADT; a given one stays.
        src = ns().source
        self.assertEqual(build_esp.resolve_inputs(ns(ram='12g'), build_esp.PROFILES['base'])[0]['adt'],
                         (src / 'out/adt/piano-k27-12g.adt').resolve())
        self.assertEqual(Path(build_esp.resolve_inputs(ns(ram='16g'), build_esp.PROFILES['base'])[0]['adt']).resolve(),
                         (src / 'out/adt/piano-k27.adt').resolve())
        self.assertEqual(build_esp.resolve_inputs(ns(ram='12g', adt=self.tmp / 'x.adt'), build_esp.PROFILES['base'])[0]['adt'],
                         (self.tmp / 'x.adt').resolve())
        # --unit-profile: the SKU must fit the unit's own DDR run top; a top never read takes 16g only.
        fact = self.tmp / 'unit.json'

        def unit(**kw):
            fact.write_text(json.dumps(kw))

        def refused(name, text):
            with self.assertRaises(SystemExit) as stopped:
                build_esp.check_unit_profile(fact, name)
            self.assertIn(text, str(stopped.exception))

        unit(ram_profile=None, ram_run_top=None)
        build_esp.check_unit_profile(fact, '16g')      # a loud note: no image was ever checked against a unit
        refused('12g', 'the unit\'s DDR top was never read')
        unit(ram_profile='12g', ram_run_top=0xb00000000)
        build_esp.check_unit_profile(fact, '12g')
        build_esp.check_unit_profile(fact, '8g')
        refused('16g', 'RAM profile 16g needs a DDR run to 0xc00000000, the unit\'s ends at 0xb00000000 (12g): build the ESP '
                'for that unit (--ram 12g)')
        unit(ram_profile=None, ram_run_top=0xa80000000)
        refused('16g', 'no RAM profile has that top')
        build_esp.check_unit_profile(fact, None)       # no SKU at all: not held against the unit
        # The image builder names the SKU's ADT and passes the profile; its stale "13 GiB less 2 MiB" note is gone.
        script = (DEVICE / 'tooling/k27/build-native-image.sh').read_text()
        self.assertIn('${PIANO_RAM_PROFILE:+--ram "$PIANO_RAM_PROFILE"}', script)
        self.assertIn('8g|12g) ADT_OUT=${ADT_OUT%.adt}-$PIANO_RAM_PROFILE.adt', script)
        self.assertIn('PIANO_RAM_PROFILE=$PIANO_RAM_PROFILE: unknown', script)
        self.assertNotIn('13 GiB less 2 MiB', script)
        self.assertEqual(subprocess.run(['bash', '-n', str(DEVICE / 'tooling/k27/build-native-image.sh')]).returncode, 0)
        # The RAM image report and the ESP record gain ram_profile for a SKU other than 16g only.
        images = load('build_ram_images', DEVICE / 'tooling/bootimg/build-ram-images.py')
        self.assertIn("**common.ram_record(window)}", Path(images.__file__).read_text())


if __name__ == '__main__':
    unittest.main()
