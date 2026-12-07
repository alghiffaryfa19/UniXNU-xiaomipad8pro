#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Origin: adapted from yzddmr6/onepluspad-2pro-macos (op2 study §4 #2, "Generic RAM installer with per-unit
# memory-map extraction"): the verify-before-write discipline of its tools/installer/{layout,main}.py and the
# live-DDR-map extraction of tools/erhai-memory.py (both BSD-2-Clause-Patent), re-expressed for UniXNU-piano's
# tablet.sh map, single-pool layouts and tooling/persist tooling.
"""The live-unit probe (LAYOUT.md stage 1, tablet side): parse a unit's live probe output into a normalized,
validated UnitProfile and emit the exact layout overrides the install steps use — instead of any hard-coded
per-unit pin (common.ESP_FIRST is the cautionary example: it pins LBA 71527424 while the cutover pad1 unit's
ESP has lived at LBA 90139648 since the A2 pool move).

Every input is a saved file; nothing here touches a device. The numbers come from what the unit actually
reports, so installing or upgrading ANY unit of the family (16 GB/512 GiB BOE, 24 GB/1 TB CSOT, a future
SKU) is driven by its own geometry:

  unit_probe.py --from-map-file MAP.txt [--serial S] [--panel-vendor V] [--panel-id ID]
                [--seed-gib N] [--out OUT.json]
      MAP.txt is `tablet.sh map` output captured in the maintenance RAM image (maintenance-session: `map`).
      The enrichment flags add what the map cannot see (serial, panel, the pool's Data seed).

  unit_probe.py --from-json PROBE.json [--out OUT.json]
      PROBE.json carries the raw probe sections directly: {"serial", "map" (the map text), "fastboot"
      (`fastboot getvar all` text), "dram" ({"iomem_text": `cat /proc/iomem`} | {"dt_reg": [hex u64s]}
      (the `/sys/firmware/devicetree/base/memory` reg) | {"banks": [[a,b]..], "carved_out": [[a,b]..]}),
      "panel" ({"vendor": "BOE"|"CSOT", "panel_id"}), "seed_gib", "layout_spec" (a triple-os spec, when the
      unit was installed from one).

  unit_probe.py --from-json UNIT.json --check-plan PLAN.json
      Verify a write-plan JSON (write-plan-pad2.py's shape) against the *probed* unit: every write must sit
      inside one of the unit's own probed partitions, never below the Android prefix or in `userdata`, and
      the plan's esp_args must equal the probed geometry. This is the gate that kills ESP_FIRST-style
      staleness: a plan built against another unit's numbers refuses here.

Refusals (exit 2) are fatal safety facts: not 4 KiB-native, LUN 0 mounted, the Android partitions #1..#33
moved (userdata no longer starts at LBA 3632128), a partition below or overlapping another, an ESP below
1 GiB or misaligned, a pool partition outside LUN 0's usable range, a phase-a table that the size rule does
not reproduce, a getvar partition size that disagrees with the map. Non-fatal facts land in "issues" (the
panel vendor is unknown, the RAM class is outside the measured set, the Data seed is unknown so
data_store_lba stays null). The profile JSON is deterministic (sorted keys, lists only): building it from
the same probe twice, or from its own round trip, gives the same bytes.

Privacy: a profile names a serial — keep it out of the repository (private/ or a scratch dir; the committed
tests use synthetic serials only).
"""
import argparse
import importlib.util
import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402

D = common.DEVICE
B = common.LBA
GIB = 1 << 30
USERDATA_FIRST = 3632128          # stock start (kept: `super` #33 ends at 3632127) — the Android prefix's end
ESP_MIN_BLOCKS = 262144           # 1 GiB: the ESP floor
ESP_ALIGN = 1024                  # 4 MiB: the loosest start boundary an installed ESP uses (pad2: 8 MiB)
RESERVE_BLOCKS = 262144           # 1 GiB the pool keeps at its partition's end (the bound store's reserve)
RAM_CLASSES_GIB = (8, 12, 16, 24)
RAM_TOLERANCE_GIB = 2.0
PANEL_VENDORS = ('BOE', 'CSOT')
# tablet.sh map's probe names, split by where tablet.sh itself looks for them (its `disk=$l` case): the
# LUN 0 group is refused when its node is not LUN 0's; the any-disk group is a LUN 0 partition only when
# its node says so, otherwise it belongs to another LUN and is recorded, not judged.
LUN0_PARTS = ('linux_rootfs', 'linux_data', 'macos_root', 'macos_data', 'esp',
              'macos_root_a', 'macos_root_b', 'macos_store', 'linux_area', 'userdata')
ANY_DISK_PARTS = ('boot_a', 'boot_b', 'vendor_boot_a', 'init_boot_a', 'shared_data')
POOL_KINDS = {'macos_data': 'single-pool', 'macos_store': 'phase-a'}
POOL_NAMES = ('macos_data', 'macos_store', 'macos_root', 'macos_root_a', 'macos_root_b',
              'linux_rootfs', 'linux_data', 'linux_area', 'shared_data', 'esp')


class Refused(ValueError):
    """A fatal probe fact (the tool exits 2 with the message)."""


def _layout():
    spec = importlib.util.spec_from_file_location('layout_pad2', D / 'tooling/persist/layout_pad2.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def parse_map(text):
    """`tablet.sh map` output: key=value lines, partitions as `name=node start size` (512-byte units) or
    `name=none`. Returns {lun0, block_size, bytes, mounted, parts: {name: [node, start512, size512]},
    other_luns: {name: node}}. Unknown key=value lines are ignored (a newer tablet.sh may add keys)."""
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    kv, parts = {}, {}
    for line in lines:
        if line.startswith('error='):
            raise Refused(f'tablet.sh map failed: {line[len("error="):]}')
        fields = line.split()
        # tablet.sh prints a partition as `name=node start size` (512-byte units) and a miss as `name=none`.
        if len(fields) == 3 and '=' in fields[0] and re.fullmatch(r'[a-z_0-9]+=sd[a-z]+[0-9]+', fields[0]):
            name, _, node = fields[0].partition('=')
            parts[name] = [node, int(fields[1]), int(fields[2])]
            continue
        m = re.fullmatch(r'([a-z_0-9]+)=(.*)', line)
        if m and m.group(2) != 'none':
            kv[m.group(1)] = m.group(2)
    for key in ('lun0', 'lun0_block_size', 'lun0_bytes', 'mounted'):
        if key not in kv:
            raise Refused(f'the map has no {key}= line: not tablet.sh map output')
    lun0 = kv['lun0']
    if not re.fullmatch(r'sd[a-z]+', lun0):
        raise Refused(f'lun0 node {lun0!r}: expected sdX')
    block_size, total, mounted = int(kv['lun0_block_size']), int(kv['lun0_bytes']), int(kv['mounted'])
    if block_size != B:
        raise Refused(f'LUN 0 logical block size {block_size}: the piano layouts are 4096-byte native')
    if total <= 0 or total % B:
        raise Refused(f'LUN 0 size {total}: not a whole number of 4096-byte blocks')
    if mounted:
        raise Refused(f'{mounted} sd* partitions are mounted: probe an idle maintenance image, '
                      'a mounted disk snapshots nothing consistent')
    for name, row in parts.items():
        if name in LUN0_PARTS and not _is_node_of(row[0], lun0):
            raise Refused(f'LUN 0 partition {name} is on node {row[0]!r}, not on LUN 0 ({lun0}): '
                          'the LUN 0 group of tablet.sh map must be LUN 0\'s own entries')
    return {'lun0': lun0, 'block_size': block_size, 'bytes': total, 'mounted': mounted, 'parts': parts,
            'other_luns': {name: row[0] for name, row in parts.items()
                           if name in ANY_DISK_PARTS and not _is_node_of(row[0], lun0)}}


def parse_getvar(text):
    """`fastboot getvar all` (stdout or stderr): '(bootloader) partition-size:userdata: 0xF2853FB000'."""
    out = {}
    for line in text.splitlines():
        line = line.strip()
        if line.startswith('(bootloader) '):
            line = line[len('(bootloader) '):]
        if not line or ':' not in line or line.startswith(('(bootloader)', 'OKAY', 'Finished', 'Total time')):
            continue
        key, _, value = line.rpartition(':')
        out[key.strip()] = value.strip()
    return out


def parse_iomem(text):
    """/proc/iomem: '00000000-00000000 : System RAM' with nested indented non-RAM reservations. The banks
    are the merged System RAM ranges; every other entry fully inside a bank is a carve-out. MMIO outside
    the banks is ignored."""
    rows = [(int(m.group(1), 16), int(m.group(2), 16), m.group(3).strip())
            for m in re.finditer(r'^\s*([0-9a-f]+)-([0-9a-f]+) : (.+)$', text, re.M)]
    rows = [(a, b + 1, name) for a, b, name in rows if b >= a]
    banks = _merge([[a, b] for a, b, name in rows if name == 'System RAM'])
    carved = _merge([[a, b] for a, b, name in rows if name != 'System RAM' and _inside(a, b, banks)])
    return banks, carved


def dt_reg_pairs(values):
    """/sys/firmware/devicetree/base/memory (and /ddr-regions) reg cells captured as u64s or hex strings:
    an even, positive sequence of [start, end) byte pairs."""
    if isinstance(values, str):
        values = values.split()
    nums = []
    for v in values:
        n = int(v, 16) if isinstance(v, str) else int(v)
        if n < 0:
            raise Refused(f'a reg cell is negative: {v!r}')
        nums.append(n)
    if not nums or len(nums) % 2:
        raise Refused('dt_reg: expected an even number of u64 cells (address, size pairs)')
    return _merge([[nums[i], nums[i] + nums[i + 1]] for i in range(0, len(nums), 2) if nums[i + 1]])


def _merge(intervals):
    out = []
    for a, b in sorted(intervals):
        if a >= b:
            continue
        if out and a <= out[-1][1]:
            out[-1][1] = max(b, out[-1][1])
        else:
            out.append([a, b])
    return out


def _inside(a, b, banks):
    return any(x <= a and b <= y for x, y in banks)


def _is_node_of(node, disk):
    """/dev node is a partition of disk: sda37 of sda yes, sdb3 or sda itself no."""
    return node.startswith(disk) and node[len(disk):].isdigit() and node[len(disk):] != ''


def normalize_dram(spec):
    """The dram section of a probe JSON (or None) into {banks, carved_out, source, total_bytes, ram_gib,
    ram_class_gib}. The banks are physical byte ranges [start, end); the carve-outs are the intervals the
    firmware keeps for itself inside them (the ADT/memory-map's retained set)."""
    if not spec:
        return None
    if not isinstance(spec, dict):
        raise Refused('dram: expected an object')
    source = 'iomem' if 'iomem_text' in spec else 'dt-reg' if 'dt_reg' in spec else 'json'
    if source == 'iomem':
        banks, carved = parse_iomem(str(spec['iomem_text']))
    elif source == 'dt-reg':
        banks, carved = dt_reg_pairs(spec['dt_reg']), _merge(spec.get('carved_out') or [])
    else:
        banks, carved = _merge(spec.get('banks') or []), _merge(spec.get('carved_out') or [])
    if not banks:
        raise Refused('dram: no RAM banks in the probe (iomem_text, dt_reg or banks)')
    for row in (*banks, *carved):
        if any(not isinstance(v, int) or isinstance(v, bool) or not 0 <= v < 1 << 64 for v in row):
            raise Refused('dram: a bank or carve-out endpoint is not a 64-bit byte address')
    for a, b in carved:
        if not _inside(a, b, banks):
            raise Refused(f'dram: carve-out {a:#x}-{b:#x} is not inside a RAM bank')
    total = sum(b - a for a, b in banks)
    gib = total / GIB
    nominal = min(RAM_CLASSES_GIB, key=lambda r: abs(r - gib))
    class_gib = nominal if abs(nominal - gib) <= RAM_TOLERANCE_GIB else None
    # The RAM SKU of the unit (tooling/adt/ram_profiles.py): the end of the range that holds the hole-free run's base is the
    # DDR top, and the table's row with that top is the profile every image of the unit is built for (make-piano-adt.py --ram,
    # build-esp.py --ram). The banks' own class is a cross-check of it. None and an issue when no row describes the top.
    ram = common.ram_profiles()
    run_top = ram.run_top_of(banks)
    ram_profile, ram_how, ram_problems = ram.detect(run_top, class_gib=class_gib)
    # A cross-check that disagrees is no profile: the unit's two views are read again, never averaged.
    usable = ram_profile if ram_profile is not None and not ram_problems else None
    return {'banks': banks, 'carved_out': carved, 'source': source, 'total_bytes': total,
            'ram_gib': round(gib, 2), 'ram_class_gib': class_gib,
            'run_top': run_top, 'ram_profile': usable.name if usable else None, 'ram_how': ram_how,
            'ram_problems': ram_problems}


def normalize_panel(spec, vendor=None, panel_id=None):
    """The panel section (probe JSON or --panel-vendor/--panel-id) into {vendor, panel_id} or None. The
    vendor is normalized upper case; an unknown one is recorded (and lands in issues), never guessed."""
    spec = dict(spec or {})
    if vendor:
        spec['vendor'] = vendor
    if panel_id:
        spec['panel_id'] = panel_id
    if not spec:
        return None
    if not isinstance(spec, dict):
        raise Refused('panel: expected an object')
    out = {}
    if spec.get('vendor'):
        out['vendor'] = str(spec['vendor']).strip().upper()
    if spec.get('panel_id'):
        out['panel_id'] = str(spec['panel_id'])
    return out or None


def classify(parts, blocks, lp):
    """The layout kind of the probed LUN 0: 'stock' (nothing installed: userdata still runs to the end),
    'single-pool' (one APFS pool in macos_data: pad1's cutover layout, a pad2 triple-os, the daily driver)
    or 'phase-a' (the pad2 size rule's A/B roots + macos_store). Refuses combinations that are none of
    them (a macos_store beside a macos_data, an ESP without a pool, a pool without an ESP)."""
    present = [name for name in POOL_NAMES if name in parts]
    pools = [name for name in present if name in POOL_KINDS]
    roots = [name for name in present if name in ('macos_root_a', 'macos_root_b')]
    if not present or present == ['userdata']:
        if 'userdata' not in parts or parts['userdata'][1] + parts['userdata'][2] - 1 < (blocks - 6) * 8:
            raise Refused('no installed partition and userdata does not run to the end of LUN 0: '
                          'neither a stock unit nor a layout this probe knows')
        return 'stock'
    if 'userdata' not in parts:
        raise Refused('installed partitions exist but userdata is gone: the Android prefix cannot be verified')
    if len(pools) > 1:
        raise Refused(f'both {", ".join(pools)} exist: a unit has ONE pool partition')
    if pools and 'esp' not in present:
        raise Refused(f'{pools[0]} exists but the esp does not: a pool layout needs its ESP')
    if not pools and 'esp' in present:
        raise Refused('an esp exists without a pool partition (macos_data or macos_store): no known layout')
    if 'macos_data' in pools and roots:
        raise Refused(f'macos_data beside {", ".join(roots)}: the A/B roots belong to the phase-a layout '
                      'whose pool is macos_store — mix the pool layouts nowhere')
    if 'macos_store' in pools:
        if lp.capacity_of(blocks) is not None:      # any block count of a capacity class, not an exact allowlist
            table = lp.table(blocks)
            got = {name: (row[1] // 8, (row[1] + row[2]) // 8 - 1) for name, row in parts.items()
                   if name in POOL_NAMES and name != 'userdata'}
            want = {e['name']: (e['first'], e['last']) for e in table['entries'] if e['name'] != 'userdata'}
            if got != want:
                raise Refused('the probed phase-a table is not what the size rule builds for '
                              f'{blocks} blocks (capacity {lp.capacity_of(blocks)}): rebuild the unit profile '
                              f'(detect-unit.py) with the current rule\n  probed: {got}\n  rule:   {want}')
        return 'phase-a'
    return 'single-pool'


def validate_geometry(parts, blocks, kind):
    """The safety invariants every layout must satisfy, from the live numbers alone: the Android partitions
    #1..#33 untouched — userdata's whole geometry is checked BEFORE the stock early return (it still starts at
    the stock LBA 3632128 on whole 4 KiB LBAs, and a stock unit runs it through the last usable LBA; a shifted
    prefix, e.g. userdata moved to LBA 4096, is refused for every kind) — then every installed partition after
    userdata's end and inside the
    usable range (first_usable 6 .. LastUsable blocks-6, the GPT's two regions excepted), no overlap, and
    the ESP at least 1 GiB on a 4 MiB boundary (the pad2 rule builds 8 MiB-aligned; pad1's cutover ESP sits
    on a 4 MiB one — the probe accepts both installed conventions, nothing looser)."""
    node, user_start, user_size = parts['userdata']
    if user_size <= 0 or user_start % 8 or user_size % 8:
        raise Refused(f'userdata ({node}): start {user_start} / size {user_size} is not whole 4 KiB LBAs')
    if user_start // 8 != USERDATA_FIRST:
        raise Refused(f'userdata starts at LBA {user_start // 8}, not the stock {USERDATA_FIRST}: the Android '
                      f'partitions #1..#33 are not verifiably untouched — refuse, never guess')
    last_usable = blocks - 6
    if kind == 'stock' and (user_start + user_size) // 8 - 1 != last_usable:
        raise Refused(f'userdata spans LBA {user_start // 8}-{(user_start + user_size) // 8 - 1}: a stock unit '
                      f'runs it through the last usable LBA {last_usable} — a truncated or oversized Android '
                      'prefix is not stock: refuse, never guess')
    if kind == 'stock':
        return
    spans = []
    for name, row in sorted(parts.items()):
        if name not in POOL_NAMES:
            continue
        node, start, size = row
        first, last = start // 8, (start + size) // 8 - 1
        if size <= 0 or start % 8 or size % 8:
            raise Refused(f'{name} ({node}): start {start} / size {size} is not whole 4 KiB LBAs')
        if first < 6 or last > last_usable:
            raise Refused(f'{name} ({node}) spans LBA {first}-{last}: outside the usable range 6-{last_usable}')
        if name != 'userdata' and first <= (user_start + user_size) // 8 - 1:
            raise Refused(f'{name} starts at LBA {first}, inside userdata (up to '
                          f'{(user_start + user_size) // 8 - 1}): a shrunk userdata and an overlapping '
                          'installed partition cannot both be true')
        for other, (o_first, o_last) in spans:
            if first <= o_last and o_first <= last:
                raise Refused(f'{name} (LBA {first}-{last}) overlaps {other} (LBA {o_first}-{o_last})')
        spans.append((name, (first, last)))
    if 'esp' in parts:
        node, start, size = parts['esp']
        if size < ESP_MIN_BLOCKS * 8:
            raise Refused(f'esp ({node}) is {size * 512 / GIB:.2f} GiB: below the 1 GiB floor')
        if (start // 8) % ESP_ALIGN:
            raise Refused(f'esp ({node}) starts at LBA {start // 8}: not {ESP_ALIGN} (4 MiB) aligned')


def overrides_of(kind, parts, blocks, seed_gib, lp, lun0):
    """The exact layout overrides the install steps use — the replacement for every common.ESP_FIRST-style
    pin: the probed ESP's -H and size, and (when the Data seed is known — phase-a knows it from the rule,
    single-pool needs --seed-gib / the profile's seed_gib) the pool's bound-store window the ESP arguments
    pin: data_store_lba = pool last + 1 - reserve - window(seed), the end-derived place (NativeUfs)."""
    ov = {'lun0_blocks': blocks, 'capacity_class': lp.capacity_of(blocks),
          'esp_first': None, 'esp_blocks': None, 'esp_number': None, 'esp_node': None,
          'pool_partition': None, 'pool_first': None, 'pool_last': None,
          'seed_gib': seed_gib, 'window_blocks': None, 'data_store_lba': None, 'store_bounds': None}

    def spans(name):
        node, start, size = parts[name]
        return node, start // 8, (start + size) // 8 - 1
    if kind == 'stock':
        return ov
    if 'esp' in parts:
        node, first, last = spans('esp')
        ov.update(esp_first=first, esp_blocks=last - first + 1, esp_node=node,
                  esp_number=int(node[len(lun0):]))
    pool = next((name for name in ('macos_data', 'macos_store') if name in parts), None)
    if pool:
        node, first, last = spans(pool)
        ov.update(pool_partition=pool, pool_first=first, pool_last=last)
        seed = seed_gib
        if 'macos_store' in parts and lp.capacity_of(blocks) is not None:
            table = lp.table(blocks)
            seed, ov['data_store_lba'] = table['seed_gib'], table['data_store_lba']
            ov['window_blocks'], ov['seed_gib'] = table['window_blocks'], table['seed_gib']
            ov['store_bounds'] = list(table['store_bounds'])
        elif seed:
            window = lp.window_blocks(seed)
            store_last = last + 1 - RESERVE_BLOCKS - 1
            store_first = last + 1 - RESERVE_BLOCKS - window
            if store_first < first:
                raise Refused(f'the seed {seed} GiB window ({window} blocks) does not fit below the 1 GiB '
                              f'reserve inside {pool} (LBA {first}-{last})')
            ov.update(seed_gib=seed, window_blocks=window, data_store_lba=store_first,
                      store_bounds=[store_first, store_last])
    return ov


def build_profile(source, probe, lp, serial=None, panel=None, seed_gib=None):
    """The validated UnitProfile dict from one probe SOURCE ('map-file' or 'json') and its raw sections.
    Fatal facts raise Refused; non-fatal ones collect in the profile's 'issues'."""
    issues = []
    text = probe.get('map')
    if isinstance(text, Path):
        text = text.read_text(errors='replace')
    if not text:
        raise Refused('no map section: --from-json needs the tablet.sh map text (key "map")')
    m = parse_map(text)
    blocks = m['bytes'] // B
    kind = classify(m['parts'], blocks, lp)
    validate_geometry(m['parts'], blocks, kind)
    getvar = parse_getvar(probe.get('fastboot') or '') if isinstance(probe.get('fastboot'), str) \
        else dict(probe.get('fastboot') or {})
    serial = str(serial or probe.get('serial') or getvar.get('serialno') or '').strip().lower()
    if serial and not re.fullmatch(r'[0-9a-f]+', serial):
        raise Refused(f'serial {serial!r}: expected hex digits (a real unit reports hex)')
    dram = normalize_dram(probe.get('dram'))
    prof_panel = normalize_panel(probe.get('panel'), *(panel or ()))
    if prof_panel and prof_panel.get('vendor') and prof_panel['vendor'] not in PANEL_VENDORS:
        issues.append(f'panel vendor {prof_panel["vendor"]} is outside the measured set {PANEL_VENDORS}: '
                      'recorded, never guessed')
    if not prof_panel or not prof_panel.get('vendor'):
        issues.append('the panel vendor is unknown (no probe section): the driver known-set cannot be selected '
                      'from this profile')
    if dram and dram['ram_class_gib'] is None:
        issues.append(f'RAM {dram["ram_gib"]} GiB is outside the measured classes {RAM_CLASSES_GIB}: recorded')
    if not dram:
        issues.append('no dram section: the RAM size and the carved-out map stay unknown (add iomem_text, '
                      'dt_reg or banks)')
    elif dram['run_top'] is not None and dram['ram_profile'] is None:
        # A top that was read and no row describes (or disagrees with the banks' class): recorded, never guessed.
        issues.append(f'DDR run top {dram["run_top"]:#x}: no RAM profile for it '
                      f'({dram["ram_problems"][0] if dram["ram_problems"] else "tooling/adt/ram_profiles.py"}): '
                      'no image is known to fit this unit')
    # getvar cross-checks: the fastboot view of a partition's size against the maintenance image's view.
    for name, row in sorted(m['parts'].items()):
        declared = getvar.get(f'partition-size:{name}')
        if declared is None:
            continue
        want = hexint(declared)
        if want is not None and want != row[2] * 512:
            raise Refused(f'getvar partition-size:{name} = {declared} but the map says {row[2] * 512}: '
                          'the two views of this unit disagree — re-probe, never average')
    gbs = hexint(getvar.get('logical-block-size'))
    if gbs is not None and gbs != m['block_size']:
        raise Refused(f'getvar logical-block-size {gbs} != the map\'s {m["block_size"]}')
    overrides = overrides_of(kind, m['parts'], blocks, seed_gib or probe.get('seed_gib'), lp, m['lun0'])
    if kind == 'phase-a' and overrides['capacity_class'] is None:
        issues.append('phase-a outside every capacity class: the size rule cannot re-verify this table '
                      '(generic invariants only)')
    if overrides['capacity_class'] is not None and not lp.capacity_measured(blocks):
        issues.append(f'LUN 0 with {blocks} blocks is not a measured count: the {overrides["capacity_class"]} class is a band '
                      'estimate (recorded, never a refusal)')
    partitions = {}
    for name, row in sorted(m['parts'].items()):
        if name not in POOL_NAMES and name != 'userdata':
            continue
        node, start, size = row
        partitions[name] = {'node': node, 'number': int(node[len(m['lun0']):]),
                            'first_lba': start // 8, 'last_lba': (start + size) // 8 - 1,
                            'blocks': size // 8, 'bytes': size * 512}
    # A triple-os unit (LAYOUT.md "Layout v3") installed from a spec: the probed table must be exactly what
    # that spec builds today, and the spec knows the seed — so the store window becomes an override.
    spec = probe.get('layout_spec')
    if spec is not None and kind == 'single-pool' and 'macos_data' in partitions:
        try:
            want = lp.triple_os(spec)
        except (TypeError, ValueError, KeyError, AssertionError) as exc:
            raise Refused(f'layout_spec does not build ({exc})') from None
        got = {n: (p['first_lba'], p['last_lba']) for n, p in partitions.items() if n != 'userdata'}
        want_map = {e['name']: (e['first'], e['last']) for e in want['entries'] if e['name'] != 'userdata'}
        if got != want_map:
            raise Refused('the probed single-pool table is not what this layout_spec builds: rebuild the '
                          f'unit profile with the current rule\n  probed: {got}\n  spec:   {want_map}')
        overrides.update(data_store_lba=want['data_store_lba'], store_bounds=list(want['store_bounds']),
                         seed_gib=want['seed_gib'], window_blocks=want['window_blocks'])
    stale = ''
    if overrides['esp_first'] is not None and overrides['esp_first'] != common.ESP_FIRST \
            and blocks == common.LUN0_BLOCKS:
        stale = (f'the ESP is at LBA {overrides["esp_first"]}, not common.ESP_FIRST '
                 f'({common.ESP_FIRST}): the pin is stale for this unit — the overrides above are the truth')
        issues.append(stale)
    if overrides['data_store_lba'] is None and kind != 'stock':
        issues.append('the Data seed is unknown: data_store_lba / store_bounds stay null (pass seed_gib or '
                      'the layout_spec of a triple-os unit)')
    return {
        'unit_probe': 1,
        'generated_by': 'tooling/persist/unit_probe.py',
        'source': source,
        'serial': serial or None,
        'ram_class_gib': dram['ram_class_gib'] if dram else None,
        # The RAM SKU (tooling/adt/ram_profiles.py): the two fields every consumer reads (build-esp.py --unit-profile, the
        # installer's unit gate). None: the top was not read, or no row describes it (see issues).
        'ram_profile': dram['ram_profile'] if dram else None,
        'ram_run_top': dram['run_top'] if dram else None,
        'panel': prof_panel,
        'dram': None if not dram else {k: dram[k] for k in ('banks', 'carved_out', 'source', 'total_bytes')},
        'lun0': {'node': m['lun0'], 'block_size': m['block_size'], 'bytes': m['bytes'], 'blocks': blocks,
                 'capacity_class': overrides['capacity_class'], 'mounted': m['mounted']},
        'boot_partitions': {name: node for name, node in sorted(m['other_luns'].items())},
        'layout_kind': kind,
        'android_prefix_end_lba': USERDATA_FIRST,
        'partitions': partitions,
        'overrides': overrides,
        'issues': issues,
        'notes': [stale] if stale else [],
    }


def check_plan(profile, plan_path):
    """--check-plan: a write-plan JSON (write-plan-pad2.py's shape) against the probed unit. Every write
    must sit inside one of the unit's own probed partitions — never below userdata, never in userdata
    itself (Android's data), never past LastUsable — and the plan's esp_args must equal the probed
    geometry when the probe knows it. Returns (ok, message)."""
    plan = json.loads(Path(plan_path).read_text())
    if not isinstance(plan, dict):
        return False, f'{Path(plan_path).name}: not a plan object'
    blocks = profile['lun0']['blocks']
    last_usable = blocks - 6
    user = profile['partitions'].get('userdata')
    user_end = user['last_lba'] if user else USERDATA_FIRST - 1
    for kind, entries in sorted((plan.get('writes') or {}).items()):
        for w in entries:
            if kind == 'gpt':
                tail = w.get('first_lba')
                if (tail, w.get('blocks')) not in ((0, 6), (blocks - 5, 5)):
                    return False, (f'gpt write {w.get("file")} at LBA {tail}+{w.get("blocks")}: not one of '
                                   f'this unit\'s GPT regions (primary 0-5, backup {blocks - 5}+5)')
                continue
            first, count = w.get('first_lba'), w.get('blocks')
            if first is None:
                continue   # no LUN 0 geometry (a boot_a image write, a producer note): guarded elsewhere
            last = first + (count or 0) - 1
            if count is None or last > last_usable:
                return False, (f'{kind}: {w.get("what", "")} LBA {first}+{count} leaves the usable range '
                               f'(6-{last_usable})')
            if first <= user_end:
                return False, (f'{kind}: {w.get("what", "")} LBA {first}+{count} is at or below userdata\'s '
                               f'end (LBA {user_end}): the Android partitions and userdata are never written')
            hit = [n for n, p in profile['partitions'].items()
                   if p['first_lba'] <= first and last <= p['last_lba']]
            if not hit:
                return False, (f'{kind}: {w.get("what", "")} LBA {first}+{count} is inside no partition this '
                               'unit probes: the plan was built for another unit')
    ov, esp_args = profile['overrides'], plan.get('esp_args') or {}
    for key in ('esp_first', 'esp_blocks'):
        if ov[key] is not None and esp_args.get(key) not in (None, ov[key]):
            return False, (f'esp_args {key} = {esp_args.get(key)} but this unit probes {ov[key]}: the plan '
                           f'was built against another unit\'s numbers (common.ESP_FIRST-style staleness)')
    if ov['pool_partition'] and esp_args.get('store_bounds'):
        bounds = esp_args['store_bounds']
        inside = all(ov['pool_first'] <= b <= ov['pool_last'] for b in bounds)
        if not inside:
            return False, (f'esp_args store_bounds {bounds} are not inside the probed pool '
                           f'({ov["pool_partition"]} LBA {ov["pool_first"]}-{ov["pool_last"]})')
        if ov['store_bounds'] and list(bounds) != ov['store_bounds']:
            return False, (f'esp_args store_bounds {bounds} != the probed window {ov["store_bounds"]}: '
                           'the plan pins another unit\'s Data store')
    if ov['data_store_lba'] is not None and esp_args.get('data_store_lba') not in (None, ov['data_store_lba']):
        return False, (f'esp_args data_store_lba = {esp_args.get("data_store_lba")} but this unit\'s pool '
                       f'store lives at LBA {ov["data_store_lba"]}')
    kinds = ', '.join(sorted(plan.get('writes') or {})) or 'no writes'
    return True, f'the plan matches this unit ({kinds})'


def hexint(value):
    try:
        return int(value, 16)
    except (TypeError, ValueError):
        return None


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--from-map-file', type=Path, help='a saved tablet.sh map capture (maintenance image)')
    p.add_argument('--from-json', type=Path, help='a probe JSON (sections: map, fastboot, dram, panel, '
                   'serial, seed_gib, layout_spec) or a built unit profile (for --check-plan)')
    p.add_argument('--check-plan', type=Path, help='verify this write-plan JSON against the probed unit')
    p.add_argument('--serial', help='the unit serial (hex; overrides the probe sections)')
    p.add_argument('--panel-vendor', help=f'the panel vendor {PANEL_VENDORS} (overrides the probe section)')
    p.add_argument('--panel-id', help='the raw panel id (GPIO/id probe), recorded as-is')
    p.add_argument('--seed-gib', type=int, help='the pool\'s Data seed in GiB (single-pool units: derives '
                   'data_store_lba)')
    p.add_argument('--out', type=Path, help='write the profile JSON here (default: stdout)')
    a = p.parse_args()
    if bool(a.from_map_file) == bool(a.from_json):
        p.error('exactly one of --from-map-file / --from-json')
    try:
        if a.from_map_file:
            profile = build_profile('map-file', {'map': a.from_map_file.read_text(errors='replace')}, _layout(),
                                    serial=a.serial, panel=(a.panel_vendor, a.panel_id), seed_gib=a.seed_gib)
        else:
            probe = json.loads(a.from_json.read_text())
            if not isinstance(probe, dict):
                raise Refused(f'{a.from_json.name}: not a JSON object')
            if a.check_plan:
                if 'overrides' not in probe:
                    raise Refused(f'{a.from_json.name}: not a built unit profile (no overrides) — build it first')
                ok, message = check_plan(probe, a.check_plan)
                print(message)
                raise SystemExit(0 if ok else 2)
            profile = build_profile('json', probe, _layout(), serial=a.serial,
                                    panel=(a.panel_vendor, a.panel_id), seed_gib=a.seed_gib)
    except (Refused, OSError, ValueError) as exc:
        print(f'REFUSED: {exc}', file=sys.stderr)
        sys.exit(2)
    out = json.dumps(profile, sort_keys=True, indent=1) + '\n'
    if a.out:
        a.out.parent.mkdir(parents=True, exist_ok=True)
        a.out.write_text(out)
    else:
        sys.stdout.write(out)
    ov = profile['overrides']
    print(f'unit {profile["serial"] or "?"}: {profile["layout_kind"]}, LUN 0 {profile["lun0"]["blocks"]} blocks '
          f'({ov["capacity_class"] or "unknown capacity"}), RAM {profile["ram_class_gib"] or "?"} GiB, '
          f'panel {(profile["panel"] or {}).get("vendor") or "?"}', file=sys.stderr)
    if ov['esp_first'] is not None:
        print(f'  ESP sda{ov["esp_number"]} -H {ov["esp_first"]} x {ov["esp_blocks"]} blocks'
              + (f', pool {ov["pool_partition"]} LBA {ov["pool_first"]}-{ov["pool_last"]}, data-store-lba '
                 f'{ov["data_store_lba"]}' if ov['data_store_lba'] is not None else ', store window unknown'),
              file=sys.stderr)
    for issue in profile['issues']:
        print(f'  issue: {issue}', file=sys.stderr)
    return 0


if __name__ == '__main__':
    sys.exit(main())
