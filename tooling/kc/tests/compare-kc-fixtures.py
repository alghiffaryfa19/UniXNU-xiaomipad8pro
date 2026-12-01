#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare owned and legacy KC outputs on supplied, read-only host fixtures."""

import argparse
from base64 import b64encode
import hashlib
import json
import mmap
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import uuid

TOOLS = Path(__file__).resolve().parents[1]
REPO = TOOLS.parents[1]
sys.path.insert(0, str(TOOLS))

from fileset_kc import Kernelcache, load_commands
from kc_layout import BASE, DISK_IMAGES, kernel_segments, prelink_info

LEGACY_FILES = (
    'configs/kc-keep.txt', 'k27/kc-build27-piano.py', 'k27/kc-build273-piano.py', 'k27/kc27-layout.py',
    'scripts/kc-build.py', 'scripts/kc_native.py', 'scripts/kc_reloc.py', 'scripts/fileset_kc.py',
)


def run(script, *args, env=None, cwd=None):
    result = subprocess.run([sys.executable, script, *args], capture_output=True, text=True, env=env, cwd=cwd, timeout=180)
    if result.returncode:
        raise ValueError(f'{script}:\n{result.stdout}\n{result.stderr}')
    return result.stdout


def hash_file(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def require_same(legacy, owned):
    digest = hash_file(owned)
    if digest == hash_file(legacy):
        return digest
    with legacy.open('rb') as before, owned.open('rb') as after:
        offset = 0
        while True:
            old, new = before.read(65536), after.read(65536)
            if old != new:
                index = next((i for i, (a, b) in enumerate(zip(old, new)) if a != b), min(len(old), len(new)))
                raise ValueError(f'collections differ at file offset {offset + index:#x}: '
                                 f'legacy {old[index:index + 8].hex()}, owned {new[index:index + 8].hex()}')
            if not old:
                raise ValueError('collection changed during comparison')
            offset += len(old)


def restore_legacy_kext_uuids(path, descriptors):
    # The owned linker keys format lookups by __TEXT content. Undo only that change in the comparison copy.
    with path.open('r+b') as stream, mmap.mmap(stream.fileno(), 0) as data:
        kc = Kernelcache(data)
        rows = {row['CFBundleIdentifier']: row for row in prelink_info(kc)['_PrelinkInfoDictionary']}
        segment = next(seg for seg in kc.segments if seg['name'] == '__PRELINK_INFO')
        info = next(sec for sec in segment['sections'] if sec['name'] == '__info')
        start, end = info['fileoff'], info['fileoff'] + info['size']
        for descriptor in descriptors:
            spec = json.loads(descriptor.read_text())
            if 'objects' not in spec:
                continue
            bundle = spec['bundle']
            header = kc.entries[bundle]['fileoff']
            offset = next(pos + 8 for cmd, pos, _ in load_commands(data, header) if cmd == 0x1b)
            image_uuid = data[offset:offset + 16]
            encoded = b64encode(image_uuid)
            at = data.find(encoded, start, end)
            if image_uuid != rows[bundle].get('OSBundleUUID') or at == -1 or data.find(encoded, at + 1, end) != -1:
                raise ValueError(f'{bundle}: cannot match the Mach-O UUID with its prelink UUID')
            legacy_uuid = uuid.uuid5(uuid.NAMESPACE_URL, bundle).bytes
            data[offset:offset + 16] = legacy_uuid
            data[at:at + len(encoded)] = b64encode(legacy_uuid)


def stage_legacy(source, dest):
    for name in LEGACY_FILES:
        path = dest / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if (source / name).is_file():
            shutil.copyfile(source / name, path)
    for path in sorted([*(REPO / 'patches/k273-kc').glob('*.patch'), *(REPO / 'patches/k27-kc').glob('*.patch')]):
        command = ['git', '--git-dir=/dev/null', 'apply']
        reverse = subprocess.run([*command, '--reverse', '--check', path], cwd=dest, capture_output=True)
        if reverse.returncode:
            subprocess.run([*command, path], cwd=dest, check=True)


def compare_layout(args, root):
    old_shell = root / 'k27/old.sh'
    new_shell = root / 'k27/new.sh'
    descriptors = root / 'descriptors'
    descriptors.mkdir()
    for i, path in enumerate(args.descriptors):
        (descriptors / f'{i}.json').symlink_to(path)
    run(root / 'k27/kc27-layout.py', args.base, args.reference, '--natives', descriptors, '--write', old_shell)
    run(TOOLS / 'kc_layout.py', args.base, args.reference, '--natives', descriptors, '--write', new_shell)
    expected = subprocess.check_output(['bash', old_shell], text=True).split()
    owned = subprocess.check_output(['bash', new_shell], text=True).split()
    if expected != owned:
        raise ValueError(f'relink flags differ\nlegacy: {expected}\nowned: {owned}')
    old = json.loads(old_shell.with_suffix('.json').read_text())
    new = json.loads(new_shell.with_suffix('.json').read_text())
    if any(new[name] != value for name, value in old.items()):
        raise ValueError('relink JSON addresses differ')
    print(f'{args.line}: relink flags and JSON addresses match', flush=True)


def compare_links(args, root):
    legacy_input = root / 'base-normalized.bin'
    run(REPO / 'tooling/k27/normalize-bluetooth-codeless.py', args.base, legacy_input)
    stock = Kernelcache(args.base.read_bytes())
    starts = {seg['name']: seg['va'] - stock.base for seg in stock.segments}
    kernel = kernel_segments(args.kernel.read_bytes())
    # Relink plans use a reference kernel and growth margin. The link compares
    # the top-level starts for the already linked kernel supplied by the test.
    layout = root / 'k27/segaddrs.json'
    layout.write_text(json.dumps(dict(DATA_CONST_START=starts['__DATA_CONST'],
                                      DATA_START=kernel['__KLDDATA']['va'] - BASE)))
    del stock
    keep = (TOOLS / 'kc-keep.txt').read_text().split() + list(DISK_IMAGES)
    env = {name: value for name, value in os.environ.items()
           if not name.startswith(('KC_', 'PIANO_'))}
    env.update(KC_NATIVE_PLACEMENT=args.placement, KC_NATIVE_CONST_TO_TEXT=str(int(args.const_to_text)), PYTHONDONTWRITEBYTECODE='1')
    old, new = (root / f'{label}.bin' for label in ('legacy', 'owned'))
    wrapper = 'kc-build27-piano.py' if args.line == 'k27' else 'kc-build273-piano.py'
    run(root / 'k27' / wrapper, legacy_input, args.kernel, old, '--keep', *keep, '--native', *args.descriptors, env=env, cwd=root)
    run(TOOLS / 'kc-build.py', args.base, args.kernel, new, '--keep', *keep, '--native', *args.descriptors, env=env)
    if old.with_suffix('.natives.json').read_bytes() != new.with_suffix('.natives.json').read_bytes():
        raise ValueError('native symbol maps differ')
    comparison = root / 'owned-legacy-uuids.bin'
    shutil.copyfile(new, comparison)
    restore_legacy_kext_uuids(comparison, args.descriptors)
    digest = require_same(old, comparison)
    print(f'{args.line} {args.placement} const-to-text={int(args.const_to_text)}: matching KC SHA-256 {digest} with legacy UUIDs', flush=True)
    if args.compact:
        for path in (old, new, comparison):
            compacted = path.with_suffix('.compact.bin')
            run(REPO / 'tooling/k273/compact-kc-linkedit.py', path, compacted)
            path.unlink()
            compacted.replace(path)
        digest = require_same(old, comparison)
        print(f'{args.line}: matching compacted KC SHA-256 {digest} with legacy UUIDs', flush=True)
    print(run(TOOLS / 'check-kc-output.py', new, *args.descriptors).strip())
    if args.bluetooth:
        print(run(REPO / 'tooling/k27/check-bluetooth-stack.py', new).strip())
    if args.usbhost:
        print(run(REPO / 'tooling/k27/check-usbhost-stack.py', new).strip())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('line', choices=('k27', 'k273'))
    parser.add_argument('--legacy-tree', required=True, type=Path)
    parser.add_argument('--base', required=True, type=Path)
    parser.add_argument('--kernel', required=True, type=Path)
    parser.add_argument('--reference', type=Path, help='also compare relink flags using this reference kernel')
    parser.add_argument('--placement', choices=('best-fit', 'first-fit'), default='best-fit')
    parser.add_argument('--const-to-text', action='store_true')
    parser.add_argument('--compact', action='store_true')
    parser.add_argument('--bluetooth', action='store_true')
    parser.add_argument('--usbhost', action='store_true')
    parser.add_argument('descriptors', nargs='+', type=Path)
    args = parser.parse_args()
    args.legacy_tree, args.base, args.kernel = (path.resolve() for path in (args.legacy_tree, args.base, args.kernel))
    args.descriptors = [path.resolve() for path in args.descriptors]
    if args.reference:
        args.reference = args.reference.resolve()
    try:
        run(REPO / 'tooling/repro/k27-inputs.py', 'kc', args.line, args.base)
        with TemporaryDirectory(prefix='compare-kc-') as directory:
            root = Path(directory)
            try:
                stage_legacy(args.legacy_tree, root)
                if args.reference:
                    compare_layout(args, root)
                compare_links(args, root)
            finally:
                for path in root.glob('*.bin'):
                    path.unlink()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f'KC comparison: {error}\n')


if __name__ == '__main__':
    main()
