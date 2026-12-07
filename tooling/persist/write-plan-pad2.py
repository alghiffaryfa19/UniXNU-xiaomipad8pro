#!/usr/bin/env python3
"""The pad2 write plan (LAYOUT.md installer stages 3-5, M6 + M8): every write the scripted install performs on one unit,
derived from its unit layout profile and checked against what is on disk for the tablet. Host only; nothing touches a device.

  write-plan-pad2.py --profile PROFILE.json [--out DIR] [--backup-dir DIR] [--esp-record REC.json] [--boot-record BOOT.json]
                     [--store-header HDR.bin] [--store-runs RUNS.txt --store-pages PAGES.img] [--shared-image IMG]
                     [--rootfs-image ROOT.ext4] [--allow-missing]

The plan's write kinds (each entry: where (LUN, LBAs, bytes), the producer command, the source file + sha256, the read-back,
and the guard that refuses it on unexpected state):
  gpt      the new LUN 0 tables of build-gpt-pad2.py (backup region first, then primary, each read back)
  store    the fresh bound Data store on the profile's store partition at data-store-lba: pool pages (the pad1 cutover way:
           packed runs restored first), then header + presence bitmap as one file LAST (maint-session.py store-fresh)
  esp      the ESP image onto the profile's esp partition (maint-session.py esp; the M8 args are computed here and the build
           record is checked against them: -H, --esp-blocks, --store-bounds, data-store-lba, the pool-only arguments)
  shared   the host-made HFSX volume metadata onto shared_data: the first MiB + the last 8 KiB (maint-session.py shared-format;
           pad1's recipe: newfs_hfs -s -v Shared, no -J, Owners disabled on first mount). The triple-os policy only: the
           full-disk-macos table (the 128 GB class) has no shared_data, so no such write is planned
  rootfs   the optional Ubuntu root image onto linux_rootfs (maint-session.py linux-data-root --root-part linux_rootfs);
           without --rootfs-image the partition stays empty (the macOS entry needs no root: it boots the pool). The
           triple-os policy only: full-disk-macos has no linux_rootfs. --shared-image / --rootfs-image for a profile whose
           table lacks the partition are refused

Every kind is READY (its inputs exist and validate) or MISSING (named producer, so the install refuses the stage until the
input is built). The plan refuses itself: no write may touch entries 1-33, the reserved tail, any _b or firmware partition,
or another LUN than 0 and boot_a's. Only the write kinds whose partition the selected policy's table holds are emitted.

  write-plan-pad2.py --profile PROFILE.json --check PLAN.json   re-verify an emitted plan against the profile, unchanged
"""
import argparse
import hashlib
import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402
import unit_profile  # noqa: E402

B = common.LBA
MiB = 1 << 20


def sha(path):
    return common.sha(path)


def entry_of(layout, name):
    for e in layout.table['entries']:
        if e['name'] == name:
            return e
    raise SystemExit(f'the unit profile has no {name} partition')


def guard_write(layout, first_lba, blocks, what):
    """Every planned write is inside one of the profile's own partitions (or the GPT update's fixed regions) — never entries
    1-33, never the reserved tail, never beyond LastUsable."""
    last = first_lba + blocks - 1
    if last > layout.table['last_usable']:
        raise SystemExit(f'{what}: LBA {first_lba}+{blocks} leaves the usable range ({layout.table["last_usable"]})')
    for e in layout.table['entries']:
        if e['first'] <= first_lba and last <= e['last']:
            return e['name']
    reserved = (layout.table.get('reserved_tail') or {}).get('first')
    if reserved and first_lba >= reserved:
        raise SystemExit(f'{what}: LBA {first_lba}+{blocks} is in the reserved tail (from LBA {reserved}): no tool may allocate '
                         'or write it (owner decision 2026-12-01)')
    raise SystemExit(f'{what}: LBA {first_lba}+{blocks} is inside no partition of the unit profile (entries 1-33 are never written)')


def esp_args_of(layout):
    """M8: the build-esp.py arguments for this unit's pool ESP — the pad1 pool line with this table's numbers computed in:
    -H (esp_first), --esp-blocks, --store-bounds (macos_data first..last), and the kernel arguments whose only pad1/pad2
    difference is data-store-lba and the sizes (data-store-part=macos_data is accepted by the installed driver, as pad1 boots
    with it; native-ufs-root=1 native-ufs-pool-only=1 unchanged: one pool, in the bound store)."""
    esp = entry_of(layout, 'esp')
    store = entry_of(layout, 'macos_data' if any(e['name'] == 'macos_data' for e in layout.table['entries']) else 'macos_store')
    line = ('native-ufs-root=1 native-ufs-pool-only=1 native-ufs-shared-part=shared_data data-store-part={part} '
            'data-store-lba={lba} data-persist=2 data-store-concurrent=2 piano-boot-guard=180 union-hide-lower=1 '
            'piano-boot-args=macos').format(part=store['name'], lba=layout.data_store_lba)
    args = ['--esp-hiddsec', str(layout.esp_first), '--esp-blocks', str(layout.esp_blocks),
            '--store-bounds', str(store['first']), str(store['last'])]
    for word in line.split():
        args += ['--arg', word]
    return {'builder': 'tooling/persist/build-esp.py', 'args': args, 'kernel_arguments': line.split(),
            'data_store_lba': layout.data_store_lba, 'esp_first': layout.esp_first, 'esp_blocks': layout.esp_blocks,
            'store_bounds': [store['first'], store['last']], 'seed_gib': layout.table['seed_gib'],
            'note': 'pad1\'s pool line with this table\'s numbers: only data-store-lba and the sizes differ '
                    f'(pad1: data-store-lba 90734586, ESP -H 90139648 x {common.ESP_BLOCKS} blocks, seed 128 GiB)'}


def check_esp_record(layout, record_path, kc=None):
    """The ESP build record against the M8 numbers: geometry (-H, blocks), the bound store (partition, first LBA == the
    computed data-store-lba, the window of its seed, the partition bounds), the seed identity, and the default entry's
    command line through the pad1 pool gate with this table's numbers. The gate accepts BOTH the explicit pool line
    (data-store-part= data-store-lba= on the line) and the args-governance step 2 derived line (the tokens off the line,
    the kext re-derives them from the GPT): the record's store carries the effective values either way (pool_store's
    record at build time), so they stand in for a dropped token — the same stand-in as common.check_pool_shared_esp.
    KC, when given, must implement the derived binding for a derived line (common.kc_has_derived_store)."""
    record = json.loads(Path(record_path).read_text())
    problems = []
    partition = record.get('partition') or {}
    if partition.get('first_lba') != layout.esp_first:
        problems.append(f'partition.first_lba {partition.get("first_lba")} != -H {layout.esp_first}')
    if partition.get('blocks') != layout.esp_blocks:
        problems.append(f'partition.blocks {partition.get("blocks")} != --esp-blocks {layout.esp_blocks}')
    store = entry_of(layout, 'macos_data' if any(e['name'] == 'macos_data' for e in layout.table['entries']) else 'macos_store')
    want_store = {'partition': store['name'], 'first_lba': layout.data_store_lba, 'blocks': layout.table['window_blocks'],
                  'bound': True, 'partition_first_lba': store['first'], 'partition_last_lba': store['last'], 'resume_only': True}
    got_store = record.get('store') or {}
    if any(got_store.get(k) != v for k, v in want_store.items()):
        problems.append(f'store {got_store} != the computed bound window {want_store}')
    seed = record.get('seed') or {}
    if seed.get('store_blocks') != layout.table['window_blocks'] or seed.get('pages') != layout.table['seed_gib'] * 262144:
        problems.append(f'seed {seed.get("pages")} pages / store {seed.get("store_blocks")} blocks != the profile\'s '
                        f'{layout.table["seed_gib"]} GiB pool (window {layout.table["window_blocks"]})')
    line = (record.get('cmdlines') or {}).get(record.get('default'), '')
    if line:
        words = line.split()
        names = {w.split('=', 1)[0] for w in words if '=' in w}
        derived = 'data-store-part' not in names and 'data-store-lba' not in names
        if derived:
            if kc is not None and not common.kc_has_derived_store(kc):
                problems.append('the line is the derived one (no data-store-part / data-store-lba) and the KC does not '
                                're-derive the store from the GPT (no kc_has_derived_store support): it never boots')
            # the governed line's effective values are the record's store (the computed bound window: checked above)
            if 'data-store-part' not in names and got_store.get('partition'):
                words.append(f'data-store-part={got_store["partition"]}')
            if 'data-store-lba' not in names and got_store.get('first_lba') is not None:
                words.append(f'data-store-lba={got_store["first_lba"]}')
        try:
            common.pool_store(words, seed, bounds=(store['first'], store['last']), esp_first=layout.esp_first)
        except ValueError as exc:
            problems.append(f'the default entry\'s line fails the pool gate: {exc}')
    else:
        problems.append('the record has no default command line')
    return record, problems


def check_boot_pair(layout, esp_record, boot_record):
    """The FD/ADT pins (the pair rule, host side): the selector's DarwinBoot bound must take the ESP default entry's RAM
    window. The selector bytes (selector.c + FD) are unit-agnostic; what is unit state — the SDAM flag byte, the companion
    partitions, boot_a's own GPT entry — is guarded on the tablet by maint-session, never assumed here."""
    if not esp_record:
        return None, ['no ESP record: the ADT\'s RAM window is unknown']
    window = esp_record.get('ram_window')
    if window is None:
        return None, ['the ESP record has no ram_window (an ADT-less ESP boots 256 MiB)']
    bound = boot_record.get('fd_bound')
    if bound is None:
        return window, [f'the boot record has no fd_bound (a FD without darwinboot/0001 takes 8 GiB = '
                        f'{common.OLD_DARWINBOOT_WINDOW_MAX >> 20} MiB)']
    if window > common.OLD_DARWINBOOT_WINDOW_MAX and bound < window:
        return window, [f'pair rule: the selector\'s DarwinBoot bound {bound >> 20} MiB < the ESP\'s window '
                        f'{window >> 20} MiB: that pair never boots — write boot_a first (maint-session boot-a), and the '
                        'pair rule on the tablet refuses the ESP until then']
    return window, []


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--profile', type=Path, required=True, help='the unit layout profile (unit_profile.py)')
    p.add_argument('--out', type=Path, default=common.DEVICE / 'out/persistent')
    p.add_argument('--backup-dir', type=Path, help='the backup set holding this unit\'s stock sda-gpt-head.bin/-tail.bin '
                   '(pins the gpt kind; otherwise the plan names build-gpt-pad2.py as the producer)')
    p.add_argument('--gpt-record', type=Path, help='out/persistent/gpt.json (gpt-head.bin/gpt-tail.bin beside it): the built '
                   'tables\' sha256 pins')
    p.add_argument('--esp-record', type=Path, help='the pool ESP\'s build record (its image beside it)')
    p.add_argument('--kc', type=Path, help='the ESP\'s kernel collection file: for a derived (args-governance step 2) '
                   'default line, it must implement the derived store binding (common.kc_has_derived_store)')
    p.add_argument('--boot-record', type=Path, help='the selector\'s boot record (boot.json / boot-v*.json with the signed '
                   'entry and its fd_bound)')
    p.add_argument('--boot-image', help='the signed selector image name in the boot record')
    p.add_argument('--store-header', type=Path, help='the 4096-byte SHNGDATA header block (kBound at data-store-lba)')
    p.add_argument('--store-runs', type=Path, metavar='RUNS.txt', help="the packed pool pages' runs (\"SRC DST COUNT\": pad1's packer emits SRC=DST; a rehearsal file may use 0)")
    p.add_argument('--store-pages', type=Path, help='the pool pages (the runs\' concatenation)')
    p.add_argument('--shared-image', type=Path, help='the host-made full-size sparse HFSX image of shared_data')
    p.add_argument('--rootfs-image', type=Path, help='the prepared Ubuntu root.ext4 (grown to the profile\'s linux_rootfs)')
    p.add_argument('--check', type=Path, help='re-verify an emitted plan against the profile instead of writing one')
    p.add_argument('--emit-header', type=Path, metavar='OUT.bin',
                   help='write the fresh store\'s 4096-byte SHNGDATA header block (kBound at data-store-lba, the seed '
                        'identity of --esp-record) instead of a plan; store-fresh --store-header takes it')
    a = p.parse_args()

    try:
        layout, source = unit_profile.resolve(a.profile, None)
    except ValueError as exc:
        # a stale profile, an unmarked one, or a REFUSED detection (detect-unit.py): no plan is derived from it
        raise SystemExit(f'REFUSED: {exc}') from None
    if layout.legacy:
        raise SystemExit(f'{a.profile}: the fixed pad1 layout never comes from a profile')
    installable, refused = layout.installable
    if not installable:   # the A/B size rule: a table of names the installed driver refuses has no write plan
        raise SystemExit(f'{a.profile}: refused for install — its table names {", ".join(refused)}, partitions the installed '
                         'driver refuses (RootLayout.h); no plan is derived from it')
    if a.emit_header:
        if not a.esp_record:
            raise SystemExit('--emit-header needs --esp-record (the pool ESP record carries the seed identity)')
        record = json.loads(Path(a.esp_record).read_text())
        identity = (record.get('seed') or {}).get('identity_sha256')
        if not re.fullmatch(r'[0-9a-f]{64}', identity or ''):
            raise SystemExit(f'{a.esp_record}: its record names no seed identity')
        pages = layout.table['seed_gib'] * 262144
        block = common.store_header_block(pages, identity, 1, flags=common.BOUND, bound_lba=layout.data_store_lba)
        a.emit_header.write_bytes(block)
        print(f'{a.emit_header}: the fresh store header ({pages} pages, bound to LBA {layout.data_store_lba}, seed '
              f'{identity[:16]}); store-fresh writes it with the bitmap LAST, after the pool pages')
        return
    if a.check:
        plan = json.loads(a.check.read_text())
        want = json.loads(json.dumps({'layout': layout.table, 'esp_args': esp_args_of(layout)}))
        if plan.get('layout') != want['layout'] or plan.get('esp_args') != want['esp_args']:
            raise SystemExit(f'{a.check.name}: its layout or esp_args differ from the profile\'s (rebuild the plan)')
        for kind, entry in (plan.get('writes') or {}).items():
            for w in entry:
                if kind == 'gpt' or 'first_lba' not in w:
                    continue   # the tables' own two regions (LBA 0-5 and the tail: outside every partition by design,
                               # re-derived from this profile, validated on the tablet) and boot_a (LUN 4, not LUN 0)
                guard_write(layout, w['first_lba'], w['blocks'], f'{kind}: {w.get("what", "")}')
        print(f'{a.check.name}: the plan matches the profile ({", ".join(sorted(plan.get("writes") or {}))})')
        return

    table = layout.table
    esp_args = esp_args_of(layout)
    writes, notes = {}, []

    # -- gpt: the two stock bins and the built tables -------------------------------------------------------------------------------
    gpt = {'what': f'LUN 0 GPT: userdata shrunk to {table["entries"][0]["blocks"] // 262144} GiB, '
                   + ', '.join(f'{e["name"]} #{e["number"]}' for e in table['entries'][1:]),
            'builder': 'tooling/persist/build-gpt-pad2.py --backup-dir BACKUP --profile PROFILE.json --out OUT',
            'write_order': 'new-backup.bin first (dd bs=4096 seek=%d), then new-primary.bin (seek 0), each read back '
                           '(maint-session.py gpt)' % (layout.tail_lba,),
            'first_lba': 0, 'blocks': 6, 'entries': []}
    for name in ('new-backup.bin', 'new-primary.bin'):
        gpt['entries'].append({'file': name, 'first_lba': layout.tail_lba if name.startswith('new-backup') else 0,
                               'blocks': 5 if name.startswith('new-backup') else 6})
    pins = {}
    if a.backup_dir:
        bins = Path(a.backup_dir)
        head = bins / 'sda-gpt-head.bin'
        tail = bins / 'sda-gpt-tail.bin'
        if not head.is_file() or not tail.is_file():
            raise SystemExit(f'{bins}: no sda-gpt-head.bin / sda-gpt-tail.bin')
        profile_pins = (json.loads(Path(a.profile).read_text()).get('stock_gpt') or {})
        if profile_pins:
            got_head = sha(head)
            got_tail = hashlib.sha256(tail.read_bytes()[B:]).hexdigest()   # the pin is the tail bin's LAST 5 LBAs
            if got_head != profile_pins.get('head_sha256'):
                raise SystemExit(f'{head}: sha256 {got_head[:16]} != the profile\'s stock pin '
                                 f'{str(profile_pins.get("head_sha256"))[:16]}: wrong stock tables')
            if got_tail != profile_pins.get('tail_sha256'):
                raise SystemExit(f'{tail}: its last 5 LBAs hash {got_tail[:16]} != the profile\'s stock pin '
                                 f'{str(profile_pins.get("tail_sha256"))[:16]}')
            gpt['stock_pins'] = {'head_sha256': got_head, 'tail_last5_sha256': got_tail}
        gpt['status'] = 'READY'
        gpt['backup_dir'] = str(bins)
    else:
        gpt['status'] = 'MISSING'
        notes.append('gpt: give --backup-dir (the stage-2 backup set with the stock sda bins)')
    if a.gpt_record:
        record = json.loads(Path(a.gpt_record).read_text())
        gpt['built'] = {name: record.get(name) for name in ('gpt-head.bin', 'gpt-tail.bin')}
        gpt['status'] = 'BUILT'
    writes['gpt'] = [gpt]

    # -- store: the fresh bound window at data-store-lba ---------------------------------------------
    store_e = entry_of(layout, 'macos_data' if any(e['name'] == 'macos_data' for e in table['entries']) else 'macos_store')
    window, first = table['window_blocks'], layout.data_store_lba
    guard_write(layout, first, window, 'store window')
    bitmap_blocks = common.bitmap_blocks(table['seed_gib'] * 262144)
    store = {'what': f'the fresh bound store on {store_e["name"]} #{store_e["number"]}: window LBA {first}-{first + window - 1} '
                     f'({window} blocks, W({table["seed_gib"]}) = {table["seed_gib"]}*262144 + 8*{table["seed_gib"]} + 1) below the '
                     f'1 GiB reserve (ends {store_e["last"] - common.RESERVE_BLOCKS})',
             'step': 'maint-session.py store-fresh --store-header HDR.bin [--store-runs RUNS.txt --store-pages PAGES.img '
                     '[--store-head PACKER-HEAD.img]]',
             'order': 'the packed pool pages first (restore-list, the pad1 cutover way), then the header + presence bitmap '
                      '(the packer head\'s bytes, else derived from the runs) as one file LAST',
             'first_lba': first, 'blocks': window,
             'pool_pages_producer': 'pad1\'s kit-macos-128g way: the APFS pool from the c17 seed, resized on a host clone '
                                    '(kit-macos-128g/build-128g-pool.py), packed to runs + pages (pack-store), the store made '
                                    'for the %d GiB seed whose identity the ESP record carries' % table['seed_gib'],
             'status': 'MISSING' if not a.store_header else 'READY'}
    if a.store_header:
        header = common.store_header(Path(a.store_header).read_bytes())
        if header.get('state') != 'valid' or header.get('bound_lba') != first or \
                header.get('pages') != table['seed_gib'] * 262144:
            raise SystemExit(f'{a.store_header}: not the fresh window\'s header (got {header})')
        store['header'] = {'file': str(a.store_header), 'sha256': sha(a.store_header), 'identity': header.get('identity'),
                           'bitmap_blocks': bitmap_blocks, 'head_bitmap_blocks': 1 + bitmap_blocks}
    if a.store_pages or a.store_runs:
        if not (a.store_pages and a.store_runs):
            raise SystemExit('--store-runs and --store-pages go together')
        page_first = first + 1 + bitmap_blocks
        total, count = 0, 0
        for k, line in enumerate(Path(a.store_runs).read_text().splitlines()):
            f = line.split()
            if len(f) != 3 or any(not x.isdecimal() for x in f):
                raise SystemExit(f'{a.store_runs} line {k}: expected "SRC DST COUNT"')
            dst, blocks_n = int(f[1]), int(f[2])
            if int(f[0]) not in (0, dst):   # pad1's packer emits SRC=DST; restore-list ignores column 1
                raise SystemExit(f'{a.store_runs} line {k}: column 1 is only carried, it must be 0 or the destination itself')
            guard_write(layout, dst, blocks_n, f'store pages run {k}')
            if dst < page_first or dst + blocks_n > first + window:
                raise SystemExit(f'{a.store_runs} line {k}: LBA {dst}+{blocks_n} outside the window\'s page area '
                                 f'({page_first}-{first + window - 1})')
            total += blocks_n
            count += 1
        size = Path(a.store_pages).stat().st_size
        if size != total * B:
            raise SystemExit(f'{a.store_pages}: {size} bytes, the runs hold {total * B}')
        store['pages'] = {'runs_file': str(a.store_runs), 'runs': count, 'pages_blocks': total,
                          'file': str(a.store_pages), 'sha256': sha(a.store_pages)}
    writes['store'] = [store]
    if not a.store_header:
        notes.append('store: --store-header (write-plan-pad2.py --emit-header makes it once the ESP record exists)')

    # -- esp: the pool ESP onto the profile's esp partition ------------------------------------------
    esp_e = entry_of(layout, 'esp')
    guard_write(layout, esp_e['first'], esp_e['blocks'], 'esp')
    esp_entry = {'what': f'the pool ESP onto esp #{esp_e["number"]} (LBA {esp_e["first"]}+{esp_e["blocks"]}, '
                         f'{esp_e["blocks"] * B >> 30} GiB)',
                 'step': f'maint-session.py esp --esp {Path(a.esp_record).stem + ".img" if a.esp_record else "ESP.img"}',
                 'dd': common.esp_partition(layout.esp_first, layout.esp_blocks)['dd'],
                 'first_lba': esp_e['first'], 'blocks': esp_e['blocks'], 'args': esp_args, 'status': 'MISSING'}
    if a.esp_record:
        record, problems = check_esp_record(layout, a.esp_record, kc=a.kc)
        esp_entry.update({'record': str(a.esp_record), 'image': record.get('image'), 'sha256': record.get('sha256'),
                          'default': record.get('default')})
        if problems:
            raise SystemExit(f'{a.esp_record}: ' + '; '.join(problems))
        image = Path(a.esp_record).with_name(record.get('image') or '')
        if image.is_file() and sha(image) == record.get('sha256'):
            esp_entry['status'] = 'READY'
        else:
            notes.append(f'esp: {record.get("image")} missing or not its record\'s sha256')
    writes['esp'] = [esp_entry]

    # -- the kinds of the triple-os policy only: full-disk-macos (the 128 GB class) has neither partition ----------------
    present = {e['name'] for e in table['entries']}
    for option, name, given in (('--shared-image', 'shared_data', a.shared_image), ('--rootfs-image', 'linux_rootfs', a.rootfs_image)):
        if name not in present and given:
            raise SystemExit(f'{a.profile}: its {table.get("policy", "pad2-size-rule")} table has no {name} partition, so '
                             f'{option} has nothing to write (the triple-os policy has it; rebuild the profile with that '
                             'policy, or drop the option)')

    # -- shared: the host-made HFSX metadata ---------------------------------------------------------
    if 'shared_data' in present:
        shared_e = entry_of(layout, 'shared_data')
        guard_write(layout, shared_e['first'], shared_e['blocks'], 'shared_data')
        shared_entry = {'what': f'shared_data #{shared_e["number"]} (LBA {shared_e["first"]}+{shared_e["blocks"]}, '
                                f'{shared_e["blocks"] * B >> 30} GiB): the host-made HFSX volume metadata',
                        'step': f'maint-session.py shared-format --shared-image IMG --shared-head-mib 64',
                        'recipe': 'newfs_hfs -s -v Shared <full-size sparse image> (no -J: non-journaled; -s: case-sensitive, '
                                  'the HX signature); Owners disabled on the tablet\'s first macOS (vsdbutil -d / mount policy), '
                                  'pad1\'s TRIPLE-OS doc section 7; Ubuntu mounts PARTLABEL=shared_data hfsplus rw,force',
                        'first_lba': shared_e['first'], 'blocks': shared_e['blocks'], 'head_mib': 64, 'status': 'MISSING'}
        if a.shared_image:
            n = Path(a.shared_image).stat().st_size
            if n != shared_e['blocks'] * B:
                raise SystemExit(f'{a.shared_image}: {n} bytes, the partition is {shared_e["blocks"] * B}')
            with Path(a.shared_image).open('rb') as f:
                f.seek(1024)   # the HFS+ volume header sits 1024 bytes into the volume
                vh = f.read(512)
            if vh[0:2] != b'HX':
                raise SystemExit(f'{a.shared_image}: no HX signature at 1024 (got {vh[0:2]!r})')
            jib, block_size, total_blocks = common.hfsx_volume_header(vh)   # the HFS+ volume header is big-endian
            if jib != 0 or total_blocks * block_size != shared_e['blocks'] * B:
                raise SystemExit(f'{a.shared_image}: journaled (jib {jib}) or wrong size ({total_blocks} x {block_size})')
            shared_entry.update({'image': str(a.shared_image), 'sha256': sha(a.shared_image), 'status': 'READY'})
        writes['shared'] = [shared_entry]
        if not a.shared_image:
            notes.append('shared: --shared-image (format it: truncate a full-size sparse file, newfs_hfs -s -v Shared FILE)')

    # -- rootfs: optional (left empty unless --rootfs-image) -----------------------------------------
    if 'linux_rootfs' in present:
        rootfs_e = entry_of(layout, 'linux_rootfs')
        guard_write(layout, rootfs_e['first'], rootfs_e['blocks'], 'linux_rootfs')
        rootfs_entry = {'what': f'linux_rootfs #{rootfs_e["number"]} (LBA {rootfs_e["first"]}+{rootfs_e["blocks"]}, '
                                f'{rootfs_e["blocks"] * B >> 30} GiB)',
                        'policy': 'left empty unless --rootfs-image: the macOS entry needs no root (it boots the pool)',
                        'step': 'maint-session.py linux-data-root --root-part linux_rootfs --root-image IMG --root-sha256 SHA',
                        'grow_producer': 'the prepared 80 GiB Ubuntu v1.6.4 root.ext4 grown to this partition: e2fsck -fy IMG && '
                                         f'resize2fs IMG {rootfs_e["blocks"]} (4096-byte blocks), then e2fsck -fn',
                        'first_lba': rootfs_e['first'], 'blocks': rootfs_e['blocks'], 'status': 'EMPTY'}
        if a.rootfs_image:
            n = Path(a.rootfs_image).stat().st_size
            if n % B or n > rootfs_e['blocks'] * B or n == 0:
                raise SystemExit(f'{a.rootfs_image}: {n} bytes, a whole number of 4 KiB blocks inside linux_rootfs')
            rootfs_entry.update({'image': str(a.rootfs_image), 'bytes': n, 'sha256': sha(a.rootfs_image), 'status': 'READY'})
        writes['rootfs'] = [rootfs_entry]

    # -- boot_a: the selector, with the FD/ADT pins checked ------------------------------------------
    esp_record = json.loads(Path(a.esp_record).read_text()) if a.esp_record else None
    boot_entry = {'what': 'boot_a (LUN 4) <- the signed selector image (pad1\'s bytes are unit-agnostic: the FD finds the '
                          'ESP by content, the selector reads the SDAM flag byte; the unit pins are state, guarded on the '
                  'tablet)',
                  'step': 'maint-session.py boot-a --boot-image BOOT-signed.img',
                  'lun': 4, 'status': 'MISSING'}
    if a.boot_record:
        record = json.loads(Path(a.boot_record).read_text())
        name = a.boot_image or next(iter(record.get('signed') or {}), None)
        entry = (record.get('signed') or {}).get(name or '')
        if not entry or not entry.get('sha256'):
            raise SystemExit(f'{a.boot_record}: no signed entry{name and " " + name}')
        boot_entry.update({'record': str(a.boot_record), 'image': name, 'sha256': entry.get('sha256'),
                           'fd_bound': entry.get('fd_bound') or common.boot_fd_bound(record)})
        image = Path(a.boot_record).with_name(name or '')
        if image.is_file() and sha(image) == entry.get('sha256'):
            boot_entry['status'] = 'READY'
        else:
            notes.append(f'boot_a: {name} missing or not its record\'s sha256')
        if esp_record:
            window, problems = check_boot_pair(layout, esp_record, boot_entry)
            boot_entry['esp_ram_window'] = window
            boot_entry['pair'] = 'ok' if not problems else '; '.join(problems)
            if problems and all('no ' not in x for x in problems):
                for problem in problems:
                    if 'pair rule' in problem:
                        raise SystemExit(problem)
    writes['boot_a'] = [boot_entry]

    plan = {'status': 'PLAN (host-derived, nothing written)', 'profile': str(a.profile), 'layout_source': source,
            'layout': table, 'esp_args': esp_args, 'writes': writes,
            'notes': notes,
            'never': {'reserved_tail': table.get('reserved_tail'), 'entries_1_33': 'never written',
                      'firmware_and_b': 'xbl/abl/tz/hyp/vbmeta/dtbo/persist/modem, every _b, LUN 1-3/5: never; LUN 4: boot_a '
                                        'only (companions restore-only)'}}
    a.out.mkdir(parents=True, exist_ok=True)
    common.write_json(a.out / 'pad2-write-plan.json', plan)
    lines = [f'# pad2 write plan ({layout.kind}, profile {Path(a.profile).name})',
             f'# LUN 0 {table["blocks"]} blocks; data-store-lba {layout.data_store_lba}; ESP -H {layout.esp_first} '
             f'+{layout.esp_blocks}; store bounds {esp_args["store_bounds"][0]}..{esp_args["store_bounds"][1]}; '
             f'reserved tail {table["reserved_tail"]["first"]}-{table["reserved_tail"]["last"]} (never written)', '']
    for kind, items in writes.items():
        for w in items:
            lines.append(f'{kind:8} [{w.get("status", "?"):6}] {w.get("what", "")}')
            if w.get('sha256'):
                lines.append(f'         sha256 {w["sha256"]}')
    for note in notes:
        lines.append(f'note     {note}')
    (a.out / 'pad2-write-plan.txt').write_text('\n'.join(lines) + '\n')
    print('\n'.join(lines))


if __name__ == '__main__':
    main()
