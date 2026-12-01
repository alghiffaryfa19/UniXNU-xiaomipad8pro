#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Verify the ordered kernel patches and stage a pinned, private XNU checkout."""

import argparse
import hashlib
import importlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from urllib.request import urlopen

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'repro'))
inputs = importlib.import_module('k27-inputs')
REPO = inputs.REPO

GIT_ENV = {key: value for key, value in os.environ.items() if not key.startswith('GIT_')}
GIT_ENV.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM='1', GIT_NO_REPLACE_OBJECTS='1')
GIT = ['git', '-c', 'core.hooksPath=/dev/null', '-c', 'commit.gpgsign=false',
       '-c', 'am.threeWay=false', '-c', 'core.autocrlf=false',
       '-c', 'user.name=UniXNU-piano', '-c', 'user.email=build@piano.invalid']


def git(repo, *args, capture=False):
    return subprocess.run([*GIT, '-C', str(repo), *args], env=GIT_ENV, check=True,
                          stdout=subprocess.PIPE if capture else None).stdout


def revision(repo, name):
    return git(repo, 'rev-parse', '--verify', name, capture=True).decode().strip()


def tree_sha256(repo, commit):
    """Hash Git paths, modes and blob bytes independently of Git's object IDs."""
    listing = git(repo, 'ls-tree', '-r', '-z', commit, capture=True)
    digest = hashlib.sha256()
    with subprocess.Popen([*GIT, '-C', str(repo), 'cat-file', '--batch'], env=GIT_ENV,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as blobs:
        for row in listing.split(b'\0')[:-1]:
            meta, path = row.split(b'\t', 1)
            mode, kind, oid = meta.split()
            if kind != b'blob':
                raise ValueError(f'unsupported Git object in source: {path!r}')
            blobs.stdin.write(oid + b'\n')
            blobs.stdin.flush()
            header = blobs.stdout.readline().split()
            if len(header) != 3 or header[:2] != [oid, b'blob']:
                raise ValueError(f'missing Git blob for {path!r}')
            size = int(header[2])
            digest.update(mode + b' ' + header[2] + b' ' + path + b'\0')
            remaining = size
            while remaining:
                chunk = blobs.stdout.read(min(remaining, 1 << 20))
                if not chunk:
                    raise ValueError(f'truncated Git blob for {path!r}')
                digest.update(chunk)
                remaining -= len(chunk)
            if blobs.stdout.read(1) != b'\n':
                raise ValueError(f'invalid Git blob trailer for {path!r}')
        blobs.stdin.close()
        if blobs.wait():
            raise ValueError('git cat-file failed')
    return digest.hexdigest()


def source_pin(sources):
    pin = inputs.read_json(HERE / 'xnu.json')
    if pin['schema'] != 1 or pin['commit'] != sources['xnu']['commit']:
        raise ValueError('XNU content pin disagrees with unixnu.lock')
    if not inputs.SHA256.fullmatch(pin['sha256']):
        raise ValueError('invalid XNU source SHA-256 pin')
    return {**sources['xnu'], 'sha256': pin['sha256']}


def patch_plan(baseline, line, variant, top):
    manifest = inputs.baseline_pin()
    if baseline is None:
        upstream = [dict(row, path=f'baseline/{row["path"]}') for row in manifest['upstream']]
    else:
        upstream = inputs.baseline_patches(baseline, overlay=False)
    if [int(Path(row['path']).name[:4]) for row in upstream] != list(range(1, 50)):
        raise ValueError('expected the ordered upstream patches 0001–0049')
    return upstream + inputs.owned_baseline_patches() + [
        {'path': path.relative_to(REPO / 'patches').as_posix(), 'sha256': inputs.sha256(path)}
        for path in inputs.local_series(line, variant, top, standalone=True)
    ]


def verified_patch(entry, baseline, url):
    group, name = entry['path'].split('/')
    if group == 'baseline' and baseline is None:
        with urlopen(f'{url}/{name}', timeout=30) as file:
            data = file.read()
    else:
        path = baseline / name if group == 'baseline' else REPO / 'patches' / entry['path']
        data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != entry['sha256']:
        raise ValueError(f'{entry["path"]}: patch SHA-256 differs from the plan')
    return data


def apply_patch(checkout, entry, data):
    headers = data.split(b'\n\n', 1)[0]
    if data.startswith(b'From ') and re.search(rb'^From: .*<[^ <>]+@[^ <>]+>', headers, re.M):
        command = ['am', '-q', '--committer-date-is-author-date', '--whitespace=nowarn']
    else:
        # Some tracked deltas have no complete mail envelope. Their original
        # attribution stays in the patch and its series README.
        command = ['apply', '--index', '--whitespace=nowarn', '-']
    result = subprocess.run([*GIT, '-C', str(checkout), *command], input=data, env=GIT_ENV)
    if result.returncode:
        raise ValueError(f'{entry["path"]}: patch does not apply to pinned XNU')
    if command[0] == 'apply':
        date = '2000-01-01T00:00:00+00:00'
        subprocess.run([*GIT, '-C', str(checkout), 'commit', '-qm', f'Apply {entry["path"]}'],
                       env=dict(GIT_ENV, GIT_AUTHOR_DATE=date, GIT_COMMITTER_DATE=date), check=True)


def check_checkout(destination, metadata, state_file):
    state = inputs.read_json(state_file)
    if state['plan'] != metadata or revision(destination, 'HEAD') != state['head']:
        raise ValueError(f'{destination}: source or patch plan changed, use a fresh build root')
    if git(destination, 'status', '--porcelain', '--untracked-files=all', '--ignored', capture=True):
        raise ValueError(f'{destination}: staged XNU checkout is dirty')
    pin = metadata['xnu']
    if tree_sha256(destination, pin['commit']) != pin['sha256']:
        raise ValueError(f'{destination}: XNU source tree SHA-256 differs from its pin')
    return state


def stage(destination, metadata, source, baseline):
    if destination.is_symlink():
        raise ValueError(f'{destination}: expected an owned checkout directory')
    destination = destination.parent.resolve() / destination.name
    for supplied in (source, baseline):
        if supplied and destination.is_relative_to(Path(supplied).resolve()):
            raise ValueError('the XNU checkout must be outside the input directories')
    state_file = Path('.git/piano-source.json')
    if destination.exists():
        if not (destination / state_file).is_file():
            raise ValueError(f'{destination}: existing checkout has no source record')
        return check_checkout(destination, metadata, destination / state_file)

    destination.parent.mkdir(parents=True, exist_ok=True)
    pin = metadata['xnu']
    upstream = metadata['baseline_commit']
    url = f'https://raw.githubusercontent.com/Droid-VM/macOS-DroidVM/{upstream}/patches/xnu-12377'
    with TemporaryDirectory(prefix='.xnu-', dir=destination.parent) as temp:
        root = Path(temp)
        checkout = root / 'checkout'
        checkout.mkdir()
        git(checkout, 'init', '-q')
        git(checkout, 'fetch', '-q', '--no-tags', '--depth=1', source or pin['git'], pin['commit'])
        if revision(checkout, 'FETCH_HEAD') != pin['commit'] or tree_sha256(checkout, pin['commit']) != pin['sha256']:
            raise ValueError('XNU source commit or tree SHA-256 differs from its pin')
        git(checkout, 'checkout', '-q', '--detach', pin['commit'])
        for entry in metadata['patches']:
            if not entry['path'].startswith(('armdtplatform/', 'armcpu/')):
                apply_patch(checkout, entry, verified_patch(entry, baseline, url))
        state = {'plan': metadata, 'head': revision(checkout, 'HEAD'),
                 'tree': revision(checkout, 'HEAD^{tree}')}
        (checkout / state_file).write_text(json.dumps(state, indent=2) + '\n')
        # Publish only after the complete series applied. A failed fetch or am
        # leaves no checkout for a retry to mistake for a finished source.
        checkout.rename(destination)
        return state


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--line', choices=inputs.LINES, required=True)
    parser.add_argument('--variant', choices=inputs.VARIANTS, required=True)
    parser.add_argument('--top', type=int, required=True)
    parser.add_argument('--baseline', type=Path, help='pinned upstream 0001–0049 directory')
    parser.add_argument('--xnu-repo', type=Path, help='local Git mirror of the pinned Apple source')
    parser.add_argument('--stage', type=Path, help='publish an isolated checkout at this path')
    args = parser.parse_args()
    try:
        sources = inputs.source_pins()
        metadata = {'xnu': source_pin(sources), 'baseline_commit': inputs.baseline_pin()['upstream_commit'],
                    'line': args.line, 'variant': args.variant, 'base_series_top': args.top,
                    'patches': patch_plan(args.baseline, args.line, args.variant, args.top)}
        if args.stage:
            source = str(args.xnu_repo.resolve(strict=True)) if args.xnu_repo else None
            metadata = stage(args.stage.absolute(), metadata, source, args.baseline)
        print(json.dumps(metadata, indent=2))
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(2, f'k27 source: {error}\n')


if __name__ == '__main__':
    main()
