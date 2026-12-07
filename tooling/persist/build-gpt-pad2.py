#!/usr/bin/env python3
"""The pad2 GPT builder (LAYOUT.md R5 / M2): the new LUN 0 tables of the scripted installer, from this unit's STOCK tables
(the NAS backup's gpt/sda-gpt-head.bin and sda-gpt-tail.bin, 6 x 4096 bytes each) and the size rule (layout-pad2.py).

  partition 34 userdata  3632128-257933306  ->  3632128-<shrunk>          (entry index 33: EndingLBA only)
  partitions 35..39 esp / macos_root_a / macos_root_b / macos_store [/ linux_area]   (entries 34-38 appended from the rule)
  entries CRC (header offset 88) and header CRC (offset 16) recomputed in both copies; nothing else changes.

Every stock partition keeps its index, number, LBAs, type GUID, unique GUID and attributes byte for byte; `userdata` keeps its
start, type GUID, unique GUID and attributes and moves only its end. First/LastUsable, both headers' geometry, the disk GUID,
the protective MBR, the entry count (64) and the backup GPT's place at the end of the disk stay where they are. New partitions
get deterministic unique GUIDs, uuid5(disk_guid, 'piano pad2: <name> (LUN 0 partition <n>)') — a rebuild gives the same tables.

Outputs (--out, default out/persistent): new-primary.bin (LBAs 0-5, 24576 bytes) and new-backup.bin (LBAs B-5..B-1, 20480 bytes;
the stock tail bin's first block is `userdata`'s last block and is deliberately NOT in the output — the writer never touches it),
pad2-gpt.json (every field, GUID and sha256) and pad2-gpt-diff.txt (every byte that differs from the stock bins, with the field
it belongs to). The script refuses to write them if any other byte differs, if the new table overlaps or leaves the usable range,
or if the result does not parse back to exactly the expected table. The tablet-side write order is backup region FIRST, then
primary, each with a read-back hash (INSTALL.en.md §6; persistent-boot.md §5 step gpt). Nothing touches a device.

  build-gpt-pad2.py --backup-dir DIR [--out DIR] [--guid NAME=GUID ...] [--profile UNIT_PROFILE.json]

--backup-dir holds the stock sda-gpt-head.bin / sda-gpt-tail.bin (env PIANO_PAD2_STOCK_GPT); it defaults to the NAS backup and
must never be written to — the script refuses an --out inside it. --profile is REQUIRED: a unit layout profile (unit_profile.py:
the default policy, an explicit triple-os / full-disk-macos spec, or a size-rule profile, which is refused for install) whose
table replaces any default and whose stock_gpt pins prove the bins are this unit's stock tables (no pin lives in this module:
one unit's sha256 pinned every other unit out; 2026-12-07 storage-SKU design D3). A profile without stock_gpt pins is refused:
record them from the unit's own backup set (install-pad2.sh's backup stage prints them).
"""
import argparse
import os
import struct
import sys
import uuid
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402
import layout_pad2  # noqa: E402

B = common.LBA
ENTRY = 128
ENTRY_COUNT = 64
# No stock-table pin lives in this module: a GPT's disk GUID and every unique GUID are per-unit random, so a module-wide
# sha256 accepted exactly ONE tablet (the 2026-12-07 storage-SKU design D3). The pins — the head bin's sha256 and the tail
# bin's LAST 5 LBAs — come from the unit profile's stock_gpt (unit_profile._gpt_pins), recorded from that unit's own backup
# set; read_stock refuses unpinned bins. Structure (not identity) is proven by parse_tables and build_tables' checks.
STOCK_HEAD, STOCK_TAIL = 'sda-gpt-head.bin', 'sda-gpt-tail.bin'
HEADER_FIELDS = [('signature', 0, '8s'), ('revision', 8, 'I'), ('header_size', 12, 'I'), ('header_crc32', 16, 'I'),
                 ('reserved', 20, 'I'), ('my_lba', 24, 'Q'), ('alternate_lba', 32, 'Q'), ('first_usable_lba', 40, 'Q'),
                 ('last_usable_lba', 48, 'Q'), ('disk_guid', 56, '16s'), ('entries_lba', 72, 'Q'), ('entry_count', 80, 'I'),
                 ('entry_size', 84, 'I'), ('entries_crc32', 88, 'I')]
ENTRY_FIELDS = [('type_guid', 0, 16), ('unique_guid', 16, 16), ('first_lba', 32, 8), ('last_lba', 40, 8), ('attributes', 48, 8),
                ('name', 56, 72)]


def header(block):
    return {n: struct.unpack_from('<' + f, block, o)[0] for n, o, f in HEADER_FIELDS}


def header_crc(block, size):
    h = bytearray(block[:size])
    h[16:20] = bytes(4)
    return zlib.crc32(h) & 0xffffffff


def entries_of(blob, count):
    out = []
    for i in range(count):
        e = blob[i * ENTRY:(i + 1) * ENTRY]
        if not any(e[:16]):
            continue
        t, u, first, last, attrs = struct.unpack_from('<16s16sQQQ', e, 0)
        out.append({'index': i, 'number': i + 1, 'name': e[56:128].decode('utf-16le').rstrip('\0'),
                    'type': str(uuid.UUID(bytes_le=t)).upper(), 'guid': str(uuid.UUID(bytes_le=u)).upper(),
                    'first_lba': first, 'last_lba': last, 'attributes': attrs})
    return out


def check_table(entries, first_usable, last_usable):
    used = sorted(entries, key=lambda e: e['first_lba'])
    for e in used:
        if not first_usable <= e['first_lba'] <= e['last_lba'] <= last_usable:
            raise SystemExit(f'partition {e["number"]} {e["name"]} leaves the usable range')
    for a, b in zip(used, used[1:]):
        if b['first_lba'] <= a['last_lba']:
            raise SystemExit(f'partitions {a["number"]} {a["name"]} and {b["number"]} {b["name"]} overlap')
    if len({e['guid'] for e in entries}) != len(entries):
        raise SystemExit('duplicate unique partition GUIDs')


def field_of(copy, offset, entries_offset, header_offset):
    """Name of the GPT field a byte offset (in the new head/tail files) belongs to."""
    if header_offset <= offset < header_offset + B:
        rel = offset - header_offset
        for n, o, f in HEADER_FIELDS:
            if o <= rel < o + struct.calcsize('<' + f):
                return f'{copy} header {n}'
        return f'{copy} header block +{rel}'
    if entries_offset <= offset < entries_offset + ENTRY_COUNT * ENTRY:
        rel = offset - entries_offset
        index, inner = divmod(rel, ENTRY)
        for n, o, size in ENTRY_FIELDS:
            if o <= inner < o + size:
                return f'{copy} entry index {index} (partition {index + 1}) {n}'
    return f'{copy} block {offset // B} +{offset % B}'


def parse_tables(head0, tail0):
    """The geometry checks of read_stock on the two raw 6-block copies: (h1, entries_blob, blocks, first_usable, last_usable)."""
    h1, h2 = header(head0[B:2 * B]), header(tail0[5 * B:6 * B])
    blocks = h1['alternate_lba'] + 1
    if h2['my_lba'] != blocks - 1 or h1['alternate_lba'] != blocks - 1 or h2['alternate_lba'] != 1:
        raise SystemExit(f'unexpected GPT header MyLBA/AlternateLBA: {h1}, {h2}')
    if h2['entries_lba'] != blocks - 5:
        raise SystemExit(f'the backup entry array sits at {h2["entries_lba"]}, not {blocks - 5}')
    for h, my, alt, elba in ((h1, 1, blocks - 1, 2), (h2, blocks - 1, 1, blocks - 5)):
        if (h['signature'], h['revision'], h['header_size'], h['my_lba'], h['alternate_lba'], h['entries_lba'], h['entry_count'],
                h['entry_size']) != (b'EFI PART', 0x10000, 92, my, alt, elba, ENTRY_COUNT, ENTRY):
            raise SystemExit(f'unexpected GPT header geometry: {h}')
    first_usable, last_usable = h1['first_usable_lba'], h1['last_usable_lba']
    if any(h1[key] != h2[key] for key in ('disk_guid', 'first_usable_lba', 'last_usable_lba')):
        raise SystemExit('the GPT copies disagree on the disk GUID or usable range')
    entries_blob = head0[2 * B:2 * B + ENTRY_COUNT * ENTRY]
    if (tail0[B:3 * B] != entries_blob or zlib.crc32(entries_blob) & 0xffffffff != h1['entries_crc32']
            or h2['entries_crc32'] != h1['entries_crc32']):
        raise SystemExit('primary and backup entry arrays differ, or the entries CRC is wrong')
    if header_crc(head0[B:2 * B], 92) != h1['header_crc32'] or header_crc(tail0[5 * B:], 92) != h2['header_crc32']:
        raise SystemExit('a header CRC of the stock tables is wrong')
    if first_usable != 6 or last_usable != blocks - 6:
        raise SystemExit(f'unexpected usable range {first_usable}-{last_usable}')
    return h1, entries_blob, blocks, first_usable, last_usable


def read_stock(backup_dir, pins=None):
    """The stock tables of ONE unit from its backup dir, identity proven by PINS = (head sha256, sha256 of the tail bin's
    LAST 5 LBAs) — the unit profile's stock_gpt (unit_profile._gpt_pins; install-pad2.sh's backup stage checks the same
    set against the same pins). Without pins there is nothing to prove the bins are this unit's stock tables: refused.
    Returns (head0, tail0, h1, entries_blob, blocks, first_usable, last_usable); the parsed geometry proves the structure."""
    if not pins or len(pins) != 2:
        raise SystemExit('no stock_gpt pins: pass --profile with this unit\'s stock_gpt (the head bin\'s sha256 and the '
                         'tail bin\'s LAST 5 LBAs, recorded from the unit\'s own backup set) — a stock table is never '
                         'accepted unpinned')
    head0 = (backup_dir / STOCK_HEAD).read_bytes()
    tail0 = (backup_dir / STOCK_TAIL).read_bytes()
    if len(head0) != 6 * B or len(tail0) != 6 * B:
        raise SystemExit('unexpected stock bin sizes (6 blocks each expected)')
    got = (common.hashlib.sha256(head0).hexdigest(), common.hashlib.sha256(tail0[B:]).hexdigest())
    for name, have, want in ((STOCK_HEAD, got[0], pins[0]), (f'{STOCK_TAIL} (its last 5 LBAs)', got[1], pins[1])):
        if have != want:
            raise SystemExit(f'{backup_dir}: {name} is not this unit\'s stock table (sha256 {have[:16]}; the profile\'s '
                             f'stock_gpt pin says {str(want)[:16]}) — the backup set and the profile are not one unit\'s')
    h1, entries_blob, blocks, first_usable, last_usable = parse_tables(head0, tail0)
    return head0, tail0, h1, entries_blob, blocks, first_usable, last_usable


def build_tables(head0, tail0, h1, entries_blob, blocks, first_usable, last_usable, guid_overrides, table_override=None):
    """The new LUN 0 tables of a unit's STOCK tables and its layout TABLE (table_override; a unit profile's). Without one
    the default policy of layout_pad2.default_table(blocks) is built — never the A/B size rule, whose names the installed
    driver refuses (the CLI refuses such a table; this function stays usable for the phase-a rehearsal fixtures)."""
    if layout_pad2.capacity_of(blocks) is None:
        raise SystemExit(f'a {blocks}-block LUN 0 is outside every capacity band (layout_pad2.capacity_of): refused')
    old = entries_of(entries_blob, ENTRY_COUNT)
    check_table(old, first_usable, last_usable)
    by_index = {e['index']: e for e in old}
    if len(old) != 34 or any(e['index'] >= 34 for e in old):
        raise SystemExit(f'{len(old)} stock entries used; this builder edits a stock table with entries 1-34 only')
    super_ = by_index.get(32)
    if not super_ or (super_['name'], super_['last_lba']) != ('super', layout_pad2.SUPER_LAST):
        raise SystemExit(f'entry index 32 is not super ending at {layout_pad2.SUPER_LAST}: {super_}')
    ud = by_index.get(33)
    if not ud or (ud['name'], ud['first_lba'], ud['last_lba'], ud['type']) != (
            'userdata', layout_pad2.USERDATA_FIRST, last_usable, layout_pad2.USERDATA_TYPE):
        raise SystemExit(f'entry index 33 is not userdata {layout_pad2.USERDATA_FIRST}-{last_usable}: {ud}')
    t = table_override if table_override is not None else layout_pad2.default_table(blocks)
    if t['blocks'] != blocks:
        raise SystemExit(f'the layout is for a {t["blocks"]}-block LUN 0, the stock tables are {blocks}')
    disk_guid = uuid.UUID(bytes_le=h1['disk_guid'])
    # The new entries: userdata keeps every byte of its 128 but the EndingLBA; 35.. are appended from the rule.
    blob = bytearray(entries_blob)
    struct.pack_into('<Q', blob, 33 * ENTRY + 40, t['entries'][0]['last'])
    new_parts = []
    for e in t['entries'][1:]:
        guid = guid_overrides.get(e['name']) or layout_pad2.unique_guid(disk_guid, e['name'], e['number'])
        raw = bytearray(ENTRY)
        raw[0:16] = uuid.UUID(e['type_guid']).bytes_le
        raw[16:32] = guid.bytes_le
        struct.pack_into('<QQQ', raw, 32, e['first'], e['last'], 0)
        name = e['name'].encode('utf-16le')
        raw[56:56 + len(name)] = name
        blob[e['index'] * ENTRY:(e['index'] + 1) * ENTRY] = raw
        new_parts.append({'number': e['number'], 'name': e['name'], 'first': e['first'], 'last': e['last'],
                          'blocks': e['blocks'], 'type': e['type_guid'].upper(), 'guid': str(guid).upper()})
    blob = bytes(blob)
    new = entries_of(blob, ENTRY_COUNT)
    check_table(new, first_usable, last_usable)
    if sum(e['name'] == 'userdata' for e in new) != 1:
        raise SystemExit('exactly one userdata is required')
    ecrc = zlib.crc32(blob) & 0xffffffff

    def rebuild(original, header_offset, entries_offset):
        out = bytearray(original)
        out[entries_offset:entries_offset + ENTRY_COUNT * ENTRY] = blob
        struct.pack_into('<I', out, header_offset + 88, ecrc)
        struct.pack_into('<I', out, header_offset + 16, 0)
        struct.pack_into('<I', out, header_offset + 16, header_crc(out[header_offset:header_offset + B], 92))
        return bytes(out)

    head = rebuild(head0, B, 2 * B)
    tail = rebuild(tail0, 5 * B, B)
    # Allowed differences: userdata's EndingLBA, the appended entries 35.., and the two CRCs per copy.
    allowed = {'entry index 33 (partition 34) last_lba', 'header header_crc32', 'header entries_crc32'}
    allowed |= {f'entry index {e["index"]} (partition {e["number"]}) {f}'
                for e in t['entries'][1:] for f in ('type_guid', 'unique_guid', 'first_lba', 'last_lba', 'attributes', 'name')}
    lines = []
    for copy, new_bytes, old_bytes, first_lba, header_offset, entries_offset in (
            ('primary', head, head0, 0, B, 2 * B), ('backup', tail, tail0, blocks - 6, 5 * B, B)):
        for off in range(len(new_bytes)):
            if new_bytes[off] != old_bytes[off]:
                where = field_of(copy, off, entries_offset, header_offset)
                if where.split(' ', 1)[1] not in allowed:
                    raise SystemExit(f'unexpected difference at {copy} file offset {off}: {where}')
                lines.append(f'{copy:7} file +{off:5d}  LUN0 LBA {first_lba + off // B} +{off % B:4d}  '
                             f'{old_bytes[off]:02x} -> {new_bytes[off]:02x}  {where}')
    # Parse the results back, as a reader would.
    for copy, data_bytes, hoff, eoff, my in (('primary', head, B, 2 * B, 1), ('backup', tail, 5 * B, B, blocks - 1)):
        hh = header(data_bytes[hoff:hoff + B])
        if header_crc(data_bytes[hoff:hoff + B], 92) != hh['header_crc32'] or \
                zlib.crc32(data_bytes[eoff:eoff + ENTRY_COUNT * ENTRY]) & 0xffffffff != hh['entries_crc32']:
            raise SystemExit(f'{copy}: CRCs do not verify')
        if hh['my_lba'] != my or entries_of(data_bytes[eoff:eoff + ENTRY_COUNT * ENTRY], ENTRY_COUNT) != new:
            raise SystemExit(f'{copy}: does not parse back to the new table')
    if head[:B] != head0[:B]:
        raise SystemExit('the protective MBR changed')
    if head[4 * B:6 * B] != head0[4 * B:6 * B]:
        raise SystemExit('the primary copy\'s padding blocks changed')
    if tail[:B] != tail0[:B]:
        raise SystemExit('userdata\'s last block changed (the tail bin starts at LastUsable)')
    return head, tail, old, new, new_parts, t, ecrc, lines


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--backup-dir', type=Path, default=os.environ.get('PIANO_PAD2_STOCK_GPT') or None,
                   help='folder with the stock sda-gpt-head.bin / sda-gpt-tail.bin (env PIANO_PAD2_STOCK_GPT)')
    p.add_argument('--out', type=Path, default=common.DEVICE / 'out/persistent')
    p.add_argument('--guid', action='append', default=[], metavar='NAME=GUID',
                   help='override a new partition\'s unique GUID (e.g. --guid esp=...); default uuid5 of the disk GUID')
    p.add_argument('--profile', type=Path,
                   help='a unit layout profile JSON (unit_profile.profile_of): its verified table (size rule or '
                        'pad2-triple-os) replaces the default size rule\'s')
    a = p.parse_args()
    if not a.backup_dir:
        raise SystemExit('--backup-dir (or env PIANO_PAD2_STOCK_GPT) is required: the folder with the stock '
                         'sda-gpt-head.bin / sda-gpt-tail.bin')
    if not a.profile:
        raise SystemExit('--profile is required: the unit profile (layout_pad2.py --blocks LUN0_BLOCKS --json, or '
                         '--triple-os SPEC.json --json) carrying this unit\'s stock_gpt pins — a stock table is never '
                         'accepted unpinned, and no layout is a module default')
    a.backup_dir = Path(a.backup_dir)
    overrides = {}
    for item in a.guid:
        name, _, guid = item.partition('=')
        overrides[name.strip().lower()] = str(uuid.UUID(guid)).upper()
    import unit_profile
    try:
        layout = unit_profile.profile_of(a.profile)
    except ValueError as exc:
        raise SystemExit(str(exc)) from None
    refused = layout_pad2.uninstallable_names(layout.table)
    if refused:
        raise SystemExit(f'{a.profile}: refused for install — its {layout.table.get("policy", "pad2-size-rule")} table names '
                         f'{", ".join(refused)}, partitions the installed driver refuses (RootLayout.h); rebuild the unit '
                         'profile from the default policy or an explicit triple-os / full-disk-macos spec')
    pins = layout.gpt_old_pins
    head0, tail0, h1, entries_blob, blocks, first_usable, last_usable = read_stock(a.backup_dir, pins)
    head, tail, old, new, new_parts, t, ecrc, lines = build_tables(head0, tail0, h1, entries_blob, blocks, first_usable,
                                                                   last_usable, overrides, layout.table)
    out_backup = tail[B:6 * B]           # LBAs B-5..B-1; userdata's last block (tail[:B]) is not part of the output
    if a.out.resolve().is_relative_to(a.backup_dir.resolve()):
        raise SystemExit(f'--out {a.out} is inside the backup dir {a.backup_dir}: the NAS is never written')
    a.out.mkdir(parents=True, exist_ok=True)
    (a.out / 'new-primary.bin').write_bytes(head)
    (a.out / 'new-backup.bin').write_bytes(out_backup)
    h2 = header(tail0[5 * B:])
    changed = [e for e in new if e not in old]
    record = {
        'status': 'OFFLINE_BUILD_NOT_DEVICE_TESTED', 'lun': 0, 'lba_bytes': B, 'capacity': t['capacity'],
        'layout_kind': t.get('kind', 'pad2-size-rule'),
        'disk_blocks': blocks, 'disk_guid': str(uuid.UUID(bytes_le=h1['disk_guid'])).upper(),
        'first_usable_lba': first_usable, 'last_usable_lba': last_usable,
        'stock_gpt_pins': {STOCK_HEAD: pins[0], f'{STOCK_TAIL} (last 5 LBAs)': pins[1]},
        'new-primary.bin': {'sha256': common.hashlib.sha256(head).hexdigest(), 'bytes': len(head), 'lba': 0, 'blocks': 6,
                            'dd': 'dd if=new-primary.bin of=/dev/sda bs=4096 seek=0 conv=fsync'},
        'new-backup.bin': {'sha256': common.hashlib.sha256(out_backup).hexdigest(), 'bytes': len(out_backup),
                           'lba': blocks - 5, 'blocks': 5,
                           'dd': f'dd if=new-backup.bin of=/dev/sda bs=4096 seek={blocks - 5} conv=fsync',
                           'order': 'the backup region is written FIRST, then the primary, each read back'},
        'userdata_end': {'old': last_usable, 'new': t['entries'][0]['last']},
        'header_crc32': {'primary_old': f'{h1["header_crc32"]:08x}', 'primary_new': f'{header(head[B:2 * B])["header_crc32"]:08x}',
                         'backup_old': f'{h2["header_crc32"]:08x}', 'backup_new': f'{header(tail[5 * B:])["header_crc32"]:08x}'},
        'entries_crc32': {'old': f'{h1["entries_crc32"]:08x}', 'new': f'{ecrc:08x}'},
        'data_store_lba': t['data_store_lba'], 'esp_first': t['esp_first'], 'store_bounds': list(t['store_bounds']),
        'seed_gib': t['seed_gib'], 'window_blocks': t['window_blocks'],
        'new_partitions': new_parts,
        'changed_entries': changed,
        'linux_sysfs_after': {f'sda{e["number"]}': {'start': e['first'] * 8, 'size': e['blocks'] * 8}
                              for e in t['entries'] if not e.get('stock')},
        'differing_bytes': len(lines),
    }
    common.write_json(a.out / 'pad2-gpt.json', record)
    report = [f'# LUN 0 GPT ({t["capacity"]}): new tables against the stock {STOCK_HEAD} ({pins[0][:16]}) and '
              f'{STOCK_TAIL}, last 5 LBAs ({pins[1][:16]}) — this unit\'s stock_gpt pins',
              f'# new-primary.bin {record["new-primary.bin"]["sha256"]}  new-backup.bin {record["new-backup.bin"]["sha256"]}',
              f'# data-store-lba {t["data_store_lba"]}, ESP -H {t["esp_first"]}, store bounds {t["store_bounds"][0]}..{t["store_bounds"][1]}',
              f'# {len(lines)} differing bytes; every other byte of both stock copies is identical (checked)', ''] + lines + ['',
              '# entries 34-39 after (userdata above):']
    for e in t['entries']:
        report.append(f'after   {e["number"]:2d} {e["name"]:12} {e["first"]:>10}-{e["last"]:<10} '
                      f'{e["blocks"] * B / 2 ** 30:8.2f} GiB  {e["type_guid"]}')
    report += [f'# write new-backup.bin FIRST (dd bs=4096 seek={blocks - 5}), then new-primary.bin (seek=0); read each back.']
    (a.out / 'pad2-gpt-diff.txt').write_text('\n'.join(report) + '\n')
    print('\n'.join(report[:4]))
    print(f'new-primary.bin {record["new-primary.bin"]["sha256"]}\nnew-backup.bin {record["new-backup.bin"]["sha256"]}')


if __name__ == '__main__':
    main()
