#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the native image script's descriptor handoff with a stub kernel tree."""
import hashlib
import importlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent


class ImageBuildTests(unittest.TestCase):
    def test_usb_host_resource_gates(self):
        checker = importlib.import_module('check-usbhost-stack')
        family = 'com.apple.iokit.IOUSBHostFamily'
        storage = 'com.apple.iokit.IOUSBMassStorageDriver'
        gated = {'IOProviderClass': 'IOResources', 'IOResourceMatch': 'PianoUsbHostStack'}
        entries = {
            family: {'IOKitPersonalities': {'AppleUSBHostResources': gated,
                                          'AppleUSBHostResourcesTypeC': gated}},
            storage: {'IOKitPersonalities': {'IOUSBMassStorageResource': gated}},
        }
        self.assertEqual(checker.check_resource_gates(entries), [])

        for bundle, entry in entries.items():
            for name in tuple(entry['IOKitPersonalities']):
                with self.subTest(bundle=bundle, personality=name):
                    entry['IOKitPersonalities'][name] = dict(gated, IOResourceMatch='IOKit')
                    self.assertIn(name, checker.check_resource_gates(entries)[0])
                    del entry['IOKitPersonalities'][name]
                    self.assertIn(name, checker.check_resource_gates(entries)[0])
                    entry['IOKitPersonalities'][name] = gated

    def test_descriptor_paths_and_order(self):
        with tempfile.TemporaryDirectory(prefix='native-image-') as temp:
            repo = Path(temp, 'worktree # & with spaces')
            k27 = repo / 'tooling/k27'
            kexts = k27 / 'kext'
            kexts.mkdir(parents=True)
            for name in ('build-native-image.sh', 'k27-tree.sh', 'kext-inputs.sh'):
                shutil.copyfile(HERE / name, k27 / name)
            names = ('PianoPower', 'PianoKeyboard')
            for name, builder in zip(names, ('build-native-piano-power.sh', 'build-native-piano-keyboard.sh')):
                (kexts / f'{name}.json').write_text(json.dumps({
                    'bundle': f'com.unixnu.driver.{name}', 'objects': '@OUT@/native-kexts/objects.json',
                }))
                (k27 / builder).write_text('#!/bin/bash\nexit 0\n')
                (k27 / builder).chmod(0o755)
            kc = repo / 'tooling/kc/build-kc-k27.sh'
            kc.parent.mkdir()
            shutil.copyfile(HERE.parent / 'kc' / kc.name, kc)
            for helper in ('check-kc-output.py', 'kc-inputs.sh', 'kc-keep.txt'):
                shutil.copyfile(HERE.parent / 'kc' / helper, kc.with_name(helper))
            (kc.parent / 'kc_layout.py').write_text('print("owned layout ran")\n')
            kc.chmod(0o755)
            shutil.copyfile(HERE / 'check-native-kexts.py', k27 / 'check-native-kexts.py')
            (k27 / 'check-kext-sysctls.py').touch()
            (k27 / 'check-args-defaults.py').touch()   # governed-args gate: the real checker runs against the real checkout in CI.
            (k27 / 'normalize-bluetooth-codeless.py').write_text('import sys\nfrom pathlib import Path\nPath(sys.argv[2]).touch()\n')
            (k27 / 'kc-space.py').touch()
            (repo / 'k27').mkdir()
            (repo / 'k27/kc27-layout.py').touch()
            (repo / 'scripts').mkdir()
            source = repo / 'scripts/kc-build.py'
            source.write_text('import plistlib\nplistlib.dumps(plist, fmt=plistlib.FMT_XML)\n')
            shutil.copyfile(HERE.parent / 'kc/tests/kc_fixture.py', repo / 'k27/kc_fixture.py')
            stub = kc.with_name('kc-build.py')
            stub.write_text(
                'import json, sys\nfrom pathlib import Path\n'
                'sys.path.insert(0, str(Path.cwd() / "k27"))\n'
                'from kc_fixture import kc_bytes, prelink_plist\n'
                'paths = sys.argv[sys.argv.index("--native") + 1:]\n'
                'Path("descriptors").write_text(json.dumps(paths))\n'
                'bundles = [json.loads(Path(path).read_text())["bundle"] for path in paths]\n'
                'Path(sys.argv[3]).write_bytes(kc_bytes(prelink_plist(*bundles)))\n'
                'print("wrote KC")\n')
            (repo / 'configs').mkdir()
            (repo / 'configs/kc-keep.txt').touch()
            shutil.copyfile(stub, repo / 'k27/kc-build27-piano.py')
            (repo / 'out/kc').mkdir(parents=True)
            (repo / 'out/kc/kc27.bin').touch()
            kernel = repo / 'linked kernel'
            kernel.touch()
            config = repo / 'list with spaces.txt'
            config.write_text('PianoPower # first\n\nPianoKeyboard\n')
            extra = repo / 'extra descriptor'
            extra.mkdir()
            (extra / 'PianoPower.json').touch()
            (extra / 'Other.json').write_text('{"bundle": "com.unixnu.driver.Other"}\n')

            tools = Path(temp, 'bin')
            tools.mkdir()
            (tools / 'python3').symlink_to(sys.executable)
            env = {key: value for key, value in os.environ.items()
                   if not key.startswith(('PIANO_', 'K27_', 'KC_'))}
            env['PATH'] = os.pathsep.join((str(tools), env['PATH']))
            # PIANO_USBHOST_A2 defaults to 1 since Round 2 (the A2 stack adds PianoUsbHostStackA2 and PianoXhciHost to
            # the list). This fixture fakes two kexts only; pin the flag off so the descriptor handoff is exercised
            # on the list as the config file gives it, not on a stack the fake worktree has no builder or descriptor for.
            env.update(PIANO_K27_TREE=str(repo), PIANO_KEXT_LIST=str(config), PIANO_KC_ONLY='1', K27_KERNEL=str(kernel),
                       LLVM_NM='/usr/bin/true', PIANO_USBHOST_A2='0',
                       PIANO_EXTRA_KEXTS='extra descriptor/PianoPower.json')
            cmd = ['bash', str(k27 / 'build-native-image.sh')]
            for value, expected_extra in ((env['PIANO_EXTRA_KEXTS'], []),
                                          ('extra descriptor/Other.json', [str(extra / 'Other.json')])):
                with self.subTest(value=value):
                    result = subprocess.run(cmd, cwd=temp, env=dict(env, PIANO_EXTRA_KEXTS=value), capture_output=True,
                                            text=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    output = repo / 'out/k27/kext'
                    expected = [str(output / f'{name}.json') for name in names] + expected_extra
                    got = json.loads((repo / 'descriptors').read_text())
                    self.assertEqual(got, expected)
                    self.assertEqual(json.loads((output / 'PianoPower.json').read_text())['objects'],
                                     str(repo / 'out/native-kexts/objects.json'))

            shutil.copyfile(HERE / 'kext/PianoFairPlayStack.json', kexts / 'PianoFairPlayStack.json')
            for flag in ('0', '1'):
                with self.subTest(fairplay_stack=flag):
                    result = subprocess.run(cmd, cwd=temp, env=dict(env, PIANO_FAIRPLAY_STACK=flag), capture_output=True,
                                            text=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    output = repo / 'out/k27/kext'
                    expected = [str(output / f'{name}.json') for name in names]
                    if flag == '1':
                        expected.append(str(output / 'PianoFairPlayStack.json'))
                    got = json.loads((repo / 'descriptors').read_text())
                    self.assertEqual(got, expected)

            # The default path uses the owned layout and linker with a
            # drifted legacy builder present. An explicit override preflights it.
            (repo / 'descriptors').unlink()
            source.write_text(source.read_text().replace('FMT_XML', 'FMT_BINARY'))
            result = subprocess.run(cmd, cwd=temp, env=env, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('owned layout ran', (repo / 'out/k27/build-kc.log').read_text())
            (repo / 'descriptors').unlink()
            legacy = dict(env, KC_BUILDER='k27/kc-build27-piano.py')
            result = subprocess.run(cmd, cwd=temp, env=legacy, capture_output=True, text=True, timeout=30)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('requires FMT_XML', (repo / 'out/k27/build-kc.log').read_text())
            self.assertFalse((repo / 'descriptors').exists())
            source.write_text(source.read_text().replace('FMT_BINARY', 'FMT_XML'))
            result = subprocess.run(cmd, cwd=temp, env=legacy, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertNotIn('owned layout ran', (repo / 'out/k27/build-kc.log').read_text())
            self.assertFalse((repo / 'out/k27/kc-k27-native.bin.input.bin').exists())

            # Validate the final artifact even when a compactor reports success.
            compactor = repo / 'tooling/k273/compact-kc-linkedit.py'
            compactor.parent.mkdir()
            compactor.write_text('import sys\nfrom pathlib import Path\n'
                                 'data = Path(sys.argv[1]).read_bytes().replace(b"<?xml ", b"broken", 1)\n'
                                 'Path(sys.argv[2]).write_bytes(data)\n')
            result = subprocess.run(cmd, cwd=temp, env=dict(env, KC_COMPACT_LINKEDIT='1'),
                                    capture_output=True, text=True, timeout=30)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('expected an XML plist', (repo / 'out/k27/build-kc.log').read_text())
            self.assertFalse((repo / 'out/k27/kc-k27-native.bin').exists())

            # The 27.3 handoff accepts an alternate path only for the pinned bytes.
            verifier = repo / 'tooling/repro/k27-inputs.py'
            verifier.parent.mkdir()
            shutil.copyfile(HERE.parent / 'repro' / verifier.name, verifier)
            base = repo / 'other mac17j location.bin'
            data = b'synthetic mac17j input'
            base.write_bytes(data)
            vma2 = repo / 'vma2.bin'
            vma2.write_bytes(b'synthetic vma2 input')
            pin = lambda contents: {'size': len(contents), 'sha256': hashlib.sha256(contents).hexdigest()}
            verifier.with_name('pins.json').write_text(json.dumps({
                'kernelcache': pin(data), 'k27': {'kernelcache': pin(vma2.read_bytes())},
            }))
            standalone = {key: value for key, value in env.items() if key != 'PIANO_K27_TREE'}
            standalone.update(HOME=temp, K27_RECIPE_DIR=str(kernel.parent), K27_KC=str(vma2),
                              K273_KC=str(base), IOMFB_ABI_REFERENCE_KC=str(vma2))
            # A stale implicit config must not affect either standalone line.
            local_config = Path(temp, '.config/piano/env')
            local_config.parent.mkdir(parents=True)
            local_config.write_text('PIANO_K27_TREE=/missing\n')
            for line in ('k27', 'k273'):
                result = subprocess.run(cmd, cwd=temp, env=dict(standalone, KC_LINE=line),
                                        capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn('owned layout ran', (repo / 'out/k27/build-kc.log').read_text())
            shutil.copyfile(repo / 'k27/kc-build27-piano.py', repo / 'k27/kc-build273-piano.py')
            k273_env = dict(env, KC_LINE='k273', KC_BASE=base.name)
            result = subprocess.run(cmd, cwd=temp, env=k273_env, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(json.loads((repo / 'descriptors').read_text()),
                             [str(output / f'{name}.json') for name in names])
            # A direct link with explicit inputs needs neither tree nor legacy tools.
            direct_env = {key: value for key, value in k273_env.items() if key != 'PIANO_K27_TREE'}
            direct_env['HOME'] = temp
            direct_env['KC_BASE'] = str(base)
            direct = ['bash', str(kc), str(kernel), str(repo / 'direct.bin'), str(output / 'PianoPower.json')]
            result = subprocess.run(direct, cwd=repo, env=direct_env, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

            compactor.write_text(
                'import plistlib, sys\nfrom pathlib import Path\n'
                'sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "k27"))\n'
                'from kc_fixture import PAGE, kc_bytes\n'
                'xml = Path(sys.argv[1]).read_bytes()[PAGE:].rstrip(b"\\0")\n'
                'Path(sys.argv[2]).write_bytes(kc_bytes(plistlib.dumps(plistlib.loads(xml), fmt=plistlib.FMT_BINARY)))\n')
            result = subprocess.run(cmd, cwd=temp, env=dict(k273_env, KC_COMPACT_LINKEDIT='1'),
                                    capture_output=True, text=True, timeout=30)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('binary plist (bplist00)', (repo / 'out/k27/build-kc.log').read_text())
            self.assertFalse((repo / 'out/k27/kc-k27-native.bin').exists())

            # Refuse the override before either the image entry point or the
            # direct KC entry point can run layout or invoke the linker.
            (repo / 'descriptors').unlink()
            base.write_bytes(data[:-1] + b'X')
            legacy_k273 = dict(env, KC_BUILDER='k27/kc-build273-piano.py', KC_BASE=base.name)
            for build_env in (k273_env, legacy_k273):
                for command in (cmd, direct):
                    result = subprocess.run(command, cwd=repo, env=build_env, capture_output=True, text=True, timeout=30)
                    self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                    self.assertIn('k273 Apple KC:', result.stderr)
                    self.assertFalse((repo / 'descriptors').exists())


if __name__ == '__main__':
    unittest.main()
