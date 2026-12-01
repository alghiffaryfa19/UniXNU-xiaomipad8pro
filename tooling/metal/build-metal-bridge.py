#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build a path-remapped arm64e static bridge from a trusted input manifest."""
import argparse
import hashlib
import importlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'kernel'))
kernel = importlib.import_module('build-kernel')
inputs = kernel.inputs
LEGACY_TRANSLATOR = '720ef1ce9ae2a2068999a8675717418b9416283e'
RELEASE_TRANSLATOR = '624bab3918de5b978e1101517abca2b4fa426565'
TARGET = 'arm64e-apple-darwin'


def verified_inputs(manifest):
    data = inputs.read_json(manifest)
    if data['schema'] != 1 or data['translator_commit'] not in (LEGACY_TRANSLATOR, RELEASE_TRANSLATOR):
        raise ValueError('unsupported bridge input schema or translator commit')
    if not re.fullmatch(r'nightly-\d{4}-\d{2}-\d{2}', data['rust_toolchain']):
        raise ValueError('rust_toolchain must name a dated Rust nightly')
    paths = {}
    for name in ('translator', 'native_metal', 'target_spec', 'cargo_lock'):
        entry = data[name]
        path = (manifest.parent / entry['path']).resolve(strict=True)
        if name in ('translator', 'native_metal'):
            if kernel.tree_digest(path) != entry['sha256']:
                raise ValueError(f'{name} tree SHA-256 mismatch')
        else:
            inputs.check_file(path, entry['sha256'])
        paths[name] = path
    target = inputs.read_json(paths['target_spec'])
    if (target.get('llvm-target'), target.get('abi'), target.get('llvm-abiname')) != ('arm64e-apple-macosx', 'pauthtest', 'pauthtest'):
        raise ValueError('expected the arm64e macOS pauthtest target specification')
    patches = data['patches']
    if not patches:
        raise ValueError('expected the ordered bridge patch series')
    runtime = hashlib.sha256(f"{data['translator_commit']}\n".encode())
    for entry in patches:
        path = (manifest.parent / entry['path']).resolve(strict=True)
        patch = path.read_bytes()
        if hashlib.sha256(patch).hexdigest() != entry['sha256']:
            raise ValueError(f'{path.name}: bridge patch SHA-256 mismatch')
        runtime.update(patch)
    return paths, data['rust_toolchain'], runtime.hexdigest()[:32], data['translator_commit']


def tool(*args):
    return subprocess.check_output(args, text=True).strip()


def build(paths, toolchain, runtime_id, translator_commit, output):
    adapter = paths['native_metal']
    source = paths['translator']
    sdk = tool('xcrun', '--sdk', 'macosx', '--show-sdk-path')
    clang, clangxx, ar = [tool('xcrun', '--sdk', 'macosx', '--find', name) for name in ('clang', 'clang++', 'ar')]
    llvm_as = os.environ.get('LLVM_AS') or tool('xcrun', '--find', 'llvm-as')
    sysroot = tool('rustc', '+' + toolchain, '--print', 'sysroot')
    cargo_home = Path(os.environ.get('CARGO_HOME', Path.home() / '.cargo')).resolve()
    if any(output.is_relative_to(path) for path in (source, adapter)):
        raise ValueError('the bridge output must be outside the verified source directories')
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.bridge-', dir=output.parent) as temp:
        work = Path(temp)
        fixtures = source / 'crates/metal2vulkan-validation/fixtures/public'
        air_inputs = {
            'NMB_FIXTURE_AIR': fixtures / 'examples/runtime_examples.ll',
            'NMB_FC_AIR': fixtures / 'kernel_function_constant_gate_fold.ll',
            'NMB_SCANOUT_AIR': adapter / 'shaders/scanout_convert.ll',
        }
        env = dict(os.environ)
        for name, path in air_inputs.items():
            air = work / (path.stem + '.air')
            if translator_commit == RELEASE_TRANSLATOR:
                # Preserve the release AIR module identifier regardless of checkout location.
                with path.open('rb') as fixture:
                    subprocess.run([llvm_as, '-o', air, '-'], stdin=fixture, check=True)
            else:
                subprocess.run([llvm_as, '-o', air, path], check=True)
            env[name] = str(air)
        target_spec = work / (TARGET + '.json')
        target_spec.write_bytes(paths['target_spec'].read_bytes())
        (work / 'Cargo.lock').write_bytes(paths['cargo_lock'].read_bytes())
        manifest = work / 'Cargo.toml'
        manifest.write_text(f"""[package]
name = "native-metal-bridge"
version = "0.1.0"
edition = "2024"
[workspace]
[lib]
crate-type = ["staticlib"]
path = {json.dumps(str(adapter / 'bridge/NativeMetalBridge.rs'))}
[dependencies]
metal2vulkan = {{ path = {json.dumps(str(source / 'crates/metal2vulkan'))}, features = ["ash"] }}
metal2vulkan-runtime = {{ path = {json.dumps(str(source / 'crates/metal2vulkan-runtime'))} }}
libc = "0.2"
[profile.release]
panic = "unwind"
lto = "fat"
codegen-units = 1
""")
        remaps = ((source, '/bridge-sources/translator'), (adapter, '/bridge-sources/adapter'),
                  (work, '/bridge-sources/build'), (cargo_home, '/bridge-sources/cargo'),
                  (sysroot, '/bridge-sources/rust'))
        rustflags = ['-Zpointer-authentication=-init-fini', *(f'--remap-path-prefix={path}={label}' for path, label in remaps)]
        key = TARGET.replace('-', '_')
        cflags = ['-target', 'arm64e-apple-macos14.0', '-isysroot', sdk,
                  *(f'-ffile-prefix-map={path}={label}' for path, label in remaps)]
        env.update(NMB_RUNTIME_ID=runtime_id, CARGO_ENCODED_RUSTFLAGS='\x1f'.join(rustflags),
                   SDKROOT=sdk, MACOSX_DEPLOYMENT_TARGET='14.0', CRATE_CC_NO_DEFAULTS='1',
                   CC_SHELL_ESCAPED_FLAGS='1', **{f'CC_{key}': clang, f'CXX_{key}': clangxx, f'AR_{key}': ar,
                                                f'CFLAGS_{key}': shlex.join(cflags),
                                                f'CXXFLAGS_{key}': shlex.join(cflags)})
        subprocess.run(['cargo', '+' + toolchain, 'build', '--locked', '--release', '-Zbuild-std=std,panic_unwind',
                        '-Zjson-target-spec', '--manifest-path', manifest, '--target', target_spec,
                        '--target-dir', work / 'target'], env=env, check=True)
        archive = work / 'target' / TARGET / 'release/libnative_metal_bridge.a'
        digest = inputs.sha256(archive)
        archive.replace(output)
    print(f'PIANO_METAL_BRIDGE_SHA256={digest}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('manifest', type=Path)
    parser.add_argument('output', type=Path, nargs='?')
    parser.add_argument('--check-inputs', action='store_true', help='verify the manifest files without compiling')
    args = parser.parse_args()
    if args.check_inputs == bool(args.output):
        parser.error('specify either --check-inputs or an output archive path')
    try:
        paths, toolchain, runtime_id, translator_commit = verified_inputs(args.manifest.resolve(strict=True))
        if args.check_inputs:
            print(f'Metal bridge inputs verified. Runtime ID {runtime_id}')
        else:
            build(paths, toolchain, runtime_id, translator_commit, args.output.resolve())
    except (OSError, ValueError, TypeError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'Metal bridge: {error}\n')


if __name__ == '__main__':
    main()
