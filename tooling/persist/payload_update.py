#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Origin: yzddmr6/onepluspad-2pro-macos tools/installer-pack (the payload bundle with a strict VERSION/install.json manifest and
# its compatibility identity checks), adopted for UniXNU-piano as a payload-only ESP updater (ADOPTION-BACKLOG #8, OP2-7).
"""Payload-only ESP updates: pack the changed EFI/UniXNU files with a strict manifest, verify the bundle against the
installed ESP, and apply it onto a copy of the image without rebuilding the 1 GiB ESP (docs/persistent-boot.md).

  payload_update.py pack --payload EFI/UniXNU/Payloads/kernel.macho=FILE ... --output DIR
                         --seed-sha256 HEX --panel boe|csot --layout-kind single-pool|phase-a
                         [--ram-window-mib N] [--min-darwinboot-window-mib N] [--hw-serial HEX]
                         --version V --rollback-base ESP.IMG|DIR [--allow-new]
  payload_update.py verify --bundle DIR (--esp ESP.IMG | --installed-record RECORD.json)
                         [--panel boe|csot] [--hw-serial HEX]
  payload_update.py apply-image --bundle DIR --esp ESP.IMG --output NEW.IMG [--installed-record R]
                         [--panel P] [--hw-serial S] [--dry-run]

manifest.json (format 1, strict: unknown or missing keys are refused) pins every payload file's SHA-256 and size; the
target's compatibility constraints (seed identity, panel vendor, the XNU RAM window and the DarwinBoot window bound the
update was validated with, the store layout kind, optionally the unit's ABL hardware serial); and rollback_expect: the
pre-update SHA-256 every target file must still have (null: the file must not exist), so an update refuses to apply on
a mismatched installed ESP instead of corrupting it. The seed identity is common.seed_info of the ESP's Payloads/
scratch-data.img; the layout kind comes from the boot menu's default entry (native-ufs-pool-only vs the Phase A
partition arguments); the RAM-window check refuses a payload whose darwinboot-memory-size (or its required DarwinBoot
bound) exceeds what the target's own ADT and, when a build record names one, its FD's .ram-window bound can honor.

apply-image verifies first, then writes a fresh copy of the ESP with only the manifest's files replaced: the BPB
geometry, every untouched file (Ubuntu, maint, unixnu.toml, firmware, ...) and both FAT copies are preserved, and the
result is read back and checked (common.fat32_read) before it is reported. Nothing here touches a device.
"""
import argparse
import hashlib
import json
import posixpath
import re
import shutil
import struct
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import common  # noqa: E402

FORMAT = 1
KIND = 'unixnu-payload-update'
MANIFEST_NAME = 'manifest.json'
PAYLOAD_DIR = 'payload'
ESP_ROOT = 'EFI/UniXNU/'
SEED_PATH = 'EFI/UniXNU/Payloads/scratch-data.img'
ADT_PATH = 'EFI/UniXNU/Payloads/kernel.macho.adt'
MIB = 1 << 20
DEFAULT_WINDOW_MIB = 256                       # DarwinBoot's window without an ADT property (common.adt_ram_window)
PANELS = ('boe', 'csot')
LAYOUTS = ('single-pool', 'phase-a')
SHA256 = re.compile(r'[0-9a-f]{64}')
SERIAL = re.compile(r'[0-9a-fA-F]{8}')
MANIFEST_KEYS = {'format', 'kind', 'version', 'created', 'files', 'compatibility', 'rollback_expect'}
FILE_KEYS = {'path', 'sha256', 'bytes'}
COMPAT_KEYS = {'seed_sha256', 'panel', 'ram_window_mib', 'min_darwinboot_window_mib', 'layout_kind', 'hw_serial'}


class Refused(Exception):
    """A loud refusal: the bundle or the target does not satisfy the manifest, so nothing may be written."""


def need(condition, message):
    if not condition:
        raise Refused(message)


def file_sha256(data):
    return hashlib.sha256(data).hexdigest()


def valid_esp_path(path):
    """An ESP-relative payload path under EFI/UniXNU/ that FAT can hold (no drive tricks, no dot segments)."""
    if not isinstance(path, str) or not path.startswith(ESP_ROOT) or '\\' in path or not path.lower().startswith(ESP_ROOT.lower()):
        return False
    parts = path.split('/')
    return (len(parts) >= 2 and all(part and part not in ('.', '..') and '/' not in part for part in parts[1:])
            and path == '/'.join(parts))


def normalize_sha(value, what):
    if not isinstance(value, str) or not SHA256.fullmatch(value):
        raise Refused(f'{what}: expected a 64-hex-digit SHA-256, got {value!r}')
    return value


def validate_manifest(manifest):
    """Strict manifest check: exact key sets, types and ranges. Returns (files, compatibility, rollback_expect)."""
    need(isinstance(manifest, dict), f'{MANIFEST_NAME} must be a JSON object')
    need(set(manifest) == MANIFEST_KEYS, f'{MANIFEST_NAME} keys must be exactly {sorted(MANIFEST_KEYS)}, '
         f'got {sorted(manifest)}')
    need(manifest['format'] == FORMAT and manifest['kind'] == KIND,
         f'{MANIFEST_NAME} must be format {FORMAT} kind {KIND!r}')
    for key in ('version', 'created'):
        need(isinstance(manifest[key], str) and manifest[key], f'{MANIFEST_NAME} {key} must be a non-empty string')
    files = manifest['files']
    need(isinstance(files, list) and files, f'{MANIFEST_NAME} files must be a non-empty list')
    seen, entries = set(), []
    for item in files:
        need(isinstance(item, dict) and set(item) == FILE_KEYS, f'each file entry needs exactly {sorted(FILE_KEYS)}')
        need(valid_esp_path(item['path']), f'file path must be a FAT-safe path under {ESP_ROOT}, got {item.get("path")!r}')
        need(item['path'].casefold() not in seen, f'duplicate file path {item["path"]!r}')
        seen.add(item['path'].casefold())
        normalize_sha(item['sha256'], f'{item["path"]} sha256')
        need(isinstance(item['bytes'], int) and 0 <= item['bytes'] <= common.LUN0_BLOCKS * common.LBA,
             f'{item["path"]} bytes must be a sane size')
        entries.append({'path': item['path'], 'sha256': item['sha256'], 'bytes': item['bytes']})
    compat = manifest['compatibility']
    need(isinstance(compat, dict) and set(compat) <= COMPAT_KEYS and
         {'seed_sha256', 'panel', 'ram_window_mib', 'min_darwinboot_window_mib', 'layout_kind'} <= set(compat),
         f'{MANIFEST_NAME} compatibility needs {sorted(COMPAT_KEYS - {"hw_serial"})} (hw_serial optional), '
         f'got {sorted(compat)}')
    normalize_sha(compat['seed_sha256'], 'compatibility seed_sha256')
    need(compat['panel'] in PANELS, f'compatibility panel must be one of {PANELS}')
    need(compat['layout_kind'] in LAYOUTS, f'compatibility layout_kind must be one of {LAYOUTS}')
    for key in ('ram_window_mib', 'min_darwinboot_window_mib'):
        value = compat[key]
        need(isinstance(value, int) and 0 < value <= common.OLD_DARWINBOOT_WINDOW_MAX // MIB,
             f'compatibility {key} must be 1..{common.OLD_DARWINBOOT_WINDOW_MAX // MIB} MiB')
    need(compat['min_darwinboot_window_mib'] >= compat['ram_window_mib'],
         'compatibility min_darwinboot_window_mib must cover the payload\'s own ram_window_mib')
    if compat.get('hw_serial') is not None:
        need(isinstance(compat['hw_serial'], str) and SERIAL.fullmatch(compat['hw_serial']),
             'compatibility hw_serial must be 8 hex digits')
        compat['hw_serial'] = compat['hw_serial'].lower()
    rollback = manifest['rollback_expect']
    need(isinstance(rollback, dict), f'{MANIFEST_NAME} rollback_expect must be an object')
    expected = {}
    for path, value in rollback.items():
        need(valid_esp_path(path), f'rollback_expect path must be under {ESP_ROOT}, got {path!r}')
        key = path.casefold()
        need(key not in expected, f'rollback_expect names {path!r} twice (case-insensitively: the set must hold '
             f'exactly one entry per payload path)')
        if value is not None:
            normalize_sha(value, f'rollback_expect {path}')
        expected[key] = value
    payload_keys = {entry['path'].casefold() for entry in entries}
    missing = sorted(payload_keys - expected.keys())
    unrelated = sorted(expected.keys() - payload_keys)
    need(not missing and not unrelated, f'{MANIFEST_NAME} rollback_expect must hold exactly one case-normalized '
         f'entry for every payload path and nothing else'
         + (f'; missing: {missing}' if missing else '') + (f'; unrelated: {unrelated}' if unrelated else ''))
    return entries, compat, expected


# ---------------------------------------------------------------------------------------------------------------------------
# pack: bundle the changed payload files and write the manifest.

def pack_bundle(payload_files, *, out, version, compat, rollback_base=None, allow_new=False):
    """payload_files: {esp_path: Path}. Writes OUT/payload/<esp_path> and OUT/manifest.json. rollback_base: an ESP
    image or a directory tree (ESP-relative paths under EFI/) whose SHA-256s become rollback_expect; a file the base
    does not have needs allow_new (its expectation becomes null: apply refuses when the target has it)."""
    need(payload_files, 'pack needs at least one --payload file')
    compat = dict(compat)
    if compat.get('ram_window_mib') is None:
        windows = [common.adt_ram_window(data) for path, data in sorted(payload_files.items())
                   if path.lower().endswith('.adt')]
        if windows:
            need(windows[0] is not None and windows[0] % MIB == 0,
                 'the bundled ADT\'s darwinboot-memory-size is missing or not a whole MiB: pass --ram-window-mib')
            compat['ram_window_mib'] = windows[0] // MIB
    if compat.get('min_darwinboot_window_mib') is None and compat.get('ram_window_mib') is not None:
        compat['min_darwinboot_window_mib'] = compat['ram_window_mib']
    entries, files = [], {}
    for path in sorted(payload_files, key=lambda p: p.casefold()):
        source = payload_files[path]
        need(valid_esp_path(path), f'{source}: payload path must be a FAT-safe path under {ESP_ROOT}, got {path!r}')
        need(source.is_file(), f'{source}: payload file is missing')
        data = source.read_bytes()
        files[path] = data
        entries.append({'path': path, 'sha256': file_sha256(data), 'bytes': len(data)})
    manifest = {'format': FORMAT, 'kind': KIND, 'version': version,
                'created': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
                'files': entries, 'compatibility': compat, 'rollback_expect': _rollback_expect(entries, rollback_base,
                                                                                             allow_new)}
    out.mkdir(parents=True, exist_ok=True)
    need(not (out / MANIFEST_NAME).exists(), f'{out / MANIFEST_NAME}: refusing to overwrite an existing bundle')
    payload_root = out / PAYLOAD_DIR
    need(not payload_root.exists(), f'{payload_root}: refusing to overwrite an existing payload directory')
    for path, data in files.items():
        target = payload_root / Path(path)
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    common.write_json(out / MANIFEST_NAME, manifest)
    validate_manifest(manifest)     # what pack writes, verify must accept
    return out


def _rollback_expect(entries, base, allow_new):
    """The pre-update SHA-256 of every payload file in the rollback base (an ESP image via common.fat32_read, or a
    directory tree); null for a file the base does not have (allowed only with allow_new)."""
    if base is None:
        raise Refused('pack needs --rollback-base (the ESP image or file tree the update is built against): '
                      'without it an update cannot refuse a mismatched installed ESP')
    base_files = _tree_files(base)
    expect = {}
    for entry in entries:
        path = entry['path']
        match = next((name for name in base_files if name.casefold() == path.casefold()), None)
        if match is None:
            need(allow_new, f'{path}: the rollback base does not have it; pass --allow-new only for genuinely new '
                            f'payload files')
            expect[path] = None
        else:
            expect[path] = file_sha256(base_files[match])
    return expect


def _tree_files(base):
    """base as {esp_relative_path: bytes}: a FAT32 image through common.fat32_read, else a directory whose EFI/ tree
    is walked. Any other shape is refused."""
    base = Path(base)
    if base.is_file():
        fat = common.fat32_read(base)
        need(not fat['problems'], f'{base}: not a clean FAT32 image ({ "; ".join(fat["problems"]) })')
        return fat['files']
    if base.is_dir():
        root = base / 'EFI'
        need(root.is_dir(), f'{base}: no EFI/ tree to roll back to')
        return {posixpath.join(item.parent.relative_to(base).as_posix(), item.name): item.read_bytes()
                for item in sorted(root.rglob('*')) if item.is_file()}
    raise Refused(f'{base}: rollback base must be an ESP image or a directory with an EFI/ tree')


# ---------------------------------------------------------------------------------------------------------------------------
# verify: bundle integrity, then the manifest against the target ESP image and/or its build record.

def load_bundle(bundle):
    """(files, manifest) of a bundle directory: payload/<path> must be exactly the manifest's files (no missing, no
    extra, SHA-256 and size intact)."""
    bundle = Path(bundle)
    manifest_path = bundle / MANIFEST_NAME
    need(manifest_path.is_file(), f'{manifest_path}: no bundle manifest')
    try:
        manifest = json.loads(manifest_path.read_text())
    except ValueError as error:
        raise Refused(f'{manifest_path}: invalid JSON ({error})') from None
    entries, compat, expected = validate_manifest(manifest)
    payload_root = bundle / PAYLOAD_DIR
    need(payload_root.is_dir(), f'{payload_root}: bundle payload directory is missing')
    present = {item.relative_to(payload_root).as_posix(): item for item in sorted(payload_root.rglob('*'))
               if item.is_file()}
    listed = {entry['path']: entry for entry in entries}
    for path in sorted(present, key=str.casefold):
        need(path in listed or any(entry['path'].casefold() == path.casefold() for entry in entries),
             f'payload/{path}: not in {MANIFEST_NAME} (a bundle holds only manifest-listed files)')
    files = {}
    for entry in entries:
        source = payload_root / Path(*[part for part in entry['path'].split('/')])
        match = present.get(entry['path']) or next((present[name] for name in present
                                                    if name.casefold() == entry['path'].casefold()), None)
        source = match if match is not None else source
        need(source.is_file(), f'payload/{entry["path"]}: missing from the bundle')
        data = source.read_bytes()
        need(len(data) == entry['bytes'], f'payload/{entry["path"]}: {len(data)} bytes, manifest says {entry["bytes"]}')
        need(file_sha256(data) == entry['sha256'], f'payload/{entry["path"]}: SHA-256 does not match the manifest '
             f'(tampered or stale bundle)')
        files[entry['path']] = data
    if ADT_PATH in files:
        window = common.adt_ram_window(files[ADT_PATH]) or DEFAULT_WINDOW_MIB * MIB
        need(window == compat['ram_window_mib'] * MIB,
             f'manifest ram_window_mib {compat["ram_window_mib"]} disagrees with the bundle ADT\'s '
             f'darwinboot-memory-size ({window // MIB} MiB)')
    return files, manifest


def target_layout(files, record):
    """The target's layout kind from its boot menu: the default entry's native-ufs-pool-only or Phase A partition
    arguments. Works from ESP files or from a build record's cmdlines."""
    args = None
    if files and 'EFI/UniXNU/unixnu.toml' in files:
        menu = common.toml_loads(files['EFI/UniXNU/unixnu.toml'].decode())
        entries = {entry['id']: entry for entry in menu['entry']}
        args = (entries[menu['boot']['default']].get('args') or '').split()
    elif record and record.get('default') and isinstance(record.get('cmdlines'), dict):
        args = (record['cmdlines'].get(record['default']) or '').split()
    need(args is not None, 'cannot read the target boot menu (no EFI/UniXNU/unixnu.toml and no record cmdlines)')
    need(args, 'the target\'s default boot entry has no arguments: cannot tell its store layout')
    if common.pool_only_args(args):
        return 'single-pool'
    if common.phase_a_partition_args(args):
        return 'phase-a'
    raise Refused('cannot tell the target\'s store layout from its default boot entry '
                  '(no native-ufs-pool-only and no Phase A partition arguments)')


def target_proven_window(files, record):
    """The RAM window the target's installed system is proven to run with: the largest darwinboot-memory-size of its
    ESP's kernel.macho.adt files (256 MiB without the property), raised to the FD's .ram-window bound when the build
    record names one (common.boot_fd_bound)."""
    proven = 0
    if files:
        windows = []
        for path, data in files.items():
            if path.lower().endswith('.adt'):
                windows.append(common.adt_ram_window(data) or DEFAULT_WINDOW_MIB * MIB)
        proven = max(windows, default=0)
    if record:
        proven = max(proven, common.boot_fd_bound(record))
    return proven


def verify_bundle(bundle, *, esp=None, record=None, panel=None, hw_serial=None):
    """Verify the bundle against the target and return the change report
    ({'changed': [{path, old_bytes, new_bytes, added}], 'delta', 'target'}). esp: a FAT32 ESP image; record: an ESP
    build record (RECORD.json, --installed-record): when it names its image beside it, that image is checked too.
    Every failure is collected; the Refused message lists them all."""
    need(esp is not None or record is not None, 'verify needs --esp IMAGE or --installed-record RECORD')
    files, manifest = load_bundle(bundle)
    entries, compat, expected = validate_manifest(manifest)
    (target_files, geometry), record = _target(esp, record)
    refusals = []
    # seed identity: the ESP's own packed Data seed, cross-checked against the record when given.
    seed = None
    if target_files is not None and SEED_PATH in target_files:
        try:
            seed = common.seed_info(target_files[SEED_PATH])['identity_sha256']
        except SystemExit as error:
            refusals.append(f'target seed payload: {error}')
    elif target_files is None and isinstance((record or {}).get('seed'), dict):
        seed = record['seed'].get('identity_sha256')
    else:
        refusals.append(f'target has no {SEED_PATH}: cannot read its Data seed identity')
    if seed is not None and seed != compat['seed_sha256']:
        refusals.append(f'seed mismatch: target Data seed {seed[:16]}... is not the manifest\'s '
                        f'{compat["seed_sha256"][:16]}...')
    if seed is not None and record and isinstance(record.get('seed'), dict) and \
            record['seed'].get('identity_sha256') not in (None, seed):
        refusals.append('target ESP does not hold the seed its build record names (wrong image beside the record?)')
    # panel and unit serial: hardware facts, never in the image; --panel/--hw-serial or the build record establish them.
    target_panel = panel or (record or {}).get('panel')
    if target_panel != compat['panel']:
        if not target_panel:
            refusals.append('cannot establish the target panel: pass --panel or --installed-record (a record with '
                            '"panel")')
        else:
            refusals.append(f'panel mismatch: target panel {target_panel!r} is not the manifest\'s '
                            f'{compat["panel"]!r}')
    if compat.get('hw_serial'):
        target_serial = (hw_serial or (record or {}).get('hw_serial') or '').lower()
        if not target_serial:
            refusals.append(f'manifest pins hw_serial {compat["hw_serial"]}: pass --hw-serial or --installed-record '
                            f'(a record with "hw_serial") to establish it')
        elif target_serial != compat['hw_serial']:
            refusals.append(f'hardware serial mismatch: this bundle is for unit {compat["hw_serial"]}, '
                            f'the target is {target_serial}')
    # layout and the DarwinBoot RAM window.
    try:
        kind = target_layout(target_files, record)
        if kind != compat['layout_kind']:
            refusals.append(f'layout mismatch: target is {kind}, the bundle needs {compat["layout_kind"]}')
    except Refused as error:
        refusals.append(str(error))
    proven = target_proven_window(target_files, record)
    for key in ('ram_window_mib', 'min_darwinboot_window_mib'):
        wanted = compat[key] * MIB
        if wanted > proven:
            refusals.append(f'DarwinBoot window overflow: {key} {compat[key]} MiB exceeds what the target\'s '
                            f'DarwinBoot can honor ({proven // MIB} MiB proven by its own ADT'
                            + (f' and FD bound' if record else '') + ')')
    # rollback_expect: the installed ESP must still look exactly like what this update was built against.
    changed, delta = [], 0
    for path, want in sorted(expected.items(), key=lambda item: item[0].casefold()):
        have = _target_sha(path, target_files, record)
        if have is _PRIVATE:
            refusals.append(f'rollback_expect {path}: the record marks it private: cannot check')
        elif want is None:
            if have is not None:
                refusals.append(f'rollback_expect {path}: already present on the target: the manifest expects a '
                                f'fresh ESP without it')
        elif have is None:
            refusals.append(f'rollback_expect {path}: missing on the target: this update was built against an ESP '
                            f'that has it')
        elif have != want:
            refusals.append(f'rollback_expect {path}: target SHA-256 {have[:16]}... is not the expected '
                            f'{want[:16]}... (the installed ESP differs from the update\'s base)')
    if refusals:
        raise Refused(f'{len(refusals)} refusal(s):\n  - ' + '\n  - '.join(refusals))
    for entry in entries:
        path, data = entry['path'], files[entry['path']]
        old = _target_sha(path, target_files, record)
        if old == entry['sha256']:
            continue
        size = _target_size(path, target_files)
        changed.append({'path': path, 'old_bytes': size, 'new_bytes': entry['bytes'], 'added': old is None})
        if size is not None:
            delta += entry['bytes'] - size
    return {'changed': changed, 'delta': delta, 'target': str(esp or record), 'files': target_files or {},
            'geometry': geometry}


_PRIVATE = object()


def _target(esp, record):
    """((files, geometry) or (None, None), record or None): the ESP image's files through common.fat32_read, plus the
    parsed build record; --installed-record also checks the image it names (beside it)."""
    if isinstance(record, (str, Path)):
        path = Path(record)
        need(path.is_file(), f'{path}: no such build record')
        try:
            record = json.loads(path.read_text())
        except ValueError as error:
            raise Refused(f'{path}: invalid JSON ({error})') from None
        record['_record_dir'] = str(path.parent)
    elif record is not None:
        record = dict(record)
    fat = None
    if esp is not None:
        fat = common.fat32_read(esp)
        need(not fat['problems'], f'{esp}: not a mountable FAT32 ESP ({"; ".join(fat["problems"])})')
    elif record is not None and isinstance(record.get('image'), str) and record.get('_record_dir'):
        side = Path(record['_record_dir']) / record['image']
        if side.is_file():
            fat = common.fat32_read(side)
            need(not fat['problems'], f'{side}: not a mountable FAT32 ESP ({"; ".join(fat["problems"])})')
    files = geometry = None
    if fat is not None:
        files, geometry = fat['files'], {k: v for k, v in fat.items() if k not in ('files', 'problems')}
    return (files, geometry), record



def _target_sha(path, files, record):
    """The target file's SHA-256 from the image's files, else from the record's files map ('private' cannot be
    checked); None when the target lacks it."""
    if files is not None:
        match = next((name for name in files if name.casefold() == path.casefold()), None)
        return file_sha256(files[match]) if match is not None else None
    named = ((record or {}).get('files') or {})
    value = next((v for k, v in named.items() if k.casefold() == path.casefold()), None)
    if value == 'private':
        return _PRIVATE
    return value if isinstance(value, str) else None


def _target_size(path, files):
    if files is None:
        return None
    match = next((name for name in files if name.casefold() == path.casefold()), None)
    return len(files[match]) if match is not None else None


# ---------------------------------------------------------------------------------------------------------------------------
# The in-place FAT32 editor apply-image uses: same BPB the reader validates (common.fat32_read), every file through
# its cluster chain, all FAT copies updated together, directory entries edited in place (LFN aware). The FSInfo free
# count is left alone: EDK2 and mtools recompute it, common.fat32_read does not check it.

EOC = 0x0fffffff
ATTR_DIRECTORY = 0x10
ATTR_LFN = 0x0f


def dir_key(parent):
    """The scan() dictionary key of a directory: '' for the root, else the path with a trailing slash."""
    return parent + '/' if parent else ''


class Fat32Image:
    def __init__(self, path):
        self.path = Path(path)
        self.data = bytearray(self.path.read_bytes())
        bs = self.data[:512]
        if bs[510:512] != b'\x55\xaa':
            raise Refused(f'{self.path}: not a FAT32 image (boot signature)')
        (sector, spc, reserved, nfats, _root_entries, _small, media, fat16_len, _spt, _heads, hidden, big, fat_len,
         ext_flags, fs_version, root_cluster, _fsinfo, _backup) = struct.unpack_from('<HBHBHHBHHHIIIHHIHH', bs, 11)
        if sector not in (512, 1024, 2048, 4096) or not spc or spc & (spc - 1) or not reserved or not nfats \
                or not fat_len or fat16_len or fs_version or ext_flags & 0x80 or media < 0xf8 or root_cluster < 2:
            raise Refused(f'{self.path}: unsupported or non-FAT32 BPB')
        self.sector, self.spc, self.reserved, self.nfats, self.fat_len = sector, spc, reserved, nfats, fat_len
        self.csize = sector * spc
        self.hidden = hidden
        self.root_cluster = root_cluster
        self.clusters = (big - reserved - nfats * fat_len) // spc
        self.fat_off = [(reserved + i * fat_len) * sector for i in range(nfats)]
        if len(self.data) < big * sector or not 2 <= root_cluster < self.clusters + 2:
            raise Refused(f'{self.path}: FAT32 layout exceeds the image')

    def fat(self, cluster):
        return struct.unpack_from('<I', self.data, self.fat_off[0] + cluster * 4)[0] & 0x0fffffff

    def set_fat(self, cluster, value):
        for offset in self.fat_off:
            old = struct.unpack_from('<I', self.data, offset + cluster * 4)[0]
            struct.pack_into('<I', self.data, offset + cluster * 4, old & 0xf0000000 | value)

    def cluster_bytes(self, cluster):
        first_data = (self.reserved + self.nfats * self.fat_len) * self.sector
        return (first_data + (cluster - 2) * self.csize,
                first_data + (cluster - 1) * self.csize)

    def chain(self, first):
        out, seen = [], set()
        while 2 <= first < self.clusters + 2 and first not in seen:
            seen.add(first)
            out.append(first)
            first = self.fat(first)
            if first >= 0x0ffffff8:
                return out
        raise Refused(f'{self.path}: bad cluster chain (the image is not a clean FAT32 volume)')

    # -- directory scan -------------------------------------------------------------------------------------------

    def scan(self):
        """{casefold_path: entry} for every file and directory, plus each directory's free slots. An entry:
        {'path', 'name', 'attr', 'first', 'size', 'off' (absolute short-entry offset), 'chain'}."""
        allocated, dirs, self._free = set(), {}, {}
        self._walk_dir(self.root_cluster, '', allocated, dirs)
        self._allocated, self._dirs = allocated, dirs
        return dirs

    def _walk_dir(self, cluster, prefix, allocated, dirs, visited=None):
        visited = set() if visited is None else visited
        need(cluster not in visited, f'{self.path}: repeated directory at cluster {cluster}')
        visited.add(cluster)
        chain = self.chain(cluster)
        allocated.update(chain)
        slots_per_cluster = self.csize // 32
        raw = b''.join(self.data[a:b] for a, b in (self.cluster_bytes(c) for c in chain))
        entries, free, lfn, ended = {}, [], [], False
        dirs[prefix] = {'chain': chain, 'entries': entries}
        for slot in range(len(raw) // 32):
            ci, si = divmod(slot, slots_per_cluster)
            abs_off = self.cluster_bytes(chain[ci])[0] + si * 32
            e = raw[slot * 32:slot * 32 + 32]
            if e[0] == 0:
                ended = True
            if ended or e[0] == 0xe5:
                free.append(abs_off)
                continue
            if e[11] == ATTR_LFN:
                lfn.append(e)
                continue
            base, ext = e[0:8].decode().rstrip(), e[8:11].decode().rstrip()
            short = (base.lower() if e[12] & 0x08 else base) + \
                ('.' + (ext.lower() if e[12] & 0x10 else ext) if ext else '')
            name = short
            if lfn:
                name = b''.join(entry[1:11] + entry[14:26] + entry[28:32] for entry in reversed(lfn)) \
                    .decode('utf-16le').split('\0')[0]
                lfn = []
            attr = e[11]
            first = struct.unpack_from('<H', e, 20)[0] << 16 | struct.unpack_from('<H', e, 26)[0]
            size = struct.unpack_from('<I', e, 28)[0]
            if attr & 0x08 or name in ('.', '..'):
                continue
            path = prefix + name
            entry = {'path': path, 'name': name, 'attr': attr, 'first': first, 'size': size, 'off': abs_off,
                     'short': short, 'raw_short': bytes(e[0:11]), 'chain': None}
            entries[path[len(prefix):].casefold()] = entry
            if attr & ATTR_DIRECTORY:
                entry['chain'] = self.chain(first)
                allocated.update(entry['chain'])
                self._walk_dir(first, prefix + name + '/', allocated, dirs, visited)
            else:
                entry['chain'] = self.chain(first) if size else []
        self._free[prefix] = free

    # -- mutation (all bookkeeping comes from scan(); every mutator calls it again afterwards) ---------------------

    def _alloc(self, count):
        out = []
        cluster = 2
        while cluster < self.clusters + 2 and len(out) < count:
            if self.fat(cluster) == 0 and cluster not in self._allocated:
                out.append(cluster)
            cluster += 1
        if len(out) < count:
            raise Refused(f'{self.path}: the ESP has no free cluster left for {count} more '
                          f'({count * self.csize // MIB} MiB at {self.csize // 1024} KiB per cluster)')
        for i, cluster in enumerate(out):
            self.set_fat(cluster, EOC if i + 1 == len(out) else out[i + 1])
        self._allocated.update(out)
        return out

    def _free_chain(self, chain):
        for cluster in chain:
            self.set_fat(cluster, 0)
        self._allocated.difference_update(chain)

    def _write_chain(self, chain, content):
        for i, cluster in enumerate(chain):
            start, end = self.cluster_bytes(cluster)
            piece = content[i * self.csize:(i + 1) * self.csize]
            self.data[start:start + len(piece)] = piece
            if len(piece) < self.csize:                    # clean the tail the directory size field hides
                self.data[start + len(piece):end] = bytes(end - start - len(piece))

    def _lfn_checksum(self, short):
        checksum = 0
        for byte in short:
            checksum = (((checksum & 1) << 7) + (checksum >> 1) + byte) & 0xff
        return checksum

    def _lfn_entry(self, seq, chars, checksum):
        """One 32-byte long-name entry: seq, 13 UTF-16 characters (NUL-terminated, 0xffff-padded), ATTR_LFN,
        checksum; the first-cluster fields stay zero."""
        out = bytearray(32)
        out[0], out[11], out[12], out[13] = seq, ATTR_LFN, 0, checksum
        slots = list(range(1, 11, 2)) + list(range(14, 26, 2)) + list(range(28, 32, 2))
        for pos, char in zip(slots, chars):
            struct.pack_into('<H', out, pos, char if 0 <= char < 0x10000 else 0xffff)
        return bytes(out)

    def _lfn_entries(self, name, short):
        """The LFN entries for NAME in file order (chunk N with the 0x40 flag first, chunk 1 last), or [] when NAME
        already is the entry's plain uppercase 8.3 name."""
        if name == short.decode():
            return []
        checksum = self._lfn_checksum(short)
        chars = [ord(c) for c in name] + [0]
        chars += [0xffff] * (-len(chars) % 13)
        chunks = [chars[i * 13:(i + 1) * 13] for i in range(len(chars) // 13)]
        return [self._lfn_entry(chunk_number | (0x40 if chunk_number == len(chunks) else 0), chunks[chunk_number - 1],
                                checksum) for chunk_number in range(len(chunks), 0, -1)]

    def _short_name(self, name, taken):
        """An 11-byte 8.3 short name: the natural uppercase one when it fits and is free, else FAT's numeric tail
        (the stem cut to 6 and ~1, ~2, ... appended) and only then UXNU + 4 hex of the name. TAKEN holds the raw
        11-byte short names already in the directory: both sides compare as bytes (the weekly-review P1 #7
        regression: decoded strings on one side never matched, so every collision aliased)."""
        stem, dot, ext = name.rpartition('.')
        if not dot:
            stem, ext = name, ''
        upper = stem.upper().encode('ascii', 'replace'), ext.upper().encode('ascii', 'replace')
        natural = upper[0][:8].ljust(8) + upper[1][:3].ljust(3)
        forbidden = b'".\\/:|+*,;=[]'
        plain = (stem and natural.isascii() and
                 all(32 < byte < 127 and bytes([byte]) not in forbidden for byte in natural.rstrip(b' ')))
        if plain and natural not in taken:
            return natural
        if plain:
            for n in range(1, 10):                       # FAT's own collision convention: FIRMWA~1.BIN, FIRMWA~2.BIN, ...
                candidate = (upper[0][:6] + f'~{n}'.encode()).ljust(8) + upper[1][:3].ljust(3)
                if candidate not in taken:
                    return candidate
        digest = hashlib.sha256(name.encode()).hexdigest()[:4].upper().encode()
        short = b'UXNU' + digest + upper[1][:3].ljust(3)
        for salt in range(len(taken) + 1, len(taken) + 101):   # a progressing salt: never the same digest twice
            if short not in taken:
                return short
            digest = hashlib.sha256((name + str(salt)).encode()).hexdigest()[:4].upper().encode()
            short = b'UXNU' + digest + short[8:]
        raise Refused(f'{name}: no free 8.3 short name in {sorted(taken)!r}')

    def _insert_entry(self, dir_path, name, attr, first, size, *, _retry=True):
        """Add a directory entry (with an LFN chain when NAME is not a plain 8.3 name) into DIR_PATH's consecutive
        free slots, growing the directory and rescanning when they do not add up."""
        taken = {entry['raw_short'] for entry in self._dirs[dir_path]['entries'].values()}
        short = self._short_name(name, taken)
        lfn = self._lfn_entries(name, short)
        need_slots = len(lfn) + 1
        free = self._free[dir_path]
        run = next((free[i:i + need_slots] for i in range(len(free) - need_slots + 1)
                    if all(free[i + k + 1] - free[i + k] == 32 for k in range(need_slots - 1))), None)
        if run is None:
            if not _retry:
                raise Refused(f'{self.path}: {dir_path} has no room for an entry even after growing it')
            self._grow_dir(dir_path)
            self.scan()
            return self._insert_entry(dir_path, name, attr, first, size, _retry=False)
        for index, entry in enumerate(lfn):            # file order: the LFN entries precede the short entry
            self.data[run[index]:run[index] + 32] = entry
        entry = bytearray(32)
        entry[0:11] = short
        entry[11] = attr
        struct.pack_into('<H', entry, 20, first >> 16)
        struct.pack_into('<H', entry, 26, first & 0xffff)
        struct.pack_into('<I', entry, 28, size)
        self.data[run[-1]:run[-1] + 32] = entry
        return run[-1]

    def _grow_dir(self, dir_path):
        """Link one fresh, zeroed cluster at the end of the directory's chain."""
        chain = self._dirs[dir_path]['chain']
        extra = self._alloc(1)
        start, end = self.cluster_bytes(extra[0])
        self.data[start:end] = bytes(end - start)
        self.set_fat(chain[-1], extra[0])
        chain.append(extra[0])

    # -- the operations apply-image uses ---------------------------------------------------------------------------

    def replace_file(self, path, content):
        """Write CONTENT as PATH (ESP-relative), replacing or creating the entry; missing parents are made."""
        path = posixpath.normpath(path)
        parent, _, name = path.rpartition('/')
        self.make_dir(parent)
        self.scan()
        directory = self._dirs[dir_key(parent)]
        entry = directory['entries'].get(name.casefold())
        if entry is not None:
            need(not entry['attr'] & ATTR_DIRECTORY, f'{path}: the target holds a directory with that name')
            old = entry['chain']
            fresh = self._alloc(-(-len(content) // self.csize)) if content else []
            self._write_chain(fresh, content)
            off = entry['off']
            first = fresh[0] if fresh else 0
            struct.pack_into('<H', self.data, off + 20, first >> 16)
            struct.pack_into('<H', self.data, off + 26, first & 0xffff)
            struct.pack_into('<I', self.data, off + 28, len(content))
            self._free_chain(old)
        else:
            fresh = self._alloc(-(-len(content) // self.csize)) if content else []
            self._write_chain(fresh, content)
            self._insert_entry(dir_key(parent), name, 0, fresh[0] if fresh else 0, len(content))
        self.scan()

    def make_dir(self, path):
        """mkdir -p for an ESP directory path (POSIX, ESP-relative)."""
        parts = [part for part in path.split('/') if part]
        need(all(part not in ('.', '..') for part in parts), f'{path}: not a FAT-safe path')
        for depth in range(len(parts)):
            here = '/'.join(parts[:depth + 1])
            self.scan()
            directory = self._dirs.get(dir_key('/'.join(parts[:depth])))
            if directory is None:
                raise Refused(f'{here}: a parent of {path} is a file on the target ESP (or the image is corrupt)')
            if parts[depth].casefold() in directory['entries']:
                entry = directory['entries'][parts[depth].casefold()]
                need(entry['attr'] & ATTR_DIRECTORY, f'{here}: the target holds a file with that name')
                continue
            cluster = self._alloc(1)[0]
            start, end = self.cluster_bytes(cluster)
            self.data[start:end] = bytes(end - start)   # a fresh directory starts empty: the cluster may sit over
            # freed flash whose stale entries beyond . and .. would come back as live children (P2 #18)
            dot = bytearray(32)
            dot[0:11], dot[11] = b'.          ', ATTR_DIRECTORY
            struct.pack_into('<H', dot, 26, cluster & 0xffff)
            struct.pack_into('<H', dot, 20, cluster >> 16)
            dotdot = bytearray(32)
            dotdot[0:11], dotdot[11] = b'..         ', ATTR_DIRECTORY
            parent_first = self.root_cluster if depth == 0 else directory['chain'][0]
            struct.pack_into('<H', dotdot, 26, parent_first & 0xffff)
            struct.pack_into('<H', dotdot, 20, parent_first >> 16)
            self.data[start:start + 64] = bytes(dot) + bytes(dotdot)
            self._insert_entry(dir_key('/'.join(parts[:depth])), parts[depth], ATTR_DIRECTORY, cluster, 0)
        self.scan()

    def flush(self):
        self.path.write_bytes(self.data)


# ---------------------------------------------------------------------------------------------------------------------------
# apply-image: verify, then write a fresh ESP copy with only the manifest's files replaced.

def apply_image(bundle, esp, output, *, record=None, panel=None, hw_serial=None, dry_run=False):
    """Verify the bundle against ESP, then (unless dry_run) write OUTPUT: a copy of ESP in which exactly the manifest's
    files are replaced in place (BPB geometry, both FAT copies and every untouched file preserved). The copy is read
    back through common.fat32_read and compared file by file before it is reported."""
    report = verify_bundle(bundle, esp=esp, record=record, panel=panel, hw_serial=hw_serial)
    files, manifest = load_bundle(bundle)
    if dry_run:
        return report
    output = Path(output)
    source = Path(esp)
    need(not output.exists(), f'{output}: refusing to overwrite an existing image (apply-image writes a new copy)')
    need(output.resolve() != source.resolve(), f'{output}: apply-image never modifies the input ESP in place')
    shutil.copyfile(source, output)
    image = Fat32Image(output)
    for change in report['changed']:
        image.replace_file(change['path'], files[change['path']])
    image.flush()
    after = common.fat32_read(output)
    if after['problems']:
        output.unlink(missing_ok=True)
        raise Refused(f'{output}: the written image does not pass common.fat32_read '
                      f'({"; ".join(after["problems"])}) - removed')
    problems = []
    for entry in manifest['files']:
        data = after['files'].get(entry['path'])
        if data != files[entry['path']]:
            problems.append(entry['path'])
    untouched = {path: data for path, data in report['files'].items()
                 if path.casefold() not in {entry['path'].casefold() for entry in manifest['files']}}
    for path, data in untouched.items():
        if after['files'].get(path) != data:
            problems.append(path)
    replaced_keys = {entry['path'].casefold() for entry in manifest['files']}
    want_keys = {path.casefold() for path in untouched} | replaced_keys
    got_keys = {path.casefold() for path in after['files']}
    if got_keys != want_keys:
        problems.append(f'file set: the written image holds {sorted(got_keys - want_keys)} the source does not have '
                        f'and misses {sorted(want_keys - got_keys)} (no stale or lost files allowed)')
    geometry = {k: v for k, v in after.items() if k not in ('files', 'problems')}
    if problems or geometry != report.get('geometry', geometry):
        output.unlink(missing_ok=True)
        raise Refused(f'{output}: read-back check failed ({"; ".join(problems) or "geometry changed"}) - removed')
    report['output'] = str(output)
    report['output_sha256'] = common.sha(output)
    return report


# ---------------------------------------------------------------------------------------------------------------------------
# the command line

def report_lines(report):
    lines = [f'target: {report["target"]}']
    for change in report['changed']:
        if change['added']:
            lines.append(f'  + {change["path"]}: new, {change["new_bytes"]} bytes')
        else:
            lines.append(f'  ~ {change["path"]}: {change["old_bytes"]} -> {change["new_bytes"]} bytes')
    if not report['changed']:
        lines.append('  no file changes: the target already holds exactly this payload')
    delta = report['delta']
    lines.append(f'  byte delta: {delta:+d}' if delta else '  byte delta: 0')
    if report.get('output_sha256'):
        lines.append(f'  output: {report["output"]} sha256 {report["output_sha256"]}')
    return lines


def parser():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0], formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='command', required=True)

    pack = sub.add_parser('pack', help='bundle the changed payload files with a strict manifest.json')
    pack.add_argument('--payload', action='append', default=[], metavar='ESP/PATH=FILE',
                      help=f'a payload file, e.g. {ADT_PATH}=out/kernel.macho.adt (repeatable)')
    pack.add_argument('--payload-dir', type=Path, help='a directory tree to pack, rooted at EFI/ (its whole EFI/UniXNU/ tree)')
    pack.add_argument('--output', type=Path, required=True, help='the bundle directory to create')
    pack.add_argument('--version', required=True, help='the update version string recorded in the manifest')
    pack.add_argument('--seed-sha256', help='the target Data seed identity (common.seed_info identity_sha256)')
    pack.add_argument('--panel', choices=PANELS, help='the target panel vendor')
    pack.add_argument('--layout-kind', choices=LAYOUTS, help='the target store layout kind')
    pack.add_argument('--ram-window-mib', type=int, help='the XNU RAM window the bundle ADT asks for '
                      '(default: read from the bundled kernel.macho.adt)')
    pack.add_argument('--min-darwinboot-window-mib', type=int, help='the DarwinBoot window bound the update was '
                      'validated with (default: --ram-window-mib)')
    pack.add_argument('--hw-serial', help='pin the bundle to one unit (its 8-hex-digit ABL serial)')
    pack.add_argument('--rollback-base', type=Path, help='the ESP image or EFI/ tree the update is built against')
    pack.add_argument('--allow-new', action='store_true', help='allow payload files the rollback base does not have')

    verify = sub.add_parser('verify', help='validate a bundle against the target ESP image or build record')
    verify.add_argument('--bundle', type=Path, required=True)
    verify.add_argument('--esp', type=Path, help='the target ESP image')
    verify.add_argument('--installed-record', type=Path, help='the target ESP\'s build record (RECORD.json)')
    verify.add_argument('--panel', choices=PANELS, help='the target panel vendor when no record names it')
    verify.add_argument('--hw-serial', help='the target unit serial when no record names it')

    apply_cmd = sub.add_parser('apply-image', help='apply a verified bundle onto a fresh copy of the ESP image')
    apply_cmd.add_argument('--bundle', type=Path, required=True)
    apply_cmd.add_argument('--esp', type=Path, required=True, help='the installed ESP image (left untouched)')
    apply_cmd.add_argument('--output', type=Path, help='the updated copy to write')
    apply_cmd.add_argument('--installed-record', type=Path, help='the target ESP\'s build record (RECORD.json)')
    apply_cmd.add_argument('--panel', choices=PANELS)
    apply_cmd.add_argument('--hw-serial')
    apply_cmd.add_argument('--dry-run', action='store_true', help='report the changed files and byte delta only')
    return p


def main(argv=None):
    args = parser().parse_args(argv)
    try:
        if args.command == 'pack':
            payloads = {}
            for item in args.payload:
                path, sep, file = item.partition('=')
                need(sep and file, f'--payload expects ESP/PATH=FILE, got {item!r}')
                need(path not in payloads, f'{path}: packed twice')
                payloads[path] = Path(file)
            if args.payload_dir:
                root = args.payload_dir / 'EFI'
                need(root.is_dir(), f'{args.payload_dir}: no EFI/ tree to pack')
                for item in sorted(root.rglob('*')):
                    if item.is_file():
                        payloads[posixpath.join(item.parent.relative_to(args.payload_dir).as_posix(), item.name)] = item
            compat = {}
            if args.seed_sha256 is not None:
                compat['seed_sha256'] = normalize_sha(args.seed_sha256, '--seed-sha256')
            if args.panel is not None:
                compat['panel'] = args.panel
            if args.layout_kind is not None:
                compat['layout_kind'] = args.layout_kind
            if args.ram_window_mib is not None:
                compat['ram_window_mib'] = args.ram_window_mib
            if args.min_darwinboot_window_mib is not None:
                compat['min_darwinboot_window_mib'] = args.min_darwinboot_window_mib
            if args.hw_serial is not None:
                compat['hw_serial'] = args.hw_serial
            bundle = pack_bundle(payloads, out=args.output, version=args.version, compat=compat,
                                 rollback_base=args.rollback_base, allow_new=args.allow_new)
            manifest = load_bundle(bundle)[1]
            print(f'{bundle / MANIFEST_NAME}: {len(manifest["files"])} file(s), '
                  f'{sum(entry["bytes"] for entry in manifest["files"])} bytes of payload, '
                  f'{len(manifest["rollback_expect"])} rollback expectation(s)')
        elif args.command == 'verify':
            report = verify_bundle(args.bundle, esp=args.esp, record=args.installed_record,
                                   panel=args.panel, hw_serial=args.hw_serial)
            print('\n'.join(report_lines(report)) or f'{args.bundle}: verifies against {report["target"]}')
        else:
            report = apply_image(args.bundle, args.esp, args.output, record=args.installed_record,
                                 panel=args.panel, hw_serial=args.hw_serial, dry_run=args.dry_run)
            print('\n'.join(report_lines(report)))
    except Refused as error:
        print(f'REFUSED: {error}', file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())



