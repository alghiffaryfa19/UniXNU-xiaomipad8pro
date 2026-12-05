#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the board runtime stager without building or mounting a Data image."""
import hashlib
import plistlib
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import stage


ROOT = Path(__file__).resolve().parents[2]
PROFILE = 'macos-27.3-26C5035r'
JOB = 'com.unixnu.piano-data-concurrent'
UNIT = 'piano-data-concurrent'
MANIFEST = ROOT / 'configs/userland.toml'


class BoardRuntime(unittest.TestCase):
    def cli(self, *args):
        return subprocess.run([sys.executable, '-B', str(ROOT / 'tooling/userland/stage.py'), *args, '--plan'],
                              cwd=ROOT, capture_output=True, text=True)

    def test_opt_in_through_stage_command(self):
        result = self.cli('--board-runtime', PROFILE)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f'board runtime profile {PROFILE}\n', result.stdout)
        self.assertIn('launchd environment: PIANO_DC_WAIT\n', result.stdout)
        self.assertIn('piano-wifi-supplicant [on]', result.stdout)
        self.assertIn('piano-mic-probe [on]', result.stdout)

    def test_default_uses_the_existing_manifest(self):
        plain = self.cli()
        explicit = self.cli('--manifest', str(MANIFEST))
        self.assertEqual(plain.returncode, 0, plain.stderr)
        self.assertEqual(explicit.returncode, 0, explicit.stderr)
        self.assertEqual(plain.stdout, explicit.stdout)
        self.assertNotIn('launchd environment:', plain.stdout)

    def test_refuses_unconfigured_os_and_conflicting_manifest(self):
        for args, message in (
                (('--board-runtime', 'ipados'), 'no [payload.runtime] override'),
                (('--board-runtime', PROFILE, '--manifest', str(MANIFEST)), 'not allowed with argument'),
                (('--board-runtime', PROFILE, '--exclude', UNIT), f'expected one standalone Piano job for {JOB}')):
            with self.subTest(args=args):
                result = self.cli(*args)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)

    def test_changes_only_selected_job_and_its_inventory(self):
        manifest, environment = stage.load_board_runtime(ROOT / 'board.toml', PROFILE)
        with tempfile.TemporaryDirectory() as build:
            plan = stage.load_manifest(manifest, off=[UNIT])
            plan['units'] = [u for u in plan['units'] if u['name'] in (UNIT, 'piano-boot-quiet')]
            plain = stage.staging_tree(plan, stage.build_all(plan, Path(build)))
            stage.set_job_environment(plan, environment)
            opted = stage.staging_tree(plan, stage.build_all(plan, Path(build)))
        job_path = f'files/{UNIT}/{JOB}.plist'
        self.assertEqual(plain.keys(), opted.keys())
        self.assertEqual({key for key in plain if plain[key] != opted[key]}, {job_path, 'manifest.tsv', 'SHA256SUMS'})
        job = plistlib.loads(opted[job_path][0])
        self.assertEqual(job['EnvironmentVariables'], {'PIANO_DATA_CONCURRENT_AT_BOOT': '1', 'PIANO_DC_WAIT': '180'})
        self.assertTrue(job['Disabled'])
        self.assertEqual(opted[job_path][1], 0o644)
        digest = hashlib.sha256(opted[job_path][0]).hexdigest().encode()
        self.assertIn(digest, opted['manifest.tsv'][0])
        self.assertIn(digest + b'  ' + job_path.encode(), opted['SHA256SUMS'][0])

    def test_os_can_override_manifest_and_choose_environment(self):
        with tempfile.TemporaryDirectory() as directory:
            board = Path(directory) / 'board.toml'
            board.write_text('''[payload.runtime]
enabled = false
userland_manifest = "base.toml"

[os_overrides.first.payload.runtime]
userland_manifest = "first.toml"

[os_overrides.first.payload.runtime.launchd_job_environment."com.unixnu.test"]
EXAMPLE = "value"

[os_overrides.second.payload.runtime]
''')
            self.assertEqual(stage.load_board_runtime(board, 'first'),
                             (board.parent.resolve() / 'first.toml', {'com.unixnu.test': {'EXAMPLE': 'value'}}))
            self.assertEqual(stage.load_board_runtime(board, 'second'), (board.parent.resolve() / 'base.toml', {}))

    def test_refuses_manifest_escape_and_bad_environment_values(self):
        with tempfile.TemporaryDirectory() as directory:
            board = Path(directory) / 'board.toml'
            for manifest, variables, error in (
                    ('../outside.toml', 'KEY = "text"', 'stay inside the checkout'),
                    ('manifest.toml', 'KEY = 1', 'string values'),
                    ('manifest.toml', '"bad-name" = "text"', 'variable names'),
                    ('manifest.toml', 'KEY = "\\u0000"', 'string values')):
                with self.subTest(manifest=manifest, variables=variables):
                    board.write_text(f'''[payload.runtime]
enabled = false
userland_manifest = "{manifest}"
[os_overrides.first.payload.runtime.launchd_job_environment."com.unixnu.test"]
{variables}
''')
                    with self.assertRaisesRegex(SystemExit, error):
                        stage.load_board_runtime(board, 'first')


if __name__ == '__main__':
    unittest.main()
