#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Fetch or verify the two Apple KC bases and verify standalone k27 build inputs."""

import argparse
import hashlib
import importlib
import json
import os
import plistlib
import re
import stat
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
LINES = ('k27', 'k273')
VARIANTS = ('native', 'native-wc', 'native-options', 'native-wc-options')
PRODUCTS = {'kernel', 'xnu', 'kdk_headers', 'headers', 'fakeroot', 'recipes', 'archives'}
RELINK_PRODUCTS = {'layout_reference_kernel', 'layout'}
SOURCE_NAMES = ('xnu', 'libdispatch', 'libplatform', 'AvailabilityVersions', 'ArmDTPlatform', 'ArmCpu')
SHA256 = re.compile(r'[0-9a-f]{64}')


def sha256(path):
    if not path.is_file():
        raise ValueError(f'missing regular file: {path}')
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        while chunk := stream.read(1 << 20):
            digest.update(chunk)
    return digest.hexdigest()


def check_file(path, expected, size=None):
    if not isinstance(expected, str) or not SHA256.fullmatch(expected):
        raise ValueError(f'{path}: expected a lowercase SHA-256 digest')
    actual = sha256(path)
    if actual != expected:
        raise ValueError(f'{path}: SHA-256 {actual} differs from the pin {expected}')
    if size is not None and path.stat().st_size != size:
        raise ValueError(f'{path}: size differs from the pinned {size} bytes')
    return actual


def read_json(path):
    return json.loads(path.read_bytes())


def kc_pin(pins, line):
    return pins['k27']['kernelcache'] if line == 'k27' else pins['kernelcache']


def check_kc(pins, line, path):
    pin = kc_pin(pins, line)
    try:
        return check_file(path, pin['sha256'], pin['size'])
    except ValueError as error:
        raise ValueError(f'{line} Apple KC: {error}') from error


def fetch_k27(pins, output):
    if output.exists():
        check_kc(pins, 'k27', output)
        return
    k27 = pins['k27']
    ipsw, member = k27['ipsw'], k27['member']
    sys.path.insert(0, str(REPO / 'tooling/k273'))
    helpers = importlib.import_module('ipsw-members')
    remote = helpers.Zip(ipsw['url'])
    if (remote.size, remote.server_sha256) != (ipsw['size'], ipsw['server_sha256']):
        raise ValueError('Apple CDN metadata differs from the pinned 26A434 IPSW')
    raw = remote.read('BuildManifest.plist')
    if hashlib.sha256(raw).hexdigest() != ipsw['build_manifest_sha256']:
        raise ValueError('26A434 BuildManifest.plist differs from its pin')
    manifest = plistlib.loads(raw)
    identity = helpers.identity_of(manifest, ipsw['identity'])
    path = identity['Manifest']['KernelCache']['Info']['Path']
    if manifest['ProductBuildVersion'] != ipsw['build'] or path != member['path']:
        raise ValueError('26A434 BuildManifest.plist has an unexpected build or KC member')
    data = remote.read(path)
    if f'{zlib.crc32(data):08x}' != member['crc32']:
        raise ValueError(f'{path}: CRC-32 differs from its pin')
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        source, decoded = Path(tmp) / path, Path(tmp) / 'kc27.bin'
        source.write_bytes(data)
        check_file(source, member['sha256'], member['size'])
        subprocess.run([sys.executable, str(REPO / 'tooling/k273/decompress-kernelcache.py'),
                        str(source), str(decoded), '--sha256', k27['kernelcache']['sha256']], check=True)
        check_kc(pins, 'k27', decoded)
        os.replace(decoded, output)


def source_pins():
    sys.path.insert(0, str(REPO / 'scripts'))
    from repo_manifest import load_manifest
    return load_manifest(REPO / 'unixnu.lock')['pin']


def baseline_pin():
    pin = read_json(HERE / 'k27-baseline-patches.json')
    if pin['schema'] != 1 or not re.fullmatch(r'[0-9a-f]{40}', pin['upstream_commit']):
        raise ValueError('invalid baseline patch manifest')
    return pin


def baseline_patches(directory, *, overlay):
    pin = baseline_pin()
    expected = pin['upstream']
    if overlay:
        extra = pin['overlay']
        # Standalone builds use the in-repo 0053 and 0054. The transition
        # builds may still apply the two equivalent overlay versions.
        if any((directory / row['path']).exists() for row in extra[-2:]):
            expected = expected + extra
        else:
            expected = expected + extra[:-2]
    actual = sorted(path.name for path in directory.glob('*.patch'))
    names = [row['path'] for row in expected]
    if actual != names:
        raise ValueError(f'{directory}: baseline patch set differs from the pinned series')
    return [{'path': f'baseline/{row["path"]}',
             'sha256': check_file(directory / row['path'], row['sha256'])}
            for row in expected]


def local_series(line, variant, top, first=53, *, standalone=False):
    local = sorted((REPO / 'patches/k27').glob('*.patch'))
    if type(top) is not int or not 54 <= top <= int(local[-1].name[:4]):
        raise ValueError('base_series_top is outside the tracked k27 series')
    wc = '-wc' in variant
    if top >= 77 and not wc:
        raise ValueError('patch 0077 requires the native-wc variant')
    base = [p for p in local if first <= int(p.name[:4]) <= top]
    if line == 'k27':
        if wc and top < 77:
            raise ValueError('native-wc requires patch 0077')
        groups = base
    else:
        relink = sorted((REPO / 'patches/k273').glob('*.patch'))
        tail = [p for p in local if top < int(p.name[:4]) and (wc or not p.name.startswith('0077-'))]
        groups = base + relink + tail
    if standalone:
        groups += sorted((REPO / 'patches/armcpu').glob('*.patch'))
    if variant.endswith('-options'):
        groups += sorted((REPO / 'patches/armdtplatform').glob('*.patch'))
    return groups


def patch_series(baseline, line, variant, top, *, standalone=False):
    series = baseline_patches(baseline, overlay=not standalone)
    if standalone:
        series += owned_baseline_patches()
    groups = local_series(line, variant, top, len(series) + 1, standalone=standalone)
    return series + [{'path': path.relative_to(REPO / 'patches').as_posix(), 'sha256': sha256(path)}
                     for path in groups]


def owned_baseline_patches():
    return [{'path': f'k27-baseline/{row["path"]}',
             'sha256': check_file(REPO / 'patches/k27-baseline' / row['path'], row['sha256'])}
            for row in baseline_pin()['overlay'][:3]]


def relative_path(value):
    path = Path(value)
    if not path.parts or path.is_absolute() or '..' in path.parts or value != path.as_posix():
        raise ValueError(f'expected a normalized build-root-relative path: {value}')
    return path


def snapshot(root, paths, *, recipes=False):
    entries = {}

    def visit(path):
        key = path.relative_to(root).as_posix()
        mode = path.lstat().st_mode
        if stat.S_ISLNK(mode):
            if not path.resolve().is_relative_to(root):
                raise ValueError(f'{path}: symlink escapes the build root')
            entries[key] = {'target': os.readlink(path)}
        elif stat.S_ISDIR(mode):
            if not recipes:
                entries[key] = {'directory': True}
            for child in sorted(path.iterdir()):
                if child.name != '.git':
                    visit(child)
        elif stat.S_ISREG(mode):
            if not recipes or path.suffix == '.json':
                entries[key] = {'sha256': sha256(path), 'executable': bool(mode & 0o111)}
        else:
            raise ValueError(f'{path}: unsupported file type')

    for item in paths:
        path = root / relative_path(item)
        if path.parent.resolve() != path.parent or '.git' in path.relative_to(root).parts:
            raise ValueError(f'{path}: use product paths with real parent directories and exclude Git metadata')
        visit(path)
    if not any('sha256' in entry for entry in entries.values()):
        raise ValueError(f'no regular files in product paths: {paths}')
    return entries


def plan_data(path, line, variant, pins):
    plan = read_json(path)
    if plan['schema'] != 1:
        raise ValueError('unsupported input plan schema')
    if (plan['line'], plan['variant']) != (line, variant):
        raise ValueError(f'expected build line/variant {line}/{variant}, got {plan["line"]}/{plan["variant"]}')
    inputs = plan['inputs']
    required = {'base_kc', 'kdk_dmg', 'ld_classic'}
    if line == 'k273':
        required |= {'gop_reference_kc'}
    if not required <= inputs.keys() or inputs.keys() - required - {'metal_bridge'}:
        raise ValueError(f'expected inputs {", ".join(sorted(required))} and optional metal_bridge')
    hashes = {}
    for name, entry in inputs.items():
        source = path.parent / entry['path']
        pin = entry['sha256']
        hashes[name] = check_file(source, pin)
        if name in ('base_kc', 'gop_reference_kc'):
            official = kc_pin(pins, line if name == 'base_kc' else 'k27')
            if pin != official['sha256'] or source.stat().st_size != official['size']:
                raise ValueError(f'{name}: expected the official Apple KC pin {official["sha256"]}')
        if name == 'ld_classic' and not os.access(source, os.X_OK):
            raise ValueError(f'{source}: ld-classic is not executable')
    if not isinstance(plan['toolchain'], str) or not plan['toolchain'].strip():
        raise ValueError('toolchain must identify the producer Xcode, SDK, compiler and linker')
    sources = source_pins()
    top = plan['base_series_top']
    patches = patch_series(path.parent / plan['baseline'], line, variant, top,
                           standalone=plan.get('standalone', False))
    groups = PRODUCTS | (RELINK_PRODUCTS if line == 'k273' else set())
    if plan['products'].keys() != groups:
        raise ValueError(f'expected product groups: {", ".join(sorted(groups))}')
    root = (path.parent / plan['build_root']).resolve(strict=True)
    metadata = {'schema': 1, 'line': line, 'variant': variant, 'toolchain': plan['toolchain'],
                'sources': {name: sources[name]['commit'] for name in SOURCE_NAMES},
                'inputs': hashes, 'patches': patches, 'base_series_top': top, 'build_root': str(root),
                'product_paths': plan['products']}
    if line == 'k273':
        metadata['layout_sources'] = [
            {'path': name, 'sha256': sha256(REPO / name)}
            for name in ('tooling/kc/fileset_kc.py', 'tooling/kc/kc_layout.py', 'tooling/kc/kc-keep.txt')
        ]
    return root, metadata


def product_entries(root, groups):
    products = {}
    for name, paths in groups.items():
        if not isinstance(paths, list) or not paths or not all(isinstance(p, str) for p in paths):
            raise ValueError(f'{name}: expected a list of relative product paths')
        if name in ('kernel', 'layout_reference_kernel'):
            if len(paths) != 1 or not (root / relative_path(paths[0])).is_file():
                raise ValueError(f'{name}: expected one kernel file')
        products[name] = snapshot(root, paths, recipes=name == 'recipes')
    all_paths = {key for entries in products.values() for key in entries}
    for entries in products.values():
        for path, entry in entries.items():
            if 'target' in entry:
                resolved = (root / path).resolve()
                if resolved.exists() and resolved.relative_to(root).as_posix() not in all_paths:
                    raise ValueError(f'{path}: symlink target is outside the recorded product paths')
    return products


def record_build(plan, record, line, variant, pins, producer=None):
    root, metadata = plan_data(plan, line, variant, pins)
    if producer:
        top, kernel, recipes = producer
        paths = metadata['product_paths']
        if (int(top) != metadata['base_series_top']
                or [root / path for path in paths['kernel']] != [Path(kernel).resolve()]
                or [root / path for path in paths['recipes']] != [Path(recipes).resolve()]):
            raise ValueError('input plan must match the producing stage patch level, kernel and recipe directory')
    output = record.resolve()
    if output == plan.resolve() or any(
        output.is_relative_to(root / relative_path(path))
        for paths in metadata['product_paths'].values() for path in paths
    ):
        raise ValueError('put the record outside the input plan and recorded product paths')
    metadata['products'] = product_entries(root, metadata['product_paths'])
    data = (json.dumps(metadata, sort_keys=True, indent=2) + '\n').encode()
    with tempfile.TemporaryDirectory(dir=record.parent) as tmp:
        staged = Path(tmp) / 'build-record.json'
        staged.write_bytes(data)
        os.replace(staged, record)
    print(f'build record SHA-256 {hashlib.sha256(data).hexdigest()}')


def verify_build(plan, record, expected, line, variant, pins):
    data = record.read_bytes()
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError('build record differs from its trusted SHA-256')
    recorded = json.loads(data)
    root, metadata = plan_data(plan, line, variant, pins)
    if line == 'k273' and 'layout_sources' not in recorded:
        del metadata['layout_sources']
        metadata['layout_patches'] = [
            {'path': path.relative_to(REPO / 'patches').as_posix(), 'sha256': sha256(path)}
            for path in sorted((REPO / 'patches/k273-kc').glob('*.patch'))
        ]
    for key, value in metadata.items():
        if recorded.get(key) != value:
            raise ValueError(f'build record {key} differs from the input plan or the pinned order')
    current = product_entries(root, metadata['product_paths'])
    for group, entries in current.items():
        previous = recorded['products'][group]
        for path in sorted(entries.keys() | previous.keys()):
            if entries.get(path) != previous.get(path):
                raise ValueError(f'build record {group}: changed or missing product {path}')
    print(f'verified {line}/{variant} inputs and build record')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    kc = commands.add_parser('kc', help='verify a decompressed Apple KC, including an explicit override')
    kc.add_argument('line', choices=LINES)
    kc.add_argument('path', type=Path)
    commands.add_parser('fetch-k27', help='fetch only the pinned vma2 member and decompress it').add_argument('path', type=Path)
    commands.add_parser('baseline', help='verify the ordered upstream patches 0001–0049').add_argument('path', type=Path)
    for name in ('check', 'record', 'verify'):
        command = commands.add_parser(name)
        command.add_argument('plan', type=Path)
        command.add_argument('--line', required=True, choices=LINES)
        command.add_argument('--variant', required=True, choices=VARIANTS)
        if name != 'check':
            command.add_argument('record', type=Path)
        if name == 'verify':
            command.add_argument('--record-sha256', required=True)
        elif name == 'record':
            command.add_argument('--producer', nargs=3, metavar=('TOP', 'KERNEL', 'RECIPES'),
                                 help='bind the record to the producing stage kernel and recipe directory')
    args = parser.parse_args()
    try:
        if args.command == 'baseline':
            baseline_patches(args.path, overlay=False)
            return 0
        pins = read_json(HERE / 'pins.json')
        if args.command == 'kc':
            check_kc(pins, args.line, args.path)
        elif args.command == 'fetch-k27':
            fetch_k27(pins, args.path)
        elif args.command == 'check':
            plan_data(args.plan, args.line, args.variant, pins)
            print(f'verified {args.line}/{args.variant} input pins')
        elif args.command == 'record':
            record_build(args.plan, args.record, args.line, args.variant, pins, args.producer)
        else:
            verify_build(args.plan, args.record, args.record_sha256, args.line, args.variant, pins)
    except (OSError, ValueError, KeyError, TypeError, AttributeError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f'k27 inputs: {error}', file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
