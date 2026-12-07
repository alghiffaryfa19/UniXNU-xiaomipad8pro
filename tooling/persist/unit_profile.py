#!/usr/bin/env python3
"""The unit layout profile (LAYOUT.md R2/R6, M3; MULTICONFIG.md §4.3 rank 1): the LUN 0 layout a unit's installer steps use.

Three kinds:
  pad1 — the fixed, installed layout pinned in common.py: taken when there is neither a profile nor a serial (the pad1 tools'
         default kind), or for an explicit legacy_pad1=True (`--legacy-pad1`). Every number is read from common at resolve()
         time, so tests that patch common's pins see their own values.
  pad2 triple os — a unit profile marked "layout_kind": "pad2-triple-os" (LAYOUT.md "Layout v3" and the 2026-12-07 storage-SKU
         design): the default policy (triple-os per capacity class, or full-disk-macos on the 128 GB class) or the profile's
         explicit sizes ("layout_spec"); its "layout" table is recomputed from that spec and compared before use. The
         serial-bearing file stays out of the repo (private/ or ~/.config/piano/<serial>/); the committed template is
         tooling/persist/pad2-triple-os.template.json.
  pad2 size rule — marked "layout_kind": "pad2-size-rule": the A/B tables already in the field. The stored table is recomputed
         from the rule and compared before use (unit_probe verifies phase-a units with it), but it is NOT installable: its
         partition names are refused by the driver (UnitLayout.installable), and build-gpt-pad2.py refuses it.

A --serial without a usable profile is REFUSED (ValueError naming the profile path): an unknown unit never silently becomes
pad1 (2026-12-07 storage-SKU design D4). Nothing here touches a device."""
import json
import re
from pathlib import Path

import common

MARKER = 'pad2-size-rule'
REFUSED = 'REFUSED'   # detect-unit.py's verdict of a detection that failed a check
D = common.DEVICE
PROFILES_DIR = None   # the out/profiles root (default D/'out/profiles'); a patch point for the tests


def profiles_root():
    return PROFILES_DIR or (D / 'out/profiles')


class UnitLayout:
    """Everything the installer steps read about one unit's LUN 0. All LBAs are 4096-byte blocks."""

    def __init__(self, kind, serial=None, *, lun0_blocks, part_keys, root_parts, esp_number, esp_first, esp_blocks,
                 esp_backup_key, esp_backup_what, gpt_old_pins, guid_overrides=None, nodes=None, starts=None,
                 data_store_lba=None, store_last=None, table=None, refused_names=()):
        self.kind = kind                  # 'pad1' | 'pad2'
        self.serial = serial
        self.lun0_blocks = lun0_blocks
        self.lun0_bytes = lun0_blocks * common.LBA
        self.tail_lba = lun0_blocks - 5   # the backup GPT (5 LBAs)
        self.part_keys = dict(part_keys)  # GPT name -> the key tablet.sh map's report is kept under
        self.root_parts = tuple(root_parts)   # the partitions the root-write step may target
        self.esp_number = esp_number      # the GPT partition number of the ESP (the UEFI device path's HD(n))
        self.esp_first = esp_first
        self.esp_blocks = esp_blocks
        self.esp_backup_key = esp_backup_key
        self.esp_backup_what = esp_backup_what
        self.gpt_old_pins = gpt_old_pins  # (primary sha256, backup sha256) of the tables that were there first, or None
        self.guid_overrides = dict(guid_overrides or {})
        self.nodes = dict(nodes or {})
        self.starts = dict(starts or {})
        self.data_store_lba = data_store_lba
        self.store_last = store_last
        self.table = table                # the raw profile layout (pad2), else None
        self.refused_names = tuple(refused_names)   # partition names the installed driver refuses (a size-rule table)

    @property
    def legacy(self):
        return self.kind == 'pad1'

    @property
    def installable(self):
        """(True, []) for a table the installed driver can boot, else (False, the refused names): no install tool builds or
        writes a size-rule table (RootLayout.h knows none of macos_root_a/b, macos_store, linux_area)."""
        return not self.refused_names, list(self.refused_names)

    def __repr__(self):
        return f'UnitLayout({self.kind}, serial={self.serial!r}, esp=LBA {self.esp_first}+{self.esp_blocks})'


def pad1_layout():
    """The fixed layout of the installed pad1 (common.py's pins, read live)."""
    return UnitLayout('pad1', None,
                      lun0_blocks=common.LUN0_BLOCKS,
                      part_keys={'linux_rootfs': 'rootfs', 'linux_data': 'linux_data',
                                 'macos_root': 'macos_root', 'macos_data': 'macos_data', 'esp': 'esp'},
                      root_parts=('linux_data', 'linux_rootfs'),
                      esp_number=common.ESP_INDEX + 1,
                      esp_first=common.ESP_FIRST, esp_blocks=common.ESP_BLOCKS,
                      esp_backup_key='linux_rootfs-tail-esp',
                      esp_backup_what=f'LUN 0 LBA {common.ESP_FIRST}-{common.ESP_FIRST + common.ESP_BLOCKS - 1}: '
                                      f'the end of linux_rootfs that becomes partition {common.ESP_INDEX + 1}',
                      gpt_old_pins=(common.GPT_PRIMARY_SHA256, common.GPT_BACKUP_SHA256),
                      nodes={'lun0': 'sda', 'rootfs': f'sda{common.ROOTFS_INDEX + 1}', 'esp': f'sda{common.ESP_INDEX + 1}',
                             'boot_a': '<boot_a>', 'boot_b': '<boot_b>',
                             'vendor_boot_a': '<vendor_boot_a>', 'init_boot_a': '<init_boot_a>'},
                      starts={'rootfs': common.ROOTFS_FIRST, 'linux_data': common.DATA_FIRST, 'esp': common.ESP_FIRST})


def _load_layout_module():
    import importlib.util
    spec = importlib.util.spec_from_file_location('layout_pad2', D / 'tooling/persist/layout_pad2.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _hex(value, what):
    if not isinstance(value, str) or not re.fullmatch(r'[0-9a-f]{64}', value.lower()):
        raise ValueError(f'{what}: expected a sha256 hex digest, got {value!r}')
    return value.lower()


def _gpt_pins(path, profile):
    """The optional stock_gpt pins of the tables that were there first: the head bin's sha256, and the tail bin's LAST
    5 LBAs (the backed-up update region; the NAS tail bin's first block is userdata's last and is neither backed up nor
    written)."""
    pins = profile.get('stock_gpt') or {}
    if not pins:
        return None
    return (_hex(pins.get('head_sha256'), 'stock_gpt.head_sha256'),
            _hex(pins.get('tail_sha256'), 'stock_gpt.tail_sha256'))


def _guid_overrides(path, profile):
    overrides = profile.get('guid_overrides')
    if overrides is not None and (not isinstance(overrides, dict) or
                                  any(not re.fullmatch(r'[a-z_0-9]+', k) or not re.fullmatch(
                                      r'[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}', str(v))
                                      for k, v in overrides.items())):
        raise ValueError(f'{path.name}: bad guid_overrides (name -> UUID)')
    return overrides


def _unit_layout(want, path, profile, root_parts, lp):
    """The UnitLayout the unit's steps use, from a verified table and the profile's pins/nodes."""
    parts = {e['name']: e for e in want['entries']}
    part_keys = {name: name for name in parts}
    nodes = {'lun0': 'sda', **{name: f'sda{e["number"]}' for name, e in parts.items()},
             'boot_a': '<boot_a>', 'boot_b': '<boot_b>', 'vendor_boot_a': '<vendor_boot_a>', 'init_boot_a': '<init_boot_a>'}
    return UnitLayout('pad2', profile.get('serial'),
                      lun0_blocks=want['blocks'],
                      part_keys=part_keys,
                      root_parts=root_parts,
                      esp_number=parts['esp']['number'],
                      esp_first=want['esp_first'], esp_blocks=want['esp_blocks'],
                      esp_backup_key='esp-region',
                      esp_backup_what=f'LUN 0 LBA {want["esp_first"]}-{parts["esp"]["last"]}: the esp partition',
                      gpt_old_pins=_gpt_pins(path, profile),
                      guid_overrides=_guid_overrides(path, profile),
                      nodes=nodes,
                      starts={name: e['first'] for name, e in parts.items()},
                      data_store_lba=want['data_store_lba'],
                      store_last=want['store_bounds'][1],
                      table=want,
                      refused_names=lp.uninstallable_names(want))


def profile_of(path, serial=None):
    """The pad2 UnitLayout of a unit layout profile JSON (size rule or triple os). Refuses anything the current rule or
    the profile's own spec does not reproduce today: a stale profile (older numbers), an unknown capacity, or a profile
    without a known marker.

    SERIAL, when a unit is named (resolve's --serial, a registry record's), must be the profile's own nonempty serial: a
    profile is one unit's ESP LBA, ESP size and Data span, and is never taken for another unit.

    A detect-unit.py profile of verdict REFUSED is refused before its layout is looked at: the detector keeps the computed
    table in a refused detection so a partial read is never lost, and no install tool may consume it (a getvar/LUN 0
    disagreement, a locked bootloader, an unknown fingerprint: the unit is not what the table was computed for)."""
    path = Path(path)
    try:
        profile = json.loads(path.read_text())
    except (OSError, ValueError) as exc:
        raise ValueError(f'{path.name}: cannot read the profile ({exc})') from None
    if not isinstance(profile, dict):
        raise ValueError(f'{path.name}: not a JSON object')
    if serial is not None:
        own = profile.get('serial')
        if not isinstance(own, str) or not own:
            raise ValueError(f'{path.name}: the profile names no serial, so it cannot be taken for unit {serial}: complete '
                             'the profile with its serial (a copy of the template with the serial filled in, completed again '
                             'with layout_pad2.py --triple-os SPEC.json --json PROFILE.json)')
        if own != serial:
            raise ValueError(f'{path.name}: the profile is unit {own}\'s, not unit {serial}\'s: its ESP LBA and Data span are '
                             'that other unit\'s and are never taken for this one')
    if profile.get('verdict') == REFUSED:
        failed = [str(check.get('what')) + (f': {check["detail"]}' if check.get('detail') else '')
                  for check in profile.get('checks') or [] if isinstance(check, dict) and check.get('ok') is False]
        raise ValueError(f'{path.name}: a REFUSED detection (verdict {REFUSED}' + (f': {"; ".join(failed)}' if failed else '') +
                         '): its layout is never taken; re-detect the unit (detect-unit.py) and clear what it refused')
    lp = _load_layout_module()
    marker = profile.get('layout_kind')
    if marker == MARKER:
        return _size_rule_profile(path, profile, lp)
    if marker == lp.TRIPLE_OS_MARKER:
        return _triple_os_profile(path, profile, lp)
    raise ValueError(f'{path.name}: no {MARKER!r} or {lp.TRIPLE_OS_MARKER!r} marker: not a unit layout profile; the '
                     'fixed pad1 layout is never taken from a profile file')


def _size_rule_profile(path, profile, lp):
    table = profile.get('layout')
    if not isinstance(table, dict):
        raise ValueError(f'{path.name}: no layout table (detect-unit.py wrote none: the capacity was refused)')
    try:
        want = lp.table(table.get('blocks'))
    except (TypeError, ValueError, KeyError, AssertionError) as exc:
        raise ValueError(f'{path.name}: its layout table is unusable by the size rule ({exc})') from None
    # JSON has no tuples: compare against the rule's table as it survives a JSON round trip
    want_json = json.loads(json.dumps(want))
    if not all(table.get(k) == want_json[k] for k in ('entries', 'esp_first', 'esp_blocks', 'data_store_lba', 'store_bounds',
                                                      'seed_gib', 'window_blocks', 'blocks', 'last_usable')):
        raise ValueError(f'{path.name}: its stored layout differs from the size rule\'s table for {table.get("blocks")} '
                         'blocks: rebuild the profile (detect-unit.py) with the current rule')
    parts = {e['name']: e for e in want['entries']}
    for name in ('esp', 'macos_root_a', 'macos_root_b', 'macos_store', 'userdata'):
        if name not in parts:
            raise ValueError(f'{path.name}: the size-rule table lacks {name}')
    return _unit_layout(want, path, profile, ('macos_root_a', 'macos_root_b'), lp)


def _triple_os_profile(path, profile, lp):
    spec = profile.get('layout_spec')
    if not isinstance(spec, dict):
        raise ValueError(f'{path.name}: no layout_spec (the explicit sizes, order and reserved tail; the committed '
                         'template is tooling/persist/pad2-triple-os.template.json)')
    try:
        want = lp.triple_os(spec)
    except (TypeError, ValueError, KeyError, AssertionError) as exc:
        raise ValueError(f'{path.name}: its layout_spec is unusable ({exc})') from None
    want_json = json.loads(json.dumps(want))
    stored = profile.get('layout')
    if not isinstance(stored, dict) or not all(stored.get(k) == want_json[k] for k in
                                               ('entries', 'esp_first', 'esp_blocks', 'data_store_lba', 'store_bounds',
                                                'seed_gib', 'window_blocks', 'blocks', 'last_usable', 'reserved_tail')):
        raise ValueError(f'{path.name}: its stored layout differs from the triple-os spec\'s table: rebuild the profile '
                         '(layout_pad2.py --triple-os SPEC.json --json PROFILE.json) with the current spec')
    # full-disk-macos has no Linux root to write: root_parts is empty there.
    return _unit_layout(want, path, profile, ('linux_rootfs',) if 'linux_rootfs' in {e['name'] for e in want['entries']}
                        else (), lp)


def resolve(profile=None, serial=None, legacy_pad1=False):
    """(layout, where it came from): --profile PATH wins, else the serial's out/profiles/<serial>.json. A unit that is
    named must be the profile's own: the profile's serial is checked against the requested one whenever one is given
    (the --serial's file, or --profile with --serial: maint-session).

    A --serial whose profile is missing or unreadable is REFUSED (ValueError naming the path): an unknown unit never
    silently becomes pad1 (2026-12-07 storage-SKU design D4). The fixed pad1 layout is taken only for an explicit
    legacy_pad1=True (`--legacy-pad1`: the 512 GB reference unit's own flows) or when there is neither a profile nor a
    serial (the pad1 tools' default kind, as before)."""
    if profile is not None:
        return profile_of(profile, serial), f'--profile {profile}'
    if serial:
        path = profiles_root() / f'{serial}.json'
        if path.is_file():
            try:
                return profile_of(path, serial), str(path)
            except ValueError as exc:
                if legacy_pad1:
                    return pad1_layout(), f'the fixed pad1 layout (--legacy-pad1; {path}: {exc})'
                raise ValueError(f'{path}: not a usable unit profile ({exc}) — the fixed pad1 layout is never taken for '
                                 'an unreadable or another unit\'s profile; --legacy-pad1 is only for the 512 GB '
                                 'reference unit\'s own flows') from None
        if legacy_pad1:
            return pad1_layout(), f'the fixed pad1 layout (--legacy-pad1; no {path})'
        raise ValueError(f'no unit profile at {path} for serial {serial}: detect the unit (detect-unit.py) or pass '
                         '--profile; the fixed pad1 layout is never taken for an unknown unit (--legacy-pad1 is only for '
                         'the 512 GB reference unit\'s own flows)')
    return pad1_layout(), 'the fixed pad1 layout (no --profile, no --serial: the pad1 kind)'
