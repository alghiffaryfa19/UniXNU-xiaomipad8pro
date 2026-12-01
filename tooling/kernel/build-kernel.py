#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Build the native k27 or k273 kernel and compile recipes in an isolated host directory."""

import argparse
import fcntl
import hashlib
import importlib
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

source = importlib.import_module('k27-source')
inputs = source.inputs
HERE, REPO = source.HERE, source.REPO
OBJ = Path('obj/DEVELOPMENT_ARM64_BCM2837')
CPP_RECIPE = 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
C_RECIPE = 'bsd/DEVELOPMENT/bsd_init.o.json'
FIREHOSE = 'usr/local/lib/kernel/libfirehose_kernel.a'
PLATFORMS = ('ArmDTPlatform', 'ArmCpu')
APPLE = ('libdispatch', 'libplatform', 'AvailabilityVersions')
KEXT_HEADERS = ('inc-hid', 'inc-net-piano', 'inc-gfx', 'storage-abi/include')


def run(*args, capture=False, env=None):
    return subprocess.run(args, check=True, text=True, env=env, stdout=subprocess.PIPE if capture else sys.stderr).stdout


def input_path(name):
    value = os.environ.get(name)
    if not value:
        raise ValueError(f'set {name} to an explicit path')
    return Path(value).resolve(strict=True)


def tree_digest(path, products=None):
    if products is None:
        products = [p.name for p in sorted(path.iterdir()) if p.name != '.git']
    entries = inputs.snapshot(path, products)
    for name, entry in entries.items():
        if 'target' in entry:
            resolved = (path / name).resolve().relative_to(path).as_posix()
            if resolved not in entries:
                raise ValueError(f'{path / name}: symlink target is outside the verified header tree')
            entry['resolved'] = resolved
    return hashlib.sha256(json.dumps(entries, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def verify_tree(name, products=None):
    path = input_path(name)
    digest = tree_digest(path, products)
    if digest != os.environ.get(name + '_SHA256'):
        raise ValueError(f'{name} tree SHA-256 differs from {name}_SHA256')
    return path, digest


def verify_file(name, path=None):
    path = path if path is not None else input_path(name)
    return path, inputs.check_file(path, os.environ.get(name + '_SHA256'))


def write_json(path, data):
    with TemporaryDirectory(dir=path.parent) as temp:
        staged = Path(temp) / path.name
        staged.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')
        staged.replace(path)


def toolchain():
    env = dict(os.environ)
    env['DEVELOPER_DIR'] = env.get('DEVELOPER_DIR') or run('xcode-select', '-p', capture=True).strip()
    env.setdefault('JOBS', str(os.cpu_count() or 4))
    gsed = Path(env.get('K27_GNU_SED_BIN', '/opt/homebrew/opt/gnu-sed/libexec/gnubin'))
    if not (gsed / 'sed').is_file():
        raise ValueError('set K27_GNU_SED_BIN to the directory containing GNU sed as sed')
    env['PATH'] = os.pathsep.join((str(gsed), env.get('LLVM_BIN', '/opt/homebrew/opt/llvm/bin'), env['PATH']))
    compiler = Path(run('xcrun', '-sdk', 'iphoneos', '--find', 'clang', capture=True, env=env).strip()).resolve(strict=True)
    info = {'developer_dir': env['DEVELOPER_DIR'],
            'xcode': run('xcodebuild', '-version', capture=True, env=env).strip(),
            'sdk': run('xcrun', '-sdk', 'iphoneos', '--show-sdk-path', capture=True, env=env).strip(),
            'sdk_build': run('xcrun', '-sdk', 'iphoneos', '--show-sdk-build-version', capture=True, env=env).strip(),
            'clang': run(compiler, '--version', capture=True, env=env).strip(),
            'clang_sha256': inputs.sha256(compiler)}
    return env, info


def materialize_pin(root, name, pins, mirror):
    pin = pins[name]
    with TemporaryDirectory(prefix=f'.{name}-', dir=root.parent) as staging:
        checkout = Path(staging) / name
        checkout.mkdir()
        source.git(checkout, 'init', '-q')
        remote = str((mirror / name).resolve(strict=True)) if mirror else pin['git']
        source.git(checkout, 'fetch', '-q', '--depth=1', '--no-tags', remote, pin['commit'])
        if source.revision(checkout, 'FETCH_HEAD') != pin['commit']:
            raise ValueError(f'{name} source commit differs from unixnu.lock')
        source.git(checkout, 'checkout', '-q', '--detach', pin['commit'])
        checkout.rename(root)


def build_fakeroot(root, xnu, kdk, pins, env):
    work = root / 'fakeroot-build'
    fakeroot = work / 'fakeroot'
    state = work / 'built.json'
    if state.exists():
        if tree_digest(fakeroot) != inputs.read_json(state)['sha256']:
            raise ValueError(f'{fakeroot}: source-built fakeroot changed')
        return fakeroot
    for name in APPLE:
        dest = work / 'src' / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        if not dest.exists():
            materialize_pin(dest, name, pins, None)
        elif source.revision(dest, 'HEAD') != pins[name]['commit']:
            raise ValueError(f'{name} fakeroot source commit changed')
    run('bash', '-euo', 'pipefail', '-c',
        '. "$1"; WORK=$2; stage_apple_fakeroot "$3" "$4" "$5"', 'fakeroot',
        HERE / 'fakeroot.sh', work, fakeroot, xnu, kdk, env=env)
    write_json(state, {'sha256': tree_digest(fakeroot)})
    return fakeroot


def build_platform(root, recipes, plan, pins, env):
    mirror = input_path('K27_PLATFORM_SOURCE_ROOT') if os.environ.get('K27_PLATFORM_SOURCE_ROOT') else None
    compiler = REPO / 'tooling/k27/build-native-kext.py'
    hashes = {}
    for name in PLATFORMS:
        work = root / 'platform' / name
        work.mkdir(parents=True, exist_ok=True)
        with TemporaryDirectory(prefix='.platform-', dir=work) as temp:
            stage = Path(temp)
            checkout = stage / name
            materialize_pin(checkout, name, pins, mirror)
            for entry in plan['patches']:
                if entry['path'].startswith(f'{name.lower()}/'):
                    data = source.verified_patch(entry, None, None)
                    subprocess.run([*source.GIT, '-C', checkout, 'apply', '--index', '-'],
                                   input=data, env=source.GIT_ENV, check=True)
            obj = stage / 'objects'
            run(sys.executable, compiler, name, checkout / f'{name}.cpp', '--out', obj,
                '-I', checkout, env=dict(env, K27_RECIPE_DIR=str(recipes)))
            archive = stage / f'lib{name}.a'
            run('xcrun', 'libtool', '-static', '-D', '-o', archive,
                *inputs.read_json(obj / 'objects.json'), env=env)
            archive.replace(work / archive.name)
            hashes[name] = inputs.sha256(work / archive.name)
    return hashes


def build(root, xnu, plan, pins, reference):
    line = plan['line']
    kc_name = 'K27_KC' if line == 'k27' else 'K273_KC'
    kc = input_path(kc_name)
    kc_sha = inputs.check_kc(inputs.read_json(inputs.HERE / 'pins.json'), line, kc)
    ld, ld_sha = verify_file('LD_CLASSIC')
    kdk, kdk_sha = verify_tree('K27_KDK_HEADERS')
    ref = verify_file('K27_REFERENCE_KERNEL', reference) if reference else None
    env, tools = toolchain()
    if not os.access(ld, os.X_OK):
        raise ValueError(f'{ld}: linker must be executable')
    ld_version = subprocess.check_output([ld, '-v'], stderr=subprocess.STDOUT, text=True).strip()
    fakeroot = verify_tree('K27_FAKEROOT') if os.environ.get('K27_FAKEROOT') else None

    context = {'root': str(root), 'source': plan, 'toolchain': tools, 'kc_sha256': kc_sha,
               'ld_classic': [str(ld), ld_sha, ld_version], 'kdk_headers': [str(kdk), kdk_sha],
               'fakeroot': list(map(str, fakeroot)) if fakeroot else None,
               'reference': list(map(str, ref)) if ref else None,
               'pins': {name: pins[name]['commit'] for name in (*PLATFORMS, *APPLE)},
               'recipe_sha256': {path.name: inputs.sha256(path) for path in
                                (Path(__file__), HERE / 'native-make.sh', HERE / 'fakeroot.sh',
                                 HERE / 'k27-source.py', HERE / 'vma2-segaddrs.sh',
                                 REPO / 'tooling/kc/kc_layout.py', REPO / 'tooling/kc/fileset_kc.py',
                                 REPO / 'tooling/kc/kc-keep.txt', REPO / 'tooling/k27/build-native-kext.py')}}
    config = root / 'build-config.json'
    if config.exists() and inputs.read_json(config) != context:
        raise ValueError(f'{root}: build inputs changed, use a fresh build root')
    if not config.exists():
        write_json(config, context)
    receipt = root / 'kernel.build-record.json'
    receipt.unlink(missing_ok=True)
    for path in (root, kdk, ld, *(fakeroot[:1] if fakeroot else ())):
        if any(c.isspace() for c in str(path)):
            raise ValueError(f'{path}: XNU make requires input paths without whitespace')
    fr = fakeroot[0] if fakeroot else build_fakeroot(root, xnu, kdk, pins, env)
    firehose_sha = inputs.sha256(fr / FIREHOSE)
    fr_digest = fakeroot[1] if fakeroot else tree_digest(fr)
    linker = root / 'linker'
    linker.mkdir(exist_ok=True)
    (linker / 'ld').unlink(missing_ok=True)
    (linker / 'ld').symlink_to(ld)

    planner = REPO / 'tooling/kc/kc_layout.py'
    natives = REPO / 'tooling/k27/kext'
    layout = root / 'segaddrs.sh' if ref else HERE / 'vma2-segaddrs.sh'
    if ref:
        run(sys.executable, planner, kc, ref[0], '--natives', natives, '--write', layout)
    recipes = root / OBJ
    native = ('bash', HERE / 'native-make.sh')
    make_inputs = (xnu, root, fr, kdk, layout)
    if not all((recipes / path).is_file() for path in (CPP_RECIPE, C_RECIPE)):
        log = root / 'compile-recipes.log'
        with log.open('w') as file:
            subprocess.run([*native, 'recipes', *make_inputs], stdout=file, stderr=file, env=env)
        if not all((recipes / path).is_file() for path in (CPP_RECIPE, C_RECIPE)):
            raise ValueError(f'XNU did not emit both compile recipes, see {log}')
    archives = build_platform(root, recipes, plan, pins, env)
    run(*native, 'link', *make_inputs, env=env)
    kernel = recipes / 'mach.development.bcm2837.unstripped.noctf'
    run(sys.executable, planner, kc, kernel, '--natives', natives, '--check-linked')
    write_json(receipt, {'schema': 1, 'config': context,
                        'source': inputs.read_json(xnu / '.git/piano-source.json'),
                        'kernel': {'path': str(kernel), 'sha256': inputs.sha256(kernel)},
                        'recipes': {'path': str(recipes), 'entries': inputs.snapshot(root, [OBJ.as_posix()], recipes=True)},
                        'platform_archives': archives, 'fakeroot_sha256': fr_digest, 'firehose_sha256': firehose_sha,
                        'layout_sha256': inputs.sha256(layout),
                        **({'layout_json_sha256': inputs.sha256(layout.with_suffix('.json'))} if ref else {})})
    return kernel


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--line', choices=inputs.LINES, default='k27')
    parser.add_argument('--reference', type=Path, help='27.0.1 kernel that sizes the segment layout')
    action = parser.add_mutually_exclusive_group()
    action.add_argument('--kernel-path', action='store_true', help='print the linked kernel path for the selected line and variant')
    action.add_argument('--dry-run', action='store_true', help='print the ordered input plan without writing files')
    action.add_argument('--source-only', action='store_true', help='verify and apply the patch train without building')
    action.add_argument('--hash-tree', type=Path, help='print the content digest of a supplied header or fakeroot tree')
    action.add_argument('--hash-kext-headers', type=Path, help='hash only the four kext header sets')
    action.add_argument('--check-kext-headers', action='store_true', help='verify the explicit native kext header sets')
    action.add_argument('--check-xnu-private-headers', action='store_true', help='verify an explicit private osfmk include tree')
    args = parser.parse_args()
    try:
        if args.hash_tree is not None:
            print(tree_digest(args.hash_tree.resolve(strict=True)))
            return
        if args.hash_kext_headers is not None:
            print(tree_digest(args.hash_kext_headers.resolve(strict=True), KEXT_HEADERS))
            return
        if args.check_kext_headers:
            verify_tree('K27_KEXT_HEADERS', KEXT_HEADERS)
            return
        if args.check_xnu_private_headers:
            verify_tree('K27_XNU_PRIVATE_HEADERS')
            return
        wc = os.environ.get('PIANO_K27_GPU_TIER_WC') == '1'
        options = os.environ.get('PIANO_K27_ARMDT_OPTIONS') == '1'
        variant = 'native' + ('-wc' if wc else '') + ('-options' if options else '')
        default_top = '77' if wc and args.line == 'k27' else '66'
        top = int(os.environ.get('K27_TREE_TOP', default_top))
        if not os.environ.get('K27_BUILD_ROOT'):
            raise ValueError('set K27_BUILD_ROOT to a dedicated build directory')
        root_base = Path(os.environ['K27_BUILD_ROOT']).resolve()
        root = root_base / f'{args.line}-{variant}-{top:04d}'
        if args.kernel_path:
            print(root / OBJ / 'mach.development.bcm2837.unstripped.noctf')
            return
        baseline = input_path('K27_BASELINE_DIR') if os.environ.get('K27_BASELINE_DIR') else None
        pins = inputs.source_pins()
        plan = {'xnu': source.source_pin(pins), 'baseline_commit': inputs.baseline_pin()['upstream_commit'],
                'line': args.line, 'variant': variant, 'base_series_top': top,
                'patches': source.patch_plan(baseline, args.line, variant, top)}
        if args.dry_run:
            print(json.dumps({'root': str(root), **plan}, indent=2))
            return
        reference = args.reference
        if not args.source_only:
            if reference:
                reference = reference.resolve(strict=True)
            elif args.line == 'k273' or wc:
                reference = input_path('K27_REFERENCE_KERNEL')
        mirror = input_path('K27_SOURCE_REPO') if os.environ.get('K27_SOURCE_REPO') else None
        external_dirs = [mirror, baseline]
        external_dirs.extend(Path(os.environ[name]).resolve() for name in
                             ('K27_KDK_HEADERS', 'K27_FAKEROOT', 'K27_PLATFORM_SOURCE_ROOT') if os.environ.get(name))
        if any(path and (root.is_relative_to(path) or path.is_relative_to(root)) for path in external_dirs):
            raise ValueError('the owned build directory and input directories must be disjoint')
        if root.is_symlink():
            raise ValueError(f'{root}: expected an owned build directory')
        root.mkdir(parents=True, exist_ok=True)
        with (root / '.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            xnu = root / 'xnu'
            source.stage(xnu, plan, mirror, baseline)
            print(xnu if args.source_only else build(root, xnu, plan, pins, reference))
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(2, f'k27 kernel: {error}\n')


if __name__ == '__main__':
    main()
