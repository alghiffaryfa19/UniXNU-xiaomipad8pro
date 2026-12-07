#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The panic region audit (PANIC-LOG.md, 2026-11-30-combined16: the /pram change).

XNU's check_for_panic_log (pexpert/arm/pe_init.c:129-186) takes /pram reg (two u64s: physical address, size) with
/chosen embedded-panic-log-size; gPanicBase is still 0 on every piano boot today ("debug_log_init: Error!!
gPanicBase is still not initialized"). The region is the top 1 MiB of the DTS's 13 GiB DRAM run, 0xbffe00000, taken
from the XNU window (configs/k27-adt.toml owned_memory_size 13 GiB less 4 MiB) after every below-4-GiB candidate
failed the ownership audit: cdsp is the npu lane's whole-carve-out reservation (S0-CARVEOUT.md), camera/camera-2 are
npu-s0's sensors/audio slices, video/cvp are in use, mpss/reserved@9eb80000/soccp are no-map rows with unknown
firmware owners, and every other below-4-GiB gap is ABL /memory RAM inside an extra-ram pool run.

Checks the arithmetic always (hermetic) and the generated ADT bytes when the environment can build one (dtc and the
research tree; skipped otherwise):

  - check_for_panic_log's contract: reg is 2 * sizeof(uintptr_t), nonzero base, size and embedded-panic-log-size
    >= sizeof embedded_panic_header (225 bytes packed, osfmk/kern/debug.h:417-447), size <= reg size;
  - the region is above every RAM window: the window starts at the kernel collection's offset in its 2 MiB block
    (any value < 2 MiB) at 0x8c0000000, so 0x8c0000000 + 0x1fffff + 0x33fc00000 = 0xbffdfffff < 0xbffe00000;
  - the region is inside the ADT's declared DRAM and disjoint from every below-4-GiB owner: the DSP carve-outs
    (PianoDspMemory.h: 32-bit DSP addresses), the DT's subsystem band 0x9b000000..0x9ee00000
    (docs/hyp-evidence/memory-map-running-dt.txt rows 30-47) and /chosen piano-retained-ram;
  - the image builder's gates (tooling/persist/common.py adt_ram_window, adt_addon_slot) and
    check-ram-window.py accept the new ADT.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

try:
    import tomllib
except ModuleNotFoundError:
    try:
        import tomli as tomllib
    except ModuleNotFoundError:
        from pip._vendor import tomli as tomllib
        sys.modules['tomllib'] = tomllib

TOOLS = Path(__file__).resolve().parent
DEVICE = TOOLS.parents[1]
RESEARCH = Path(os.environ.get('UNIXNU_RESEARCH', Path.home() / 'Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research'))

RUN = (0x8c0000000, 0xc00000000)      # dts/piano.dts memory@8c0000000: the hole-free 13 GiB run
BLOCK = 0x200000                      # DarwinBoot's window block (check-ram-window.py)
PRAM_BASE, PRAM_SIZE = 0xbffe00000, 0x100000
# sizeof embedded_panic_header, packed (osfmk/kern/debug.h:417-447): magic/crc/version 12, u64 panic flags 8,
# six u32 offset/len fields 24, the packed u64 union 8, two 32-byte version strings 64, uuid_string_t 37,
# u64 roots_installed 8, ext_paniclog and panic_initiator offset/len 16, target type 16, model type 32.
EMBEDDED_PANIC_HEADER_SIZE = 225
# The DT's subsystem band and its rows (memory-map-running-dt.txt rows 30-47): mpss, the q6/ipa/gpu-micro-code/spss
# band, camera, camera-2, video, cvp, cdsp, the cdsp/adsp dtbs, reserved, soccp.
SUBSYSTEM_BAND = (0x9b000000, 0x9ee00000)


def load(name, path):
    import importlib.util
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def adt_dump():
    return load('adt_dump', TOOLS / 'adt-dump.py')


def identity_values(name):
    """(owned_memory_size, embedded-panic-log-size, piano-retained-ram rows) of an identity toml."""
    table = tomllib.loads((DEVICE / 'configs' / name).read_text())
    payload = table['payload']['adt']
    chosen = table['adt']['chosen']
    return (int(str(payload['owned_memory_size']), 0), chosen['u32']['embedded-panic-log-size'],
            chosen.get('piano-retained-ram', {}).get('u64', {}))


def children(tree):
    return [dict(props) for props, _ in tree[1]]


def build_adt(out, extra=()):
    env = {**os.environ, 'UNIXNU_RESEARCH': str(RESEARCH)}
    result = subprocess.run([sys.executable, str(TOOLS / 'make-piano-adt.py'), str(out),
                             '--unique-chip-id', '47554e5941480001', '--data', '--trust', *extra],
                            capture_output=True, text=True, env=env, cwd=DEVICE)
    if result.returncode:
        raise AssertionError(f'make-piano-adt.py failed: {result.stdout}\n{result.stderr}')
    return out.read_bytes()


def research_ready():
    return (shutil.which('dtc') and (RESEARCH / 'UniXNU/scripts/unixnu/config.py').exists()
            and (RESEARCH / 'UniXNU-sm8750-common/dts').exists())


class PanicPramArithmetic(unittest.TestCase):
    """The audit without building anything: constants and the reach of every other owner."""

    def test_check_for_panic_log_contract(self):
        self.assertNotEqual(PRAM_BASE, 0)
        self.assertEqual(PRAM_BASE % BLOCK, 0, 'the region stays 2 MiB-aligned inside the run')
        self.assertGreaterEqual(PRAM_SIZE, EMBEDDED_PANIC_HEADER_SIZE)
        self.assertLessEqual(0x100000, PRAM_SIZE, 'embedded-panic-log-size (both identity tomls)')

    def test_region_is_above_every_window(self):
        self.assertGreaterEqual(PRAM_BASE, RUN[0])
        self.assertLessEqual(PRAM_BASE + PRAM_SIZE, RUN[1], 'the region is inside the DTS DRAM run')
        for name in ('k27-adt.toml', 'k273-adt.toml'):
            window, panic_size, _ = identity_values(name)
            self.assertEqual(window % BLOCK, 0, f'{name}: darwinboot-memory-size stays in 2 MiB steps')
            self.assertGreaterEqual(window, 0x10000000)
            # Worst-case kernel collection block offset (any value below 2 MiB) at the run base.
            self.assertLess(RUN[0] + (BLOCK - 1) + window, PRAM_BASE,
                            f'{name}: the window covers the panic region at some collection offset')
            self.assertGreaterEqual(panic_size, EMBEDDED_PANIC_HEADER_SIZE, name)
            self.assertLessEqual(panic_size, PRAM_SIZE, name)

    def test_region_is_out_of_below_4g_reach(self):
        self.assertGreaterEqual(PRAM_BASE, 1 << 32, 'PianoDspMemory.h: DSP addresses are 32-bit, region0 only')
        self.assertGreater(PRAM_BASE, SUBSYSTEM_BAND[1], 'the DT subsystem band owns 0x9b000000..0x9ee00000')
        for name in ('k27-adt.toml', 'k273-adt.toml'):
            _, _, retained = identity_values(name)
            for role in ('cvp', 'reset-reason'):
                base, size = retained.get(f'{role}-base'), retained.get(f'{role}-size')
                if base is not None:
                    self.assertLess(base + (size or 0), 1 << 32, f'{name}: /chosen {role} is below 4 GiB')

    def test_every_ram_profile_keeps_the_region_above_every_window(self):
        """The other SKUs (tooling/adt/ram_profiles.py: 8g, 12g; the 16g row is the two tests above): the same contract per
        row, from the table's own values."""
        profiles = load('ram_profiles', TOOLS / 'ram_profiles.py')
        self.assertEqual((profiles.get('16g').pram_base, profiles.PRAM_SIZE), (PRAM_BASE, PRAM_SIZE), 'the 16g row is this file')
        for row in profiles.PROFILES:
            with self.subTest(sku=row.name):
                base, size = row.pram_base, profiles.PRAM_SIZE
                self.assertEqual(base, row.run_top - (2 << 20), 'the top 1 MiB below the run top less 2 MiB')
                self.assertGreaterEqual(base, profiles.RUN_BASE)
                self.assertLessEqual(base + size, row.run_top, 'the region is inside the SKU\'s DRAM run')
                self.assertEqual(base % BLOCK, 0)
                self.assertGreaterEqual(size, EMBEDDED_PANIC_HEADER_SIZE)
                self.assertLessEqual(0x100000, size, 'embedded-panic-log-size (both identity tomls)')
                self.assertLess(profiles.RUN_BASE + (BLOCK - 1) + row.owned, base,
                                'the window covers the panic region at some collection offset')
                self.assertGreater(base, SUBSYSTEM_BAND[1])


class PanicPramGenerated(unittest.TestCase):
    """The generated ADT bytes, when this host can run the generator."""

    def setUp(self):
        if not research_ready():
            self.skipTest(f'no dtc or research tree at {RESEARCH}: the generated-ADT checks need them')
        self.tmp = tempfile.TemporaryDirectory(prefix='panic-pram-')
        self.addCleanup(self.tmp.cleanup)

    def pram_of(self, tree):
        pram = [node for node in children(tree) if node['name'].rstrip(b'\0') == b'pram']
        self.assertEqual(len(pram), 1, 'exactly one root /pram')
        reg = pram[0]['reg']
        self.assertEqual(len(reg), 16, 'check_for_panic_log demands reg = 2 * sizeof(uintptr_t)')
        return struct.unpack('<QQ', reg)

    def chosen_of(self, tree):
        return next(node for node in children(tree) if node['name'].rstrip(b'\0') == b'chosen')

    def assert_panic_region(self, adt_path, identity):
        tree = adt_dump().parse_tree(adt_path.read_bytes())
        base, size = self.pram_of(tree)
        self.assertEqual((base, size), (PRAM_BASE, PRAM_SIZE))
        chosen = self.chosen_of(tree)
        window, panic_size, _ = identity_values(identity)
        self.assertEqual(chosen['embedded-panic-log-size'], struct.pack('<I', panic_size))
        self.assertEqual(chosen['darwinboot-memory-size'], struct.pack('<Q', window))
        dram_base, = struct.unpack('<Q', chosen['dram-base'])
        dram_size, = struct.unpack('<Q', chosen['dram-size'])
        self.assertLessEqual(dram_base, PRAM_BASE)
        self.assertLessEqual(PRAM_BASE + PRAM_SIZE, dram_base + dram_size)
        # The image builder's gates (build-k273-esp.py): the window it records, no GpuAddon slot.
        common = load('persist_common', DEVICE / 'tooling/persist/common.py')
        self.assertEqual(common.adt_ram_window(adt_path), window)
        self.assertFalse(common.adt_addon_slot(adt_path))
        return adt_path

    def test_k273_identity(self):
        adt = Path(self.tmp.name) / 'k273.adt'
        build_adt(adt, ('--identity', 'configs/k273-adt.toml'))
        self.assert_panic_region(adt, 'k273-adt.toml')

    def test_default_identity_and_builder_window_check(self):
        adt = Path(self.tmp.name) / 'k27.adt'
        build_adt(adt)
        self.assert_panic_region(adt, 'k27-adt.toml')
        # check-ram-window.py: the recipe's ADT verify against a minimal collection at block offset 0 and an FD with
        # the 0001 DarwinBoot bound (the <fd>.ram-window stamp, tooling/firmware/build-fd.sh).
        header = struct.pack('<8I', 0xfeedfacf, 0x0100000c, 0, 12, 1, 72, 0, 0)
        segment = struct.pack('<II16sQQQQiiii', 0x19, 72, b'__TEXT', 0x100000000, 0x4000, 0, 0, 5, 5, 0, 0)
        kc = Path(self.tmp.name) / 'minimal.kc'
        kc.write_bytes(header + segment)
        fd = Path(self.tmp.name) / 'piano.fd'
        fd.write_bytes(b'fixture')
        import hashlib
        stamp = Path(str(fd) + '.ram-window')
        stamp.write_text(f'{hashlib.sha256(fd.read_bytes()).hexdigest()} 0x340000000')
        result = subprocess.run([sys.executable, str(TOOLS / 'check-ram-window.py'), '--adt', str(adt),
                                 '--kc', str(kc), '--fd', str(fd)], capture_output=True, text=True, cwd=DEVICE)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(f'window {RUN[0]:#x}..', result.stdout, 'the printed window line names the run base')

    def test_other_sku_adts_keep_the_panic_region_their_own(self):
        """--ram 12g / --ram 8g (tooling/adt/ram_profiles.py; neither verified on a real unit), both identity tables: /pram at
        the SKU's run top less 2 MiB, the window and the ADT's DRAM the SKU's; embedded-panic-log-size unchanged."""
        profiles = load('ram_profiles', TOOLS / 'ram_profiles.py')
        common = load('persist_common', DEVICE / 'tooling/persist/common.py')
        for identity in ('k27-adt.toml', 'k273-adt.toml'):
            for name in ('12g', '8g'):
                row = profiles.get(name)
                with self.subTest(identity=identity, sku=name):
                    adt = Path(self.tmp.name) / f'{identity}-{name}.adt'
                    build_adt(adt, ('--identity', f'configs/{identity}', '--ram', name))
                    tree = adt_dump().parse_tree(adt.read_bytes())
                    self.assertEqual(self.pram_of(tree), (row.pram_base, PRAM_SIZE))
                    chosen = self.chosen_of(tree)
                    _, panic_size, _ = identity_values(identity)
                    self.assertEqual(chosen['darwinboot-memory-size'], struct.pack('<Q', row.owned))
                    self.assertEqual(chosen['embedded-panic-log-size'], struct.pack('<I', panic_size))
                    self.assertEqual(struct.unpack('<QQ', chosen['dram-base'] + chosen['dram-size']),
                                     (profiles.RUN_BASE, row.run))
                    self.assertEqual(common.adt_ram_window(adt.read_bytes()), row.owned)


if __name__ == '__main__':
    unittest.main()
