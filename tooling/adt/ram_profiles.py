#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The RAM SKU table (8 GB, 12 GB, 16 GB): the one place the numbers of a RAM profile live (REA-12g-ram-profile.md, 2026-12-07).

Every SM8750 piano map seen has its hole-free DRAM run from RUN_BASE (0x8c0000000) to the DDR top, and the top moves with the SKU:

  name  DDR top       run     XNU window (owned)      /pram        GPU cap    status
  16g   0xc00000000   13 GiB  0x33fc00000 = 13308 MiB  0xbffe00000  10240 MiB  measured (pad1's running DT; boots on both units)
  12g   0xb00000000    9 GiB  0x23fc00000 =  9212 MiB  0xaffe00000   6144 MiB  inferred: the SM8750 12 GB maps on disk (2+4+6 GiB)
  8g    0xa00000000    5 GiB  0x13fc00000 =  5116 MiB  0x9ffe00000   2048 MiB  inferred by arithmetic only: no 8 GB map was ever read

The rules (the 16g row reproduces today's literals exactly: that is the table's own regression test):
  owned       run - 4 MiB: /pram (1 MiB, run top - 2 MiB) and the kernel collection's offset in its 2 MiB block (configs/k27-adt.toml)
  pram        run top - 2 MiB: the panic region XNU maps at every boot (check_for_panic_log)
  gpu cap     window - 3068 MiB (the margin the 16 GB release kept outside the cap: 13308 - 10240), to the GiB, at least 1024
  8g's top    every SM8750 map on disk ends its high DRAM at 0x800000000 + the nominal class (16 GB piano and Odin 3: 0xc00000000;
              12 GB 13T and Ace 6: 0xb00000000), so 8 GB ends at 0xa00000000 and its run is 0x140000000 = 5120 MiB.

Why the 8 GB row's other budgets need no value of their own (stated per item; all of it is host reasoning, none of it ran on a unit):
  DarwinBoot  a request at or below 8 GiB is never shrunk (DarwinWindowFit: the floor is the shrink floor), it must fit whole:
              5116 + 4 MiB = the run exactly, so UEFI's own pages at the top of DRAM have the same 4 MiB they have on 16g; if they
              take more, no run holds the request and DarwinBoot draws no window (a refusal, never a wrong window).
  k27 0051    bootstrap table 2 + 2 x regions: 12 of 48 pages at 5 GiB (20 at 9, 28 at 13).
  k27 0052    the zone map is VA, about 3/8 of RAM below its 8 GiB cap: it scales by itself.
  NativeRamBlock (RAM boots)  volatile Data: a quarter of the window (1279 MiB), a sixth reserved (852 MiB), both capped at 2 GiB.
  kt_fixed_zones=120   the fixed kalloc_type zone budget (osfmk/kern/kalloc.c): a count of zones, not of RAM.
  vm_compression_limit=1572864   compressor pool of 1572864 4 KiB pages = 6 GiB (vm_compressor.c): a lazily filled pool's limit,
              above the whole 5116 MiB window, so it caps nothing there, as upstream's own 16 x max_mem default caps nothing below 8 GiB.
  k27 0124    idle compressor: absolute 3200 / 1024 MiB budgets behind a max_mem > 4 GiB gate (5116 MiB passes it).
  k27 0123    4 KiB free-page limits: 27 / 55 / 64 MiB in pages, not of RAM.
  audit-ram16g-owners.py   every slab it audits (CMA, DXE, FD, KERNEL, DXETAIL) is below 4 GiB: the same on every SKU, and its reviewed
              digests (dts/piano.dts, ...) are untouched: an 8g / 12g ADT rewrites the compiled dtb's reg, never the DTS.

Detection ("the DDR size the boot chain reports"): XBL trains the DDR and writes the SMEM RAM-partition table; ABL builds /memory and
/ddr-regions from it in the device tree it boots. On Android without root:
  adb shell cat /sys/firmware/devicetree/base/memory/reg > memory-reg.bin
  python3 tooling/adt/ram_profiles.py --dt-reg memory-reg.bin --out out/ram-<serial>.json
The run top is the end of the /memory range that holds RUN_BASE. The profile is the row with that top; a DDR top above every row's takes
the largest row (its run contains the 16 GB one: the 24 GB reference unit boots 16g); anything else is REFUSED (exit 2) with the measured
top printed. --meminfo and --ddr-reg are cross-checks (the nominal class): a disagreement refuses too, it is never averaged.
The unit fact is two fields, `ram_profile` and `ram_run_top`, in the JSON --out writes and in tooling/persist/unit_probe.py's profile.

    ram_profiles.py --dt-reg FILE [--cells A S] [--ddr-reg FILE ...] [--meminfo FILE] [--out UNIT.json]
    ram_profiles.py --iomem FILE | --unit-top HEX      (the same from /proc/iomem or a known top)
    ram_profiles.py --adt ADT                          the profile an ADT carries, and whether it is consistent (exit 1 if not)
    ram_profiles.py --show [NAME]                      the table
"""
import argparse
import importlib.util
import json
import re
import struct
import sys
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[2]

RUN_BASE = 0x8c0000000            # the hole-free run starts here on every map seen (16 GB unit measured; 13T and Ace 6 12 GB)
HEADROOM = 4 << 20                # /pram (1 MiB) + the kernel collection's 2 MiB block offset
PRAM_SIZE = 1 << 20
PRAM_BELOW_TOP = 2 << 20
BLOCK = 2 << 20                   # DarwinBoot's window block
WINDOW_MIN, WINDOW_MAX = 0x10000000, 0x340000000   # WindowSize.h DarwinWindowSizeValid
BOOTSTRAP_PAGES = 48              # k27 0051: 2 + 2 x (1 GiB regions) used
GPU_FREE_MIB = 3068               # 13308 - 10240: outside the GPU cap on the 16 GB release (report-gpu-cap-owner-10g.md)
MIB, GIB = 1 << 20, 1 << 30
DEFAULT = '16g'
RAM_CLASSES_GIB = (8, 12, 16, 24)
RAM_TOLERANCE_GIB = 2.0           # MemTotal is below the nominal class (16 GB unit: 14.98 GiB)
HIGH_DRAM_BASE = 0x800000000      # DDR top = this + the nominal class, on every SM8750 map on disk


class Unknown(ValueError):
    """A RAM size no row describes (the tools exit 2 with the message and the measured top)."""


class Profile:
    """One SKU row. Everything is derived from the run; nothing is stored twice."""

    def __init__(self, name, gib, run, measured, source):
        self.name = name                # '8g' | '12g' | '16g': the --ram value
        self.gib = gib                  # the nominal class
        self.run = run                  # bytes of the hole-free run RUN_BASE..run_top
        self.measured = measured        # a unit's own DT gave this top (False: the installer wants --unverified-ram)
        self.source = source

    @property
    def run_top(self):
        return RUN_BASE + self.run

    @property
    def owned(self):
        """XNU's window request (/chosen darwinboot-memory-size, owned_memory_size)."""
        return self.run - HEADROOM

    @property
    def window_mib(self):
        return self.owned >> 20

    @property
    def pram_base(self):
        return self.run_top - PRAM_BELOW_TOP

    @property
    def gpu_cap_mib(self):
        """piano-gpu-mem-cap-mib: the window less GPU_FREE_MIB, rounded to the GiB, never below 1 GiB."""
        return max(1024, (self.window_mib - GPU_FREE_MIB + 512) // 1024 * 1024)

    @property
    def bootstrap_pages(self):
        """k27 0051's table at the worst kernel collection offset (just under 2 MiB into its block)."""
        start = RUN_BASE + BLOCK - 1
        return 2 + 2 * ((start + self.owned - 1) // GIB - start // GIB + 1)

    def fits(self, unit_run_top):
        """The unit's DDR run reaches this row's top (None: nothing is known, so nothing fits)."""
        return unit_run_top is not None and self.run_top <= unit_run_top

    def as_dict(self):
        return {'ram_profile': self.name, 'ram_gib': self.gib, 'ram_measured': self.measured,
                'dram_base': hex(RUN_BASE), 'dram_size': hex(self.run), 'run_top': hex(self.run_top),
                'window_bytes': hex(self.owned), 'window_mib': self.window_mib,
                'pram_base': hex(self.pram_base), 'gpu_cap_mib': self.gpu_cap_mib,
                'bootstrap_pages': self.bootstrap_pages, 'source': self.source}

    def __repr__(self):
        return f'Profile({self.name})'


PROFILES = (
    Profile('8g', 8, 0x140000000, False,
            'inferred by arithmetic: no 8 GB piano map was ever read (DDR top = 0x800000000 + the class)'),
    Profile('12g', 12, 0x240000000, False,
            'inferred: the SM8750 12 GB maps on disk (DDR regions 2+4+6 GiB, run 0x8c0000000..0xb00000000)'),
    Profile('16g', 16, 0x340000000, True,
            'measured: the reference unit\'s running DT (docs/hyp-evidence/memory-map-running-dt.txt); both units boot it'),
)
BY_NAME = {p.name: p for p in PROFILES}
LARGEST = max(PROFILES, key=lambda p: p.run)
TABLE_JSON = 'ram_profile'


def names():
    return tuple(p.name for p in PROFILES)


def get(name):
    """The row NAME ('8g', '12g', '16g'), else None."""
    return BY_NAME.get(name)


def require(name):
    """The row NAME, or Unknown naming the table (an argparse choices list would hide the reason)."""
    profile = get(name)
    if profile is None:
        raise Unknown(f'RAM profile {name!r}: unknown (known: {", ".join(names())})')
    return profile


def of_window(window):
    """The row whose XNU window is WINDOW bytes, else None (no profile: a --ram-window test ADT, or no request)."""
    return next((p for p in PROFILES if p.owned == window), None)


def of_dram(base, size):
    """The row whose DRAM range is BASE + SIZE, else None."""
    return next((p for p in PROFILES if (base, size) == (RUN_BASE, p.run)), None)


def run_top_of(banks):
    """The DDR top the unit's own memory ranges give: the end of the merged range [start, end) that holds RUN_BASE, else None
    (no range holds the run base: a map this table does not know, or the ranges are not DRAM). ABL's /memory splits the run
    where the DDR regions meet (the 16 GB unit's: 0x8c0000000..0xa00000000 and 0xa00000000..0xc00000000), so the ranges are
    merged first: both describe one hole-free run."""
    ends = [end for start, end in merge(banks) if start <= RUN_BASE < end]
    return max(ends) if ends else None


def ram_class_of(memtotal_kib):
    """The nominal class MemTotal comes closest to (detect-unit.py's rule: within RAM_TOLERANCE_GIB), else None."""
    if not memtotal_kib:
        return None
    gib = memtotal_kib / 2 ** 20
    nominal = min(RAM_CLASSES_GIB, key=lambda r: abs(r - gib))
    return nominal if abs(nominal - gib) <= RAM_TOLERANCE_GIB else None


def detect(run_top, memtotal_kib=None, ddr_bytes=None, class_gib=None):
    """The profile for a unit whose DDR run ends at RUN_TOP: (profile or None, how it was found, problems).
    An exact top is that row; a top above every row's takes the largest row (its run contains that one); anything else is no
    profile. MemTotal's class, the ddr-regions' sum and a RAM class already read (unit_probe.py) are cross-checks: a
    disagreement is a problem (the two views disagree)."""
    problems = []
    if run_top is None:
        return None, 'no DDR run top was read', ['no RAM fact: read the unit\'s /memory/reg (ram_profiles.py --dt-reg)']
    if run_top % BLOCK:
        problems.append(f'DDR run top {run_top:#x} is not in 2 MiB steps: not a DRAM boundary this table knows')
    profile = next((p for p in PROFILES if p.run_top == run_top), None)
    if profile is not None:
        how = f'the unit\'s DDR run ends at {run_top:#x}'
    elif run_top > LARGEST.run_top:
        profile, how = LARGEST, f'DDR top {run_top:#x} is above {LARGEST.name}\'s {LARGEST.run_top:#x}: that row fits'
    else:
        low = max((p for p in PROFILES if p.run_top < run_top), key=lambda p: p.run_top, default=None)
        return None, f'DDR run top {run_top:#x}', problems + [
            f'DDR run top {run_top:#x} is no RAM profile: it is {f"between {low.name}\'s {low.run_top:#x} and " if low else "below "}'
            f'{next(p for p in PROFILES if p.run_top > run_top).run_top:#x} (known tops: '
            + ', '.join(f'{p.name} {p.run_top:#x}' for p in PROFILES) + ')']
    for label, gib in (('MemTotal', ram_class_of(memtotal_kib)), ('ddr-regions', ddr_bytes >> 30 if ddr_bytes else None),
                       ('the RAM class', class_gib)):
        if gib is None:
            continue
        if gib != profile.gib and not (profile is LARGEST and gib > profile.gib):
            problems.append(f'{label} says {gib} GiB but the DDR run top says {profile.gib} GiB ({profile.name}): the two views '
                            'disagree: re-probe, never average')
    return profile, how, problems


def dt_reg_pairs(data, address_cells=2, size_cells=2):
    """/sys/firmware/devicetree/base/memory/reg as raw bytes: big-endian cells, (address, size) pairs -> merged [start, end) ranges."""
    data = bytes(data)
    cell, stride = 4, 4 * (address_cells + size_cells)
    if not data or len(data) % stride:
        raise ValueError(f'reg is {len(data)} bytes: not a whole number of {address_cells}+{size_cells} cells')
    pairs = []
    for at in range(0, len(data), stride):
        address = int.from_bytes(data[at:at + 4 * address_cells], 'big')
        size = int.from_bytes(data[at + 4 * address_cells:at + stride], 'big')
        if size:
            pairs.append([address, address + size])
    return merge(pairs)


def merge(intervals):
    out = []
    for a, b in sorted(intervals):
        if a >= b:
            continue
        if out and a <= out[-1][1]:
            out[-1][1] = max(b, out[-1][1])
        else:
            out.append([a, b])
    return out


def iomem_banks(text):
    """/proc/iomem: the merged 'System RAM' ranges (the addresses are zeroes without root)."""
    rows = [(int(m.group(1), 16), int(m.group(2), 16) + 1) for m in
            re.finditer(r'^\s*([0-9a-f]+)-([0-9a-f]+) : System RAM$', text, re.M)]
    return merge(rows)


def adt_facts(adt):
    """(dram_base, dram_size, window or None, pram_base, pram_size or None) of an ADT file or bytes."""
    spec = importlib.util.spec_from_file_location('adt_dump', Path(__file__).resolve().parent / 'adt-dump.py')
    dump = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(dump)
    data = Path(adt).read_bytes() if isinstance(adt, (str, Path)) else bytes(adt)
    _, children = dump.parse_tree(data)
    facts = {}
    for props, _ in children:
        named = dict(props)
        name = named.get('name', b'').rstrip(b'\0')
        if name == b'chosen':
            for key in ('dram-base', 'dram-size'):
                if len(named.get(key, b'')) != 8:
                    raise ValueError(f'the ADT\'s /chosen {key} is missing or not 8 bytes')
            facts['dram_base'], facts['dram_size'] = struct.unpack('<Q', named['dram-base'])[0], struct.unpack('<Q', named['dram-size'])[0]
            if 'darwinboot-memory-size' in named:
                facts['window'] = struct.unpack('<Q', named['darwinboot-memory-size'])[0]
        elif name == b'pram' and len(named.get('reg', b'')) == 16:
            facts['pram_base'], facts['pram_size'] = struct.unpack('<QQ', named['reg'])
    if 'dram_base' not in facts:
        raise ValueError('the ADT has no /chosen dram-base/dram-size')
    return facts


def profile_of_adt(adt):
    """(profile or None, problems): the row an ADT's DRAM range names, and whether its window and /pram are that row's."""
    facts = adt_facts(adt)
    profile = of_dram(facts['dram_base'], facts['dram_size'])
    if profile is None:
        return None, [f'DRAM {facts["dram_base"]:#x} + {facts["dram_size"]:#x} is no RAM profile\'s run']
    problems = []
    if facts.get('window') != profile.owned:
        problems.append(f'window {facts.get("window")} is not {profile.name}\'s {profile.window_mib} MiB ({profile.owned:#x})')
    if facts.get('pram_base') != profile.pram_base:
        problems.append(f'/pram at {facts.get("pram_base")} is not {profile.name}\'s {profile.pram_base:#x}')
    return profile, problems


def window_profile(window, adt):
    """The RAM profile a builder or the installer takes for an ADT asking for WINDOW bytes: None when the window is no row's
    (a --ram-window test ADT, or no request: nothing is profile-driven), else that row — but only once profile_of_adt has
    confirmed the ADT's WHOLE geometry is that row's. /chosen dram-size and /pram must be the window's row's too: an ADT made
    with `--ram 16g --ram-window 0x23fc00000` asks for 12g's window over the 16 GB run and /pram, and taken by its window
    alone it passes a 12 GB unit's fit check with its /pram above that unit's DDR top. ValueError names what is another
    row's — or missing: an ADT that carries no /chosen dram-base/dram-size cannot be checked, so it is not taken."""
    row = of_window(window)
    if row is None:
        return None
    by_dram, problems = profile_of_adt(adt)
    if by_dram is None:
        raise ValueError(f'the window {window:#x} is {row.name}\'s, but the ADT\'s DRAM is no RAM profile\'s run: '
                         + '; '.join(problems))
    if by_dram is not row:
        problems.append(f'the window is {row.name}\'s but the DRAM run is {by_dram.name}\'s')
    if problems:
        raise ValueError(f'a {row.name} window over another SKU\'s geometry: ' + '; '.join(problems))
    return row


def status(profile):
    return 'measured on a unit' if profile.measured else 'NOT verified on a real unit'


def show(name='all'):
    """The table (one row with NAME), as text."""
    rows = [p for p in PROFILES if name in ('all', p.name)]
    if not rows:
        raise Unknown(f'RAM profile {name!r}: unknown (known: {", ".join(names())})')
    lines = ['name  DDR top       run        XNU window (owned)      /pram        GPU cap     k27 0051 pages  status']
    for p in rows:
        lines.append(f'{p.name:<5} {p.run_top:#012x}  {p.run >> 30:>2} GiB     {p.owned:#x} = {p.window_mib:>5} MiB  '
                     f'{p.pram_base:#011x}  {p.gpu_cap_mib:>5} MiB  {p.bootstrap_pages:>2} of {BOOTSTRAP_PAGES}       {status(p)}')
    return '\n'.join(lines)


def unit_fact(profile, run_top, how, problems=()):
    """The two fields every unit profile carries for RAM (`ram_profile`, `ram_run_top`) and how they were found."""
    fact = {'ram_profile': profile.name if profile else None, 'ram_run_top': run_top, 'ram_profile_source': how,
            'ram_measured': profile.measured if profile else None, 'ram_verified': 'no (not verified on a real unit)'}
    if profile is None:
        fact['ram_refused'] = list(problems)
    return fact


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--dt-reg', type=Path, help='raw /sys/firmware/devicetree/base/memory/reg of the unit (adb shell cat: no root needed)')
    p.add_argument('--cells', type=int, nargs=2, default=(2, 2), metavar=('ADDRESS', 'SIZE'), help='the reg cells (piano: 2 2)')
    p.add_argument('--ddr-reg', type=Path, nargs='*', default=[], help='raw ddr-regions/regionN/reg files: the class cross-check')
    p.add_argument('--iomem', type=Path, help='a saved /proc/iomem (its addresses are zeroes without root)')
    p.add_argument('--meminfo', type=Path, help='a saved /proc/meminfo: the class cross-check')
    p.add_argument('--unit-top', type=lambda v: int(v, 0), help='a DDR run top already read (bytes)')
    p.add_argument('--adt', type=Path, help='the profile an ADT carries, and whether its window and /pram are that row\'s')
    p.add_argument('--out', type=Path, help='write the unit\'s RAM fact JSON here (ram_profile, ram_run_top)')
    p.add_argument('--show', nargs='?', const='all', metavar='NAME', help='print the table (or one row) and exit')
    a = p.parse_args()
    if a.show:
        try:
            print(show(a.show))
        except Unknown as error:
            sys.exit(str(error))
        return 0
    if a.adt:
        try:
            profile, problems = profile_of_adt(a.adt)
        except (OSError, ValueError) as error:
            sys.exit(str(error))
        for problem in problems:
            print('PROBLEM: ' + problem)
        print(f'{a.adt.name}: ' + (f'RAM profile {profile.name} ({status(profile)})' if profile and not problems else
                                   f'no consistent RAM profile ({profile.name})' if profile else 'no RAM profile'))
        return 1 if problems or profile is None else 0
    given = [source for source, value in (('--dt-reg', a.dt_reg), ('--iomem', a.iomem), ('--unit-top', a.unit_top)) if value]
    if len(given) != 1:
        p.error('exactly one of --dt-reg / --iomem / --unit-top (else --adt or --show)')
    memtotal = ddr_bytes = None
    try:
        if given[0] == '--dt-reg':
            run_top, where = run_top_of(dt_reg_pairs(a.dt_reg.read_bytes(), *a.cells)), 'from /memory/reg'
        elif given[0] == '--iomem':
            run_top, where = run_top_of(iomem_banks(a.iomem.read_text())), 'from /proc/iomem'
        else:
            run_top, where = a.unit_top, 'a given top'
        if a.meminfo:
            m = re.search(r'^MemTotal:\s+(\d+)\s+kB$', a.meminfo.read_text(errors='replace'), re.M)
            memtotal = int(m.group(1)) if m else None
        for path in a.ddr_reg:
            ddr_bytes = (ddr_bytes or 0) + sum(end - start for start, end in dt_reg_pairs(path.read_bytes(), *a.cells))
    except (OSError, ValueError) as error:
        sys.exit(str(error))
    profile, how, problems = detect(run_top, memtotal, ddr_bytes)
    if profile is None or problems:
        # No row for this top, or a cross-check that disagrees: the JSON leaves ram_profile None and says why.
        for problem in problems:
            print('PROBLEM: ' + problem)
        why = problems[-1] if profile is None else f'{how}: ' + '; '.join(problems)
        print(f'REFUSED: {why}', file=sys.stderr)
        if a.out:
            a.out.parent.mkdir(parents=True, exist_ok=True)
            a.out.write_text(json.dumps(unit_fact(None, run_top, how, problems), indent=1, sort_keys=True) + '\n')
        return 2
    if a.out:
        a.out.parent.mkdir(parents=True, exist_ok=True)
        a.out.write_text(json.dumps(unit_fact(profile, run_top, how), indent=1, sort_keys=True) + '\n')
    print(f'DDR run top {run_top:#x} ({where}): RAM profile {profile.name}: window {profile.window_mib} MiB, '
          f'/pram {profile.pram_base:#x}, GPU cap {profile.gpu_cap_mib} MiB; {status(profile)}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
