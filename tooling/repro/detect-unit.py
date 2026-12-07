#!/usr/bin/env python3
"""Read one piano unit's facts and emit its device profile (LAYOUT.md installer stage 1, MULTICONFIG.md §4.3 rank 1): the
capacity class and the default layout policy of tooling/persist/layout_pad2.py (triple-os per class, full-disk-macos on the
128 GB class; the 2026-12-07 storage-SKU design), the RAM class and the firmware known-set selector, keyed by serial.
Host-only against saved files; read-only against a device (fastboot getvar, adb getprop, /proc/meminfo, /sys/block/sda).

  detect-unit.py [--serial S] [--out JSON] [--getvar FILE] [--getprop FILE] [--meminfo FILE] [--map FILE] [--gpt-head FILE]
                 [--policy auto|triple-os|full-disk-macos|size-rule] [--windows-gib N] [--no-device]

Each fact source is a saved file when its flag is given (getvar-all.txt from `fastboot getvar all`, `adb shell getprop` output,
`adb shell cat /proc/meminfo`), otherwise it is read from the device: getvar over fastboot, getprop/meminfo over adb — a unit
only ever exposes one transport at a time, so gather both (Android for getprop, ABL fastboot for getvar) and pass the missing
one as a file. Serial: --serial, else exactly one attached device, else refuse. Output defaults to out/profiles/<serial>.json.

The LUN 0 block count — the one number every table is derived from — comes from the UNIT: --map (a saved `tablet.sh map`:
lun0_bytes), --gpt-head (the stock sda-gpt-head.bin: AlternateLBA + 1), or adb /sys/block/sda/size. ABL's getvar
partition-size:userdata is a CROSS-CHECK that must agree with it, never the source (ABL is known to report userdata ~8 GiB
smaller in other states). A capacity class is a band over the block count: an unmeasured count inside a band is a note in the
profile, never a refusal.

Refusals (exit 2), per LAYOUT.md stage 1: product != piano, not unlocked, slot a unbootable, battery not ok, no block-count
source, LUN 0 blocks outside every capacity class, a getvar userdata size that disagrees, fingerprint outside a known set, RAM
class unknown, serial missing, a policy that does not build or that the installed driver cannot boot (--policy size-rule).
The profile JSON is written even on a refusal (verdict REFUSED) so a partial read is never lost; nothing here writes to the unit.
"""
import argparse
import importlib.util
import json
import re
import struct
import subprocess
import sys
import zlib
from pathlib import Path

D = Path(__file__).resolve().parents[2]

# LAYOUT.md stage 1: a stock build's fingerprint must be in a committed known set before anything is planned against the unit
# (MULTICONFIG.md §2: the set selects the firmware known-sets, the MCA/MiPPS id table and the boot profile).
KNOWN_SETS = {
    'os3.0.303': {'fingerprint': 'Xiaomi/piano/piano:15/AQ3A.250226.002/OS3.0.303.0.WPYCNXM'},
    'os4.0.5': {'fingerprint': 'Xiaomi/piano/piano:17/CP2A.260605.016/OS4.0.5.0.XPYCNXM'},
}
RAM_CLASSES_GIB = (8, 12, 16, 24)
RAM_TOLERANCE_GIB = 2.0


def layout():
    spec = importlib.util.spec_from_file_location('layout_pad2', D / 'tooling/persist/layout_pad2.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def parse_getvar(text):
    """`fastboot getvar all` (stderr or stdout): '(bootloader) partition-size:userdata: 0xF2853FB000'."""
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


def parse_getprop(text):
    out = {}
    for m in re.finditer(r'^\[([^\]]+)\]:\s*\[([^\]]*)\]$', text, re.M):
        out[m.group(1)] = m.group(2)
    return out


def parse_meminfo(text):
    m = re.search(r'^MemTotal:\s+(\d+)\s+kB$', text, re.M)
    return int(m.group(1)) if m else None


def fingerprint_base(fp):
    """'...:OS4.0.5.0.XPYCNXM:user/release-keys' -> the build fingerprint without its signing-tags suffix."""
    head, sep, tail = fp.rpartition(':')
    return head if sep and tail in ('user/release-keys', 'userdebug/release-keys', 'eng/release-keys') else fp


def ram_class_of(memtotal_kib):
    if not memtotal_kib:
        return None
    gib = memtotal_kib / 2 ** 20
    nominal = min(RAM_CLASSES_GIB, key=lambda r: abs(r - gib))
    return nominal if abs(nominal - gib) <= RAM_TOLERANCE_GIB else None


def devices_of(kind):
    try:
        r = subprocess.run([kind, 'devices'], capture_output=True, text=True, timeout=30)
    except FileNotFoundError:
        return []
    # `serial\tfastboot` / `serial\tdevice`; the adb header line has no tab and drops out.
    return [line.split('\t')[0].strip() for line in (r.stdout or '').splitlines() if '\t' in line]


def device_text(kind, serial, args):
    try:
        r = subprocess.run([kind, '-s', serial, *args], capture_output=True, text=True, timeout=120)
    except FileNotFoundError:
        raise SystemExit(f'{kind} is not installed: read the facts into files and pass them with their flags') from None
    return r.stdout + r.stderr


def resolve_serial(a):
    if a.serial:
        return a.serial, None
    fb, adb = devices_of('fastboot'), devices_of('adb')
    pool = [s for s in fb if s in adb] or fb
    if len(pool) == 1:
        return pool[0], None
    if len(pool) > 1:
        return None, f'{len(pool)} devices attached ({", ".join(pool)}): attach exactly one or pass --serial'
    return None, 'no fastboot device attached and no --serial given'


def hexint(value):
    try:
        return int(value, 16)
    except (TypeError, ValueError):
        return None


def lun0_blocks_of_map(text):
    """`tablet.sh map` output: (LUN 0 blocks, logical block size) from its own lun0_bytes / lun0_block_size lines (blockdev
    --getsize64 on the unit — the source unit_probe.parse_map reads too); (None, None) when the map lacks them."""
    size, block = re.search(r'^lun0_bytes=(\d+)$', text, re.M), re.search(r'^lun0_block_size=(\d+)$', text, re.M)
    if not size or not block or int(block.group(1)) <= 0:
        return None, None
    return int(size.group(1)) // int(block.group(1)), int(block.group(1))


def lun0_blocks_of_gpt_head(blob):
    """A stock sda-gpt-head.bin (LBAs 0-5): (blocks, 4096) from the primary header's AlternateLBA + 1, once its CRC
    verifies; (None, None) when it is not a GPT head, (None, 'the primary GPT header CRC is wrong') on a bad CRC."""
    if len(blob) < 2 * 4096 or blob[4096:4096 + 8] != b'EFI PART' or struct.unpack_from('<I', blob, 4096 + 12)[0] != 92:
        return None, None
    h = blob[4096:4096 + 92]
    if zlib.crc32(h[:16] + bytes(4) + h[20:]) & 0xffffffff != struct.unpack_from('<I', h, 16)[0]:
        return None, 'the primary GPT header CRC is wrong'
    return struct.unpack_from('<Q', h, 32)[0] + 1, 4096


def lun0_blocks_of_sysfs(text):
    """adb `cat /sys/block/sda/size /sys/block/sda/queue/logical_block_size`: size is in 512-byte units whatever the
    logical block size; (blocks, logical block size) or (None, None)."""
    nums = [int(x) for x in text.split()[:2]] if re.fullmatch(r'\s*\d+\s+\d+\s*', text) else []
    if len(nums) != 2 or nums[1] <= 0 or nums[1] % 512:
        return None, None
    return nums[0] * 512 // nums[1], nums[1]


def detect(a):
    checks, profile = [], {'source': 'files' if a.getvar or a.getprop or a.meminfo else 'device'}

    def check(what, ok, detail=''):
        checks.append({'what': what, 'ok': ok, 'detail': detail})
        return ok

    getvar = parse_getvar(Path(a.getvar).read_text(errors='replace')) if a.getvar else None
    getprop = parse_getprop(Path(a.getprop).read_text(errors='replace')) if a.getprop else None
    meminfo = parse_meminfo(Path(a.meminfo).read_text(errors='replace')) if a.meminfo else None
    lun0_blocks, lun0_block_size, lun0_source, lun0_error, sysfs = None, None, None, None, None
    try:
        if a.map:
            lun0_blocks, lun0_block_size = lun0_blocks_of_map(Path(a.map).read_text(errors='replace'))
            lun0_source = f'tablet.sh map {a.map}'
            lun0_error = None if lun0_blocks else f'{a.map}: no lun0_bytes= / lun0_block_size= lines: not tablet.sh map output'
        elif a.gpt_head:
            lun0_blocks, lun0_block_size = lun0_blocks_of_gpt_head(Path(a.gpt_head).read_bytes())
            lun0_source = f'stock GPT header {a.gpt_head}'
            lun0_error = None if lun0_blocks else f'{a.gpt_head}: {lun0_block_size or "not a GPT head (LBAs 0-5)"}'
    except OSError as exc:
        lun0_error = f'cannot read the LUN 0 block-count source ({exc})'
    serial = None
    if not a.no_device and (getvar is None or getprop is None or meminfo is None or lun0_source is None):
        serial, why = resolve_serial(a)                 # some fact still needs the device
        if serial is None:
            check('a device to read', False, why)
    if serial:
        if getvar is None:
            getvar = parse_getvar(device_text('fastboot', serial, ['getvar', 'all']))
        if getprop is None:
            getprop = parse_getprop(device_text('adb', serial, ['shell', 'getprop']))
        if meminfo is None:
            meminfo = parse_meminfo(device_text('adb', serial, ['shell', 'cat', '/proc/meminfo']))
        if lun0_source is None:
            sysfs = device_text('adb', serial, ['shell', 'cat', '/sys/block/sda/size', '/sys/block/sda/queue/logical_block_size'])
    if sysfs is not None:
        lun0_blocks, lun0_block_size = lun0_blocks_of_sysfs(sysfs)
        lun0_source = 'adb /sys/block/sda/size'
        lun0_error = None if lun0_blocks else 'adb /sys/block/sda/size gave no size and logical block size'
    if lun0_source is None and lun0_error is None:
        lun0_error = ('no --map / --gpt-head and no device read: ABL\'s partition-size:userdata is a cross-check only, '
                      'never the source — pass a saved `tablet.sh map` or the stock sda-gpt-head.bin')
    getvar, getprop = getvar or {}, getprop or {}
    serial = a.serial or serial or getvar.get('serialno') or getprop.get('ro.serialno') or ''
    profile['serial'] = serial
    check('serial read', bool(serial), serial or 'getvar serialno / adb ro.serialno gave nothing')

    lp = layout()
    block_size = hexint(getvar.get('logical-block-size'))
    userdata = hexint(getvar.get('partition-size:userdata')) or 0
    # The CROSS-CHECK only (2026-12-07 storage-SKU design D1): stock `userdata` runs from 3632128 to LastUsable = LUN0
    # blocks - 6 (LAYOUT.md §2.1), so ABL's userdata size implies a LUN size — but ABL is known to report ~8 GiB less in
    # other states. The count itself comes from the unit (lun0_source); getvar only has to agree with it.
    getvar_blocks = userdata // block_size + (lp.USERDATA_FIRST + 5) if userdata and block_size else None
    capacity, measured = lp.capacity_class(lun0_blocks) if lun0_blocks else (None, False)
    table, spec, policy, installable = None, None, None, None
    if capacity:
        try:
            if a.policy == lp.POLICY_SIZE_RULE:
                policy, table, installable = lp.POLICY_SIZE_RULE, lp.table(lun0_blocks), False
            else:
                spec = lp.default_spec(lun0_blocks, a.windows_gib, None if a.policy == 'auto' else a.policy)
                table, policy, installable = lp.triple_os(spec), spec['policy'], True
        except ValueError as exc:
            check('the layout policy builds on this LUN 0', False, str(exc))
        else:
            check('the layout policy builds on this LUN 0', True, f'{policy}: ' + ', '.join(
                f'{e["name"]} {e["blocks"] * 4096 / 2 ** 30:.2f} GiB' for e in table['entries']))
    known = next((name for name, set_ in KNOWN_SETS.items()
                  if getprop and fingerprint_base(getprop.get('ro.build.fingerprint', '')) == set_['fingerprint']), None)
    profile.update({
        'getvar': {k: v for k, v in (getvar or {}).items() if k in (
            'product', 'serialno', 'unlocked', 'current-slot', 'slot-successful:a', 'slot-unbootable:a', 'slot-count',
            'battery-soc-ok', 'battery-voltage', 'logical-block-size', 'erase-block-size', 'variant', 'hw-revision',
            'partition-size:userdata', 'partition-size:super', 'snapshot-update-status')},
        'getprop': {k: v for k, v in (getprop or {}).items() if k in (
            'ro.build.fingerprint', 'ro.build.version.incremental', 'ro.build.version.release', 'ro.build.display.id',
            'ro.product.model', 'ro.product.device', 'ro.crypto.state', 'ro.crypto.type')},
        'model': (getprop or {}).get('ro.product.model'),
        'android': (getprop or {}).get('ro.build.version.release'),
        'fingerprint': (getprop or {}).get('ro.build.fingerprint'),
        'known_set': known,
        'set_selector': known,
        'unlocked': getvar.get('unlocked') if getvar else None,
        'current_slot': getvar.get('current-slot') if getvar else None,
        'battery_soc_ok': getvar.get('battery-soc-ok') if getvar else None,
        'battery_voltage': getvar.get('battery-voltage') if getvar else None,
        'logical_block_size': block_size,
        'erase_block_size': hexint(getvar.get('erase-block-size')),
        'userdata_bytes': userdata or None,
        'super_bytes': hexint(getvar.get('partition-size:super')),
        'memtotal_kib': meminfo,
        'ram_class': ram_class_of(meminfo),
        'crypto_state': (getprop or {}).get('ro.crypto.state'),
        'crypto_type': (getprop or {}).get('ro.crypto.type'),
        'lun0_blocks': lun0_blocks, 'lun0_source': lun0_source, 'lun0_block_size': lun0_block_size,
        'capacity': capacity, 'capacity_measured': measured, 'layout': table, 'layout_spec': spec,
        'layout_policy': policy, 'installable': installable,
        'layout_kind': ('pad2-size-rule' if policy == lp.POLICY_SIZE_RULE else lp.TRIPLE_OS_MARKER) if table is not None
        else None,   # maint-session's unit profile loads only marked ones
        'notes': [f'LUN 0 with {lun0_blocks} blocks is not a measured count: the {capacity} class is a band estimate '
                  '(recorded, never a refusal)'] if capacity and not measured else [],
        'checks': checks,
    })
    check('LUN 0 logical block size 4096', block_size == 4096 and lun0_block_size in (None, 4096),
          f'getvar {block_size}, {lun0_source or "no source"} {lun0_block_size}')
    check('LUN 0 block count read from the unit', lun0_blocks is not None,
          lun0_error or f'{lun0_blocks} blocks from {lun0_source} (getvar\'s userdata size is a cross-check, never the source)')
    check('getvar userdata size agrees with the LUN 0 block count', getvar_blocks is None or getvar_blocks == lun0_blocks,
          'getvar gave no partition-size:userdata' if getvar_blocks is None else
          f'ABL says LUN 0 is {getvar_blocks} blocks, the unit says {lun0_blocks}: the two views disagree — re-probe, '
          'never average')
    check('product is piano', getvar.get('product') == 'piano', f'{getvar.get("product")}')
    check('bootloader unlocked', getvar.get('unlocked') == 'yes', f'{getvar.get("unlocked")}')
    check('slot a bootable', getvar.get('slot-unbootable:a') == 'no', f'{getvar.get("slot-unbootable:a")}')
    check('battery ok', getvar.get('battery-soc-ok') == 'yes', f'{getvar.get("battery-soc-ok")}')
    check('LUN 0 blocks are in a capacity class', capacity is not None,
          f'{lun0_blocks} blocks -> {capacity or "outside every band"} (measured counts: {sorted(lp.MEASURED)}; '
          'a class is a band over the block count, an unmeasured count is a note)')
    if table is not None and not installable:
        check('the layout is installable', False,
              f'the A/B size rule names {", ".join(lp.uninstallable_names(table))}: the installed driver refuses them '
              '(RootLayout.h) — use the default policy')
    check('stock build in a known set', known is not None,
          (getprop or {}).get('ro.build.fingerprint') or 'no getprop ro.build.fingerprint')
    check('RAM class known', profile['ram_class'] is not None,
          f'MemTotal {meminfo} kB -> {ram_class_of(meminfo)} GiB class' if meminfo else
          'no meminfo: `adb shell cat /proc/meminfo` (or --meminfo FILE)')
    profile['verdict'] = 'OK' if all(c['ok'] for c in checks) else 'REFUSED'
    return profile


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--serial')
    p.add_argument('--no-device', action='store_true', help='never invoke fastboot/adb: missing sources refuse instead')
    p.add_argument('--out', type=Path, help='profile JSON (default out/profiles/<serial>.json; "-" prints only)')
    p.add_argument('--getvar', type=Path, help='saved `fastboot getvar all` output')
    p.add_argument('--getprop', type=Path, help='saved `adb shell getprop` output')
    p.add_argument('--meminfo', type=Path, help='saved `adb shell cat /proc/meminfo` output')
    p.add_argument('--map', type=Path, help='a saved `tablet.sh map` (maintenance image): its lun0_bytes is the LUN 0 block count')
    p.add_argument('--gpt-head', type=Path, help='the stock sda-gpt-head.bin of this unit\'s backup set: AlternateLBA + 1 '
                   'is the LUN 0 block count')
    p.add_argument('--policy', choices=('auto', 'triple-os', 'full-disk-macos', 'size-rule'), default='auto',
                   help='the layout policy of the profile: auto (default) = full-disk-macos below 160 GiB usable, else '
                        'triple-os; size-rule is the A/B table the installed driver cannot boot (the profile is marked '
                        'not installable and the run refuses)')
    p.add_argument('--windows-gib', type=int, default=0,
                   help='reserve this many whole GiB at the end of the disk for Windows (default 0)')
    a = p.parse_args()
    profile = detect(a)
    lines = [f'{c["what"]}: {"ok" if c["ok"] else "REFUSED"}  {c["detail"]}' for c in profile['checks']]
    lp = profile.get('layout')
    if lp:
        lines.append(f'capacity {profile["capacity"]}: policy {profile["layout_policy"]}, Data seed {lp["seed_gib"]} GiB, '
                     f'data-store-lba {lp["data_store_lba"]}, ESP -H {lp["esp_first"]}, '
                     f'store bounds {lp["store_bounds"][0]}..{lp["store_bounds"][1]}')
    for note in profile.get('notes') or []:
        lines.append(f'note: {note}')
    lines.append(f'verdict: {profile["verdict"]}')
    print('\n'.join(lines))
    out = a.out or (D / 'out/profiles' / f'{profile["serial"]}.json' if profile['serial'] else None)
    if out and str(out) != '-':
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps(profile, indent=1) + '\n')
        print(f'profile: {out}')
    return 0 if profile['verdict'] == 'OK' else 2


if __name__ == '__main__':
    sys.exit(main())
