#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Audit tracked launch jobs and exercise the LT-D3 layer rewrite on the host."""

import os
import plistlib
import subprocess
import unittest
from collections import defaultdict
from pathlib import Path, PurePosixPath
from types import SimpleNamespace
from unittest.mock import patch

import stage

ROOT = Path(__file__).resolve().parents[2]
LAUNCH_DIRS = {'LaunchAgents', 'LaunchDaemons'}
BTM_WRAPPER = ['/bin/sh', '-c', 'exec "$0" "$@"']
CORE_IMAGE = '/usr/local/bin/piano-coreimage-compat'
COMPAT = 'com.unixnu.piano-coreimage-compat'
RESTORE = 'com.unixnu.piano-coreimage-restore'
# BTM1 analysis: the default-off apply agent and active restore agent share
# one helper. This exception is for exactly these two labels and operations.
CORE_IMAGE_PAIR = {(CORE_IMAGE, COMPAT, ('--apply',)), (CORE_IMAGE, RESTORE, ('--remove',))}


def checked_job(path, job):
    label = job.get('Label')
    if not isinstance(label, str) or not label.strip() or label != path.stem:
        raise ValueError(f'{path}: Label {label!r} must match the filename')
    argv = job.get('ProgramArguments', [])
    if not isinstance(argv, list) or any(not isinstance(arg, str) for arg in argv):
        raise ValueError(f'{path}: ProgramArguments must be an array of strings')
    if job.get('BundleProgram') == 'Contents/MacOS/PianoSnap' and argv == ['PianoSnap']:
        return stage.MONITOR_SNAP, [stage.MONITOR_SNAP]
    if 'BundleProgram' in job:
        if job['BundleProgram'] != 'Contents/MacOS/PianoMonitor' or argv[:2] != ['PianoMonitor', '--run-agent']:
            raise ValueError(f'{path}: invalid bundled launcher')
        argv = argv[2:]
    program = job.get('Program', argv[0] if argv else None)
    if not isinstance(program, str) or not program.startswith('/'):
        raise ValueError(f'{path}: expected an absolute Program or ProgramArguments[0]')
    return program, argv


def helper(path, job):
    program, argv = checked_job(path, job)
    if program == stage.MONITOR_JOB:
        if len(argv) < 3 or argv[0] != 'PianoJob' or job.get('AssociatedBundleIdentifiers') != [stage.MONITOR_ID]:
            raise ValueError(f'{path}: invalid PianoJob delegation')
        program, argv = argv[1], argv[2:]
    args = argv[1:]
    if program == '/bin/sh':
        args = argv[3:] if argv[:3] == BTM_WRAPPER else args
        if not args or not args[0].startswith('/'):
            raise ValueError(f'{path}: expected the LT-D3 wrapper or /bin/sh SCRIPT')
        program, *args = args
    return program, tuple(args)


def check_duplicates(jobs):
    labels, helpers = defaultdict(list), defaultdict(list)
    for path, job in jobs.items():
        program, args = helper(path, job)
        labels[job['Label']].append(path)
        if job.get('LimitLoadToSessionType') == 'LoginWindow' and job['Label'].endswith('-loginwindow'):
            continue  # Separate pre-login domain; it must use the same implementation.
        helpers[PurePosixPath(program).name].append((program, job['Label'], args))
    for label, paths in labels.items():
        if len(paths) > 1:
            raise ValueError(f'duplicate Label {label}: {", ".join(map(str, paths))}')
    for name, attributions in helpers.items():
        if len(attributions) > 1 and set(attributions) != CORE_IMAGE_PAIR:
            raise ValueError(f'duplicate helper attribution for {name}: {attributions}')


class ManifestAudit(unittest.TestCase):
    def test_tracked_sources_and_staged_manifests(self):
        tracked = subprocess.check_output(
            ['git', '-C', str(ROOT), 'ls-files', '-z', '--', 'tooling/', 'package/', 'configs/']
        )
        paths = [Path(os.fsdecode(name)) for name in tracked.split(b'\0') if name]
        jobs, plist_bytes = {}, {}
        for path in paths:
            if path.suffix != '.plist':
                continue
            with self.subTest(plist=path):
                file = ROOT / path
                self.assertEqual(file.resolve(), file, 'expected a regular tracked plist')
                data = file.read_bytes()
                plist = plistlib.loads(data)
                if ((isinstance(plist, dict) and 'Label' in plist)
                        or path.name.startswith('com.unixnu.piano') or LAUNCH_DIRS.intersection(path.parts)):
                    self.assertIsInstance(plist, dict, str(path))
                    jobs[path] = plist
                    plist_bytes[path] = data
        # The independent rotation development kit can still target a pre-SM install.
        standalone = Path('package/PianoAuto/daemon/com.unixnu.piano-rotated.plist')
        aqua = Path('tooling/native/piano-monitor-app/LaunchAgents') / standalone.name
        self.assertEqual(helper(standalone, jobs[standalone]), helper(aqua, jobs[aqua]))
        check_duplicates({p: j for p, j in jobs.items() if p != standalone})

        # Bluetooth ships as a pinned, opt-in runtime outside the TOML plans.
        bluetooth = Path('tooling/native/piano-bluetooth/com.unixnu.piano-bluetooth-path1.plist')
        self.assertEqual(checked_job(bluetooth, jobs[bluetooth])[0], '/usr/local/libexec/piano-bluetooth-start')

        manifests = [path for path in paths if path.match('userland*.toml')]
        self.assertIn(Path('configs/userland.toml'), manifests)
        self.assertIn(Path('configs/userland-none.toml'), manifests)
        for manifest in manifests:
            with self.subTest(manifest=manifest):
                file = ROOT / manifest
                self.assertEqual(file.resolve(), file, 'expected a regular tracked manifest')
                self.check_layer(stage.load_manifest(file), jobs, plist_bytes)

    def check_layer(self, plan, jobs, plist_bytes):
        sources, expected = {}, {}
        dests = {f['dest'] for unit in plan['units'] if not unit['planned'] for f in unit['files']}
        for unit in plan['units']:
            for f in unit['files']:
                if f['kind'] == 'file' and not stage.BUNDLED_AGENT.fullmatch(f['dest']):
                    continue
                dest = PurePosixPath(f['dest'])
                self.assertEqual(f['build'], 'copy', str(dest))
                source = Path(f['sources'][0])
                self.assertIn(source, jobs, f'{dest} needs a tracked job plist')
                job = jobs[source].copy()
                program, argv = checked_job(dest, job)
                if unit['planned']:
                    continue
                sources[f['dest']] = source
                if program in ('/bin/sh', '/bin/bash') and len(argv) > 1 and argv[1] in dests:
                    job['ProgramArguments'] = argv[1:]
                if job['Label'] in (COMPAT, RESTORE):
                    self.assertEqual(unit['default_on'], job['Label'] == RESTORE, str(dest))
                if not unit['on'] and f['kind'] != 'file':
                    job['Disabled'] = True
                if f['kind'] != 'file' and stage.MONITOR_JOB in dests:
                    self.assertNotIn('Program', job)
                    argv = job['ProgramArguments']
                    job.update(Program=stage.MONITOR_JOB, ProgramArguments=['PianoJob', argv[0], *argv],
                               AssociatedBundleIdentifiers=[stage.MONITOR_ID])
                expected[dest] = job

        def read_fixture(f, _build_dir):
            # Use exact tracked plist bytes. Other payloads only need a stand-in
            # for the native header and CDHash checks in build_all.
            if f['dest'] in sources:
                data = plist_bytes[sources[f['dest']]]
            elif f['build'] == 'copy':
                data = (ROOT / f['sources'][0]).read_bytes()
            else:
                data = b'\xcf\xfa\xed\xfe'
            return SimpleNamespace(read_bytes=lambda: data)

        with patch.object(stage, 'build_file', side_effect=read_fixture), patch.object(stage, 'soft_metal') as native:
            native.return_value.cdhash.return_value = bytes(20)
            built = stage.build_all(plan, None)
        staged = {PurePosixPath(f['dest']): plistlib.loads(data) for f, data in built if f['kind'] != 'file' or stage.BUNDLED_AGENT.fullmatch(f['dest'])}
        self.assertEqual(staged.keys(), expected.keys())
        for dest, job in staged.items():
            self.assertEqual(job, expected[dest], str(dest))
        check_duplicates(staged)

    def test_duplicate_guard(self):
        def job(label, argv, directory=''):
            return PurePosixPath(directory, label + '.plist'), {'Label': label, 'ProgramArguments': argv}

        pair = dict([job(COMPAT, [CORE_IMAGE, '--apply']), job(RESTORE, BTM_WRAPPER + [CORE_IMAGE, '--remove'])])
        check_duplicates(pair)
        with self.assertRaisesRegex(ValueError, 'duplicate Label'):
            check_duplicates(dict([*pair.items(), job(COMPAT, [CORE_IMAGE, '--apply'], 'other')]))
        with self.assertRaisesRegex(ValueError, 'duplicate helper attribution'):
            check_duplicates(dict([*pair.items(), job('com.unixnu.piano-coreimage-third', [CORE_IMAGE])]))
        with self.assertRaisesRegex(ValueError, 'duplicate helper attribution'):
            check_duplicates(dict([job(COMPAT, [CORE_IMAGE, '--apply']), job(RESTORE, [CORE_IMAGE, '--apply'])]))
        with self.assertRaisesRegex(ValueError, 'duplicate helper attribution'):
            check_duplicates(dict([job('com.unixnu.piano-a', ['/bin/sh', '/usr/local/bin/piano-helper']),
                                   job('com.unixnu.piano-b', ['/usr/local/libexec/piano-helper'])]))


if __name__ == '__main__':
    unittest.main()
