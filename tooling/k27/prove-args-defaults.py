#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare the installed c17.8 boot inputs with the governed c17.9 inputs.

Reads the two sysctl lines, the archived menu and ADT, and the source pins at
both revisions. --write stages the new merged line, menu and ADT in OUT.
Run again without --write to verify the staged inputs independently. The
governed harness arguments must remain explicit in the applicable profiles.
"""
import argparse
import io
from pathlib import Path
import re
import struct
import subprocess
import sys
import tarfile
import tempfile
import zlib

REPO = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(REPO / 'tooling' / folder) for folder in ('adt', 'persist')]
import boot_args
import common


checker = common.by_path('check_args_defaults', REPO / 'tooling/k27/check-args-defaults.py')
gpt = common.by_path('build_gpt', REPO / 'tooling/persist/build-gpt.py')
DROP_CLASSES = {'A', 'E', 'P', 'V'}
SYMBOLIC = {
    'piano-wifi-l8': '55',
    'piano-wifi-apple80211-gaps': '3',
    'piano-power-delay': '0',
    'piano-gpu-mem': 'paged',
    'piano-sleep-max': '0',
    'native-ufs-qd': '1',
    'piano-extra-ram-any': '3',
    'droidvm-tz': 'OS /etc/localtime',
}
STORE_KEYS = ('data-store-part', 'data-store-lba', 'native-ufs-shared-part')
HARNESS = REPO / 'tooling/k27/args-governed-harness.txt'


def refuse(condition, message):
    if condition:
        raise SystemExit(message)


def arg_map(words):
    args = {}
    for word in words:
        name, sep, value = word.partition('=')
        refuse(name in args, f'duplicate boot argument: {name}')
        args[name] = value if sep else None
    return args


def harness_rules(path, table):
    rules = {scope: {} for scope in ('installed-loader', 'installed-merged', 'timed-reset', 'fastboot')}
    for number, line in enumerate(path.read_text().splitlines(), 1):
        fields = line.partition('#')[0].split()
        if not fields:
            continue
        prefix = f'{path.name}:{number}'
        refuse(len(fields) != 2 or fields[0] not in rules, f'{prefix}: expected a scope and a boot token')
        scope, token = fields
        name, sep, value = token.partition('=')
        refuse(not any(cls == 'C' for cls, _ in table.get(name, ())), f'{prefix}: {name} must be class C')
        refuse(name in rules[scope] or (sep and not value), f'{prefix}: duplicate or empty token {token}')
        rules[scope][name] = value if sep else None
    refuse(not all(rules.values()), f'{path.name}: each harness scope needs at least one token')
    return rules


def require_harness(label, words, required):
    args = arg_map(words)
    missing = [name if value is None else f'{name}={value}' for name, value in required.items()
               if name not in args or args[name] != value]
    refuse(missing, f'{label}: missing governed harness token(s): {", ".join(missing)}')


def check_menu_harness(menu, adt, rules):
    entries = {entry['id']: entry for entry in menu['entry']}
    default = menu['boot']['default']
    refuse(default not in entries, f'{default}: missing default XNU profile')
    for entry_id in (default, default + '-diag', 'fastboot'):
        entry = entries.get(entry_id)
        if entry is None:
            continue
        refuse(entry.get('type') != 'xnu', f'{entry_id}: expected a governed XNU profile')
        loader = entry['args'].split()
        if entry_id == 'fastboot':
            require_harness(entry_id, loader, rules['fastboot'])
            continue
        require_harness(f'{entry_id} loader', loader, rules['installed-loader'])
        if entry_id != default:
            require_harness(f'{entry_id} loader', loader, rules['timed-reset'])
        merged, status = boot_args.merged(entry['args'], adt)
        refuse(status != 'appended', f'{entry_id}: governed ADT arguments were not appended ({status})')
        require_harness(f'{entry_id} merged', merged.split(), rules['installed-merged'])


def same_value(left, right):
    if left == right:
        return True
    return (isinstance(left, str) and isinstance(right, str) and checker.as_int(left) is not None
            and checker.as_int(left) == checker.as_int(right))


def read_capture(path):
    lines = path.read_text().splitlines()
    prefixes = ('kern.bootargs: ', 'kern.piano_bootargs: ')
    refuse(len(lines) != 2 or not all(line.startswith(p) for line, p in zip(lines, prefixes)),
           'expected exactly kern.bootargs and kern.piano_bootargs')
    kernel, merged = (line[len(p):].split() for line, p in zip(lines, prefixes))
    refuse(merged[:len(kernel)] != kernel, 'kern.bootargs is not the prefix of kern.piano_bootargs')
    arg_map(merged)
    return kernel, merged


def pins(repo):
    table = checker.rows((repo / checker.GOVERNED.relative_to(REPO)).read_text())
    by_name = {}
    for row in table:
        _, name, cls, value, reader, _, _ = row
        if cls in DROP_CLASSES and reader != '-':
            error = checker.check_row(repo, *row[:-1])
            refuse(error, error)
        by_name.setdefault(name, []).append((cls, value))
    return by_name


def profile(repo, iomfb_abi):
    table = pins(repo)
    if iomfb_abi is None or 'piano-gop-swapinfo-hold' not in table:
        return table, False
    display = repo / 'package/NativeGopDisplay'
    source = (display / 'NativeGopDisplay.cpp').read_text()
    header = (display / 'GopSwapInfo.h').read_text()
    if ('fSwapInfoHoldEnabled = swapInfoHold && gopswapinfo::kHoldsABI(NATIVE_GOP_IOMFB_ABI);' in source
            and 'inline constexpr bool kHoldsABI(unsigned abi) { return abi == 1 || abi == 2; }' in header):
        return table, iomfb_abi in (1, 2)
    if ('fSwapInfoHoldEnabled = swapInfoHold && NATIVE_GOP_IOMFB_ABI == gopswapinfo::kHoldABI;' in source
            and 'inline constexpr unsigned kHoldABI = 1;' in header):
        return table, iomfb_abi == 1
    raise SystemExit('revalidate the swap-info hold ABI in the effective-configuration resolver')


def archived_profile(revision, iomfb_abi):
    tree = subprocess.check_output(['git', 'archive', revision, 'package', 'patches',
                                    str(checker.GOVERNED.relative_to(REPO))], cwd=REPO)
    with tempfile.TemporaryDirectory(prefix='piano-defaults-') as tmp, tarfile.open(fileobj=io.BytesIO(tree)) as tar:
        # git archive supplies regular source files. Do not follow paths or links from the archive.
        for member in tar:
            path = Path(member.name)
            if member.isfile() and not path.is_absolute() and '..' not in path.parts:
                target = Path(tmp) / path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(tar.extractfile(member).read())
        return profile(Path(tmp), iomfb_abi)


def clock_floor(adt):
    matches = [p for p in boot_args.chosen(boot_args.load(adt))[0] if p[0] == boot_args.CLOCK_FLOOR_PROP]
    refuse(len(matches) != 1 or matches[0][1] != 4, 'ADT lacks one u32 piano-clock-floor')
    return str(struct.unpack('<I', matches[0][2])[0])


def derived_store(directory, seed):
    block_size = gpt.B
    data = (directory / 'gpt-head.bin').read_bytes()
    backup = (directory / 'gpt-tail.bin').read_bytes()

    def table(block, region, region_first):
        header = gpt.header(block)
        at = (header['entries_lba'] - region_first) * block_size
        size = header['entry_count'] * header['entry_size']
        entries = region[at:at + size]
        refuse(block[:8] != b'EFI PART' or not 92 <= header['header_size'] <= block_size
               or gpt.header_crc(block, header['header_size']) != header['header_crc32']
               or header['entry_size'] != gpt.ENTRY or at < 0 or len(entries) != size
               or zlib.crc32(entries) != header['entries_crc32'], 'invalid archived GPT copy')
        return header, entries

    primary, entries = table(data[block_size:2 * block_size], data, 0)
    previous = primary['alternate_lba'] - (len(backup) // block_size - 1)
    alternate, mirror = table(backup[-block_size:], backup, previous)
    refuse(entries != mirror or primary['disk_guid'] != alternate['disk_guid']
           or alternate['my_lba'] != primary['alternate_lba']
           or alternate['alternate_lba'] != primary['my_lba'], 'archived GPT copies disagree')
    parts = gpt.entries_of(entries, primary['entry_count'])
    gpt.check_table(parts, primary['first_usable_lba'], primary['last_usable_lba'])

    def unique(name):
        matches = [part for part in parts if part['name'] == name]
        refuse(len(matches) != 1, f'archived GPT requires exactly one {name}')
        return matches[0]

    store = unique('macos_data')
    window = common.store_first(store['last_lba'], common.seed_info(seed)['store_blocks'])
    header = (directory / 'store-header.bin').read_bytes()
    refuse(len(header) != block_size or header[:8] != b'SHNGDATA' or header[64:72] != b'SHNGEXT1'
           or not struct.unpack_from('<I', header, 72)[0] & 2
           or struct.unpack_from('<Q', header, 88)[0] != window
           or window < store['first_lba'], 'archived store is not bound to the derived GPT window')
    return {'data-store-part': store['name'], 'data-store-lba': str(window),
            'native-ufs-shared-part': unique('shared_data')['name']}


def defaults(table, name):
    values = {value for cls, value in table.get(name, ()) if cls in DROP_CLASSES and value != '-'}
    refuse(len(values) > 1, f'governed readers disagree for {name}: {values}')
    if values:
        return values.pop()
    return SYMBOLIC.get(name)


def resolve(args, table, derived, keys, preset_keys, swapinfo_hold=None):
    effective = {}
    gpu = args.get('piano-gpu', defaults(table, 'piano-gpu') or '0')
    wifi = args.get('piano-wifi', defaults(table, 'piano-wifi') or '0')
    bt = args.get('piano-bt', defaults(table, 'piano-bt') or '0')
    video = args.get('piano-video', defaults(table, 'piano-video') or '0')
    handoff = args.get('piano-usbhost-handoff', defaults(table, 'piano-usbhost-handoff') or '0')
    preset = int(gpu) >= 2 and args.get('piano-gpu-android-curve', '1') != '0' and not preset_keys & args.keys()
    for name in keys:
        rows = table.get(name, ())
        if name == 'piano-gop-swapinfo-hold' and swapinfo_hold is not None:
            value = args.get(name, defaults(table, name)) if swapinfo_hold else '0'
        elif name in args:
            value = args[name]
        elif name in derived:
            value = derived[name]
        elif name in STORE_KEYS:
            value = '<derived by unchanged GPT/seed>'
        elif name in preset_keys:
            # Track the preset's presence bit as well as the value (e.g. dcvs-max/maxGiven).
            value = (defaults(table, name), True) if preset else ('<board fallback>', False)
        elif name == 'piano-bt-delay' and rows:
            value = '60' if int(bt) >= 2 and int(wifi) >= 1 else '0'
        elif name == 'piano-bt-spmi' and rows:
            value = '1' if int(bt) >= 2 else '0'
        elif name == 'piano-wifi-en0' and rows:
            value = '1' if int(wifi) >= 8 else '0'
        elif name == 'piano-usbhost-back' and rows:
            value = '3600' if int(handoff) == 6 else '0'
        elif name == 'piano-video-vt' and rows:
            value = '1' if int(video) == 6 else '0'
        elif name == 'piano-video-unload' and rows:
            value = '1' if int(video) in (4, 6) else '0'
        elif any(cls in DROP_CLASSES for cls, _ in rows):
            value = defaults(table, name)
            refuse(value is None, f'no resolver for symbolic default {name}')
        else:
            value = '<absent>'
        if name in preset_keys and name in args:
            value = (value, True)
        effective[name] = value
    return effective


def allowed_to_drop(word, table, derived):
    name, _, value = word.partition('=')
    classes = {cls for cls, _ in table[name]}
    if classes & {'B', 'C', 'D', 'X'}:
        return False
    return same_value(value, derived.get(name, defaults(table, name)))


def stage_menu(menu, original, kept, loader, adt, drop):
    """Edit only args fields, retaining the original menu and ADT's other properties."""
    patches = {}
    main = next(entry for entry in original['entry'] if entry['id'] == original['boot']['default'])
    selector = arg_map(kept)['piano-boot-args']
    new_loader = [word for word in loader if boot_args.name_of(word) not in drop]
    tail = kept[len(new_loader):]
    new_adt = boot_args.with_set(adt, selector, tail)
    for entry in original['entry']:
        if entry['id'] in (main['id'], main['id'] + '-diag'):
            words = entry['args'].split()
            patches[entry['id']] = ' '.join(word for word in words if boot_args.name_of(word) not in drop)
        elif entry['id'] == 'fastboot':
            words = entry['args'].split()
            patches[entry['id']] = ' '.join(words + boot_args.diagnostic_driver_args(words))
    updated = []
    for block in re.split(r'(?m)(?=^\[\[entry\]\]$)', menu):
        match = re.search(r'(?m)^id\s*=\s*"([^"]+)"\s*$', block)
        if match and match[1] in patches:
            value = patches[match[1]]
            refuse(any(c in value for c in '"\\\0') or len(value.encode()) > boot_args.line_max(value.split()),
                   f'{match[1]}: invalid loader line')
            block, count = re.subn(r'(?m)^args\s*=.*$', lambda _: f'args = "{value}"', block)
            refuse(count != 1, f'{match[1]}: expected one args field')
        updated.append(block)
    text = ''.join(updated)
    expected = [dict(entry, args=patches[entry['id']]) if entry['id'] in patches else entry
                for entry in original['entry']]
    refuse(common.toml_loads(text) != dict(original, entry=expected), 'unrelated ESP menu content changed')
    merged, status = boot_args.merged(' '.join(new_loader), new_adt)
    refuse(status != 'appended' or merged.split() != kept, 'new loader+ADT does not reproduce the minimal line')
    for entry in original['entry']:
        if entry['id'] == main['id'] + '-diag':
            before, status = boot_args.merged(entry['args'], adt)
            after, new_status = boot_args.merged(patches[entry['id']], new_adt)
            refuse(status != 'appended' or new_status != status or after.split() != [
                word for word in before.split() if boot_args.name_of(word) not in drop
            ], 'timed-reset entry changed beyond the audited removals')
    return text, new_adt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base', required=True, help='c17.8 source revision')
    parser.add_argument('--capture', required=True, type=Path)
    parser.add_argument('--menu', required=True, type=Path, help='archived unixnu.toml')
    parser.add_argument('--adt', required=True, type=Path, help='archived ADT for this entry')
    parser.add_argument('--gpt-dir', type=Path, help='captured GPT copies and store header, when dropping explicit store arguments')
    parser.add_argument('--seed', type=Path, help='archived Data seed accompanying --gpt-dir')
    parser.add_argument('--iomfb-abi', type=int, choices=(1, 2),
                        help='verified IOMobileFramebuffer ABI for the installed and staged KC profile')
    parser.add_argument('--out', required=True, type=Path, help='directory for staged menu and ADT')
    parser.add_argument('--line', required=True, type=Path, help='staged merged boot line')
    parser.add_argument('--write', action='store_true')
    parser.add_argument('--drop-token', action='append', default=[], metavar='TOKEN',
                        help='remove this exact installed token as part of an intentional change')
    parser.add_argument('--expect-change', action='append', default=[], metavar='NAME:BEFORE:AFTER',
                        help='require this exact effective change; repeat for each intended difference')
    args = parser.parse_args()

    expected = {}
    for change in args.expect_change:
        fields = change.split(':', 2)
        if len(fields) != 3 or not all(fields) or fields[0] in expected:
            parser.error(f'invalid or duplicate expected change: {change}')
        name, before_value, after_value = fields
        expected[name] = before_value, after_value

    old, old_hold = archived_profile(args.base, args.iomfb_abi)
    new, new_hold = profile(REPO, args.iomfb_abi)
    harness = harness_rules(HARNESS, new)
    legacy, live = read_capture(args.capture)
    menu, adt = args.menu.read_text(), args.adt.read_bytes()
    config = common.toml_loads(menu)
    old_words = arg_map(live)
    main = next(entry for entry in config['entry'] if entry['id'] == config['boot']['default'])
    loader = main['args'].split()
    old_merged, status = boot_args.merged(main['args'], adt)
    refuse(status != 'appended' or old_merged.split() != live, 'archived loader+ADT does not match the live line')
    refuse(boot_args.legacy_clip(old_merged.encode()).decode().split() != legacy,
           'archived loader+ADT does not reproduce the clipped kern.bootargs')
    refuse(set(old_words) - new.keys(), f'unclassified arguments: {sorted(set(old_words) - new.keys())}')
    refuse(bool(args.gpt_dir) != bool(args.seed), 'supply both --gpt-dir and --seed')
    derived = {'droidvm-utc': clock_floor(adt)}
    if args.gpt_dir:
        derived.update(derived_store(args.gpt_dir, args.seed))
        for key in STORE_KEYS:
            refuse(key in old_words and not same_value(old_words[key], derived[key]),
                   f'{key}: explicit live value differs from GPT, seed or store-header evidence')
    else:
        refuse(any(key in old_words for key in STORE_KEYS), 'explicit store arguments need archived GPT and seed evidence')

    drop_tokens = set(args.drop_token)
    governed = set(harness['installed-loader']) | set(harness['installed-merged'])
    protected = sorted(word for word in drop_tokens if boot_args.name_of(word) in governed)
    refuse(protected, f'cannot drop governed harness token(s): {", ".join(protected)}')
    refuse(drop_tokens - set(live), f'requested tokens absent from installed line: {sorted(drop_tokens - set(live))}')
    keep = [word for word in live if word not in drop_tokens and not allowed_to_drop(word, new, derived)]
    candidate = keep if args.write else args.line.read_text().split()
    require_harness('staged merged line', candidate, harness['installed-loader'] | harness['installed-merged'])
    keys = old.keys() | new.keys()
    preset_keys = {name for name, rows in new.items() if any(cls == 'P' for cls, _ in rows)}
    preset_keys.add('piano-gpu-hfi')  # the table also contains the inactive HFI entry
    # The installed captures use the Android preset with no per-knob overrides. Refuse a capture
    # outside that contract instead of guessing the unrelated board fallback values.
    refuse(bool(preset_keys & old_words.keys()) or old_words.get('piano-gpu-android-curve') == '0',
           'installed proof requires the unmodified GPU preset')
    before = resolve(old_words, old, derived, keys, preset_keys, old_hold if args.iomfb_abi else None)
    new_words = arg_map(candidate)
    refuse(set(new_words) - new.keys(), f'unclassified staged arguments: {sorted(set(new_words) - new.keys())}')
    after = resolve(new_words, new, derived, keys, preset_keys, new_hold if args.iomfb_abi else None)
    diff = sorted(key for key in keys if not same_value(before[key], after[key]))
    for key in diff:
        print(f'{key}: {before[key]} -> {after[key]}', file=sys.stderr)
    mismatches = set(diff) ^ expected.keys()
    for key in set(diff) & expected.keys():
        if not same_value(before[key], expected[key][0]) or not same_value(after[key], expected[key][1]):
            mismatches.add(key)
    refuse(mismatches, f'effective changes differ from expectations: {", ".join(sorted(mismatches))}')
    refuse(candidate != keep, 'the staged line differs from the canonical list of removals')

    removed = set(old_words) - arg_map(keep).keys()
    new_menu, new_adt = stage_menu(menu, config, keep, loader, adt, removed)
    check_menu_harness(common.toml_loads(new_menu), new_adt, harness)
    refuse(clock_floor(new_adt) != derived['droidvm-utc'], 'the RTC-invalid floor changed')
    line = ' '.join(keep)
    output = {args.line: (line + '\n').encode(), args.out / 'unixnu.toml': new_menu.encode(),
              args.out / 'kernel.macho.adt': new_adt}
    for path, content in output.items():
        if args.write:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(content)
        else:
            refuse(path.read_bytes() != content, f'{path}: staged output differs from proved data')
    print(f'{args.capture.name}: loader {len(loader)} tokens, merged {len(live)} -> {len(keep)} '
          f'tokens ({len(" ".join(live).encode())} -> {len(line.encode())} bytes)')
    print(f'{len(keys)} governed knobs compared, {len(diff)} effective differences, {len(removed)} removed tokens')
    print('removed: ' + ' '.join(word for word in live if boot_args.name_of(word) in removed))


if __name__ == '__main__':
    main()
