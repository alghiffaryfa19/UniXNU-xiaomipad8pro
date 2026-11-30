#!/usr/bin/env python3
"""Read one piano unit's facts and emit its device profile (LAYOUT.md installer stage 1, MULTICONFIG.md §4.3 rank 1): the
capacity instance of the pad2 size rule (tooling/persist/layout_pad2.py), the RAM class and the firmware known-set selector,
keyed by serial. Host-only against saved files; read-only against a device (fastboot getvar, adb getprop, /proc/meminfo).

  detect-unit.py [--serial S] [--out JSON] [--getvar FILE] [--getprop FILE] [--meminfo FILE] [--no-device]

Each fact source is a saved file when its flag is given (getvar-all.txt from `fastboot getvar all`, `adb shell getprop` output,
`adb shell cat /proc/meminfo`), otherwise it is read from the device: getvar over fastboot, getprop/meminfo over adb — a unit
only ever exposes one transport at a time, so gather both (Android for getprop, ABL fastboot for getvar) and pass the missing
one as a file. Serial: --serial, else exactly one attached device, else refuse. Output defaults to out/profiles/<serial>.json.

Refusals (exit 2), per LAYOUT.md stage 1: product != piano, not unlocked, slot a unbootable, battery not ok, LUN 0 blocks
outside the measured set, fingerprint outside a known set, RAM class unknown, serial missing. The profile JSON is written even
on a refusal (verdict REFUSED) so a partial read is never lost; nothing here writes to the unit.
"""
import argparse
import importlib.util
import json
import re
import subprocess
import sys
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


def detect(a):
    checks, profile = [], {'source': 'files' if a.getvar or a.getprop or a.meminfo else 'device'}

    def check(what, ok, detail=''):
        checks.append({'what': what, 'ok': ok, 'detail': detail})
        return ok

    getvar = parse_getvar(Path(a.getvar).read_text(errors='replace')) if a.getvar else None
    getprop = parse_getprop(Path(a.getprop).read_text(errors='replace')) if a.getprop else None
    meminfo = parse_meminfo(Path(a.meminfo).read_text(errors='replace')) if a.meminfo else None
    serial = None
    if not a.no_device and (getvar is None or getprop is None or meminfo is None):   # some fact still needs the device
        serial, why = resolve_serial(a)
        if serial is None:
            check('a device to read', False, why)
    if serial:
        if getvar is None:
            getvar = parse_getvar(device_text('fastboot', serial, ['getvar', 'all']))
        if getprop is None:
            getprop = parse_getprop(device_text('adb', serial, ['shell', 'getprop']))
        if meminfo is None:
            meminfo = parse_meminfo(device_text('adb', serial, ['shell', 'cat', '/proc/meminfo']))
    getvar, getprop = getvar or {}, getprop or {}
    serial = a.serial or serial or getvar.get('serialno') or getprop.get('ro.serialno') or ''
    profile['serial'] = serial
    check('serial read', bool(serial), serial or 'getvar serialno / adb ro.serialno gave nothing')

    lp = layout()
    block_size = hexint(getvar.get('logical-block-size'))
    userdata = hexint(getvar.get('partition-size:userdata')) or 0
    lun0_blocks = userdata // block_size + (lp.USERDATA_FIRST + 5) if userdata and block_size else None
    # Stock `userdata` runs from 3632128 to LastUsable = LUN0 blocks - 6 (LAYOUT.md §2.1): its size gives the LUN size.
    capacity = lp.capacity_of(lun0_blocks) if lun0_blocks else None
    table = None
    if capacity:
        try:
            table = lp.table(lun0_blocks)
        except ValueError as exc:
            check('capacity instance built', False, str(exc))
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
        'lun0_blocks': lun0_blocks, 'capacity': capacity, 'layout': table,
        'layout_kind': 'pad2-size-rule' if table is not None else None,   # maint-session's unit profile loads only marked ones
        'checks': checks,
    })
    check('LUN 0 logical block size 4096', block_size == 4096, f'{block_size}')
    check('product is piano', getvar.get('product') == 'piano', f'{getvar.get("product")}')
    check('bootloader unlocked', getvar.get('unlocked') == 'yes', f'{getvar.get("unlocked")}')
    check('slot a bootable', getvar.get('slot-unbootable:a') == 'no', f'{getvar.get("slot-unbootable:a")}')
    check('battery ok', getvar.get('battery-soc-ok') == 'yes', f'{getvar.get("battery-soc-ok")}')
    check('LUN 0 blocks are a measured capacity', capacity is not None,
          f'{lun0_blocks} blocks -> {capacity or "unknown"} (measured: {sorted(lp.CAPACITIES)})')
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
    a = p.parse_args()
    profile = detect(a)
    lines = [f'{c["what"]}: {"ok" if c["ok"] else "REFUSED"}  {c["detail"]}' for c in profile['checks']]
    lp = profile.get('layout')
    if lp:
        lines.append(f'capacity {profile["capacity"]}: Data seed {lp["seed_gib"]} GiB, data-store-lba {lp["data_store_lba"]}, '
                     f'ESP -H {lp["esp_first"]}, store bounds {lp["store_bounds"][0]}..{lp["store_bounds"][1]}')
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
