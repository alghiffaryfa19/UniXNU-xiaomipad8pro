#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise preparation of a mixed legacy and bundled release on the host."""
import plistlib
from pathlib import Path
import subprocess
import tempfile
import unittest

from prepare import prepare, stage


class PrepareOverlay(unittest.TestCase):
    def test_mixed_release_becomes_a_complete_login_layer(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.check_overlay(Path(tmp))

    def check_overlay(self, tmp):
        monitor = stage.D / 'tooling/native/piano-monitor-app'
        subprocess.run(['bash', monitor / 'build-app.sh', tmp], check=True, capture_output=True)
        staged = []

        def add(dest, data, mode='0644'):
            staged.append((dict(unit='pad-install', dest=dest, name=Path(dest).name, kind='file', label='-',
                                staged='files/pad-install' + dest, mode=mode, owner='root:wheel',
                                on=True, sha256=stage.sha(data)), data))

        app = tmp / 'PianoMonitor.app'
        for path in sorted(app.rglob('*')):
            if path.is_file():
                add('/Applications/' + path.relative_to(tmp).as_posix(), path.read_bytes(),
                    mode='0755' if path.parent.name == 'MacOS' else '0644')
        # A partial loose layer plus the complete generic app was a released layout.
        coreimage = 'com.unixnu.piano-coreimage-compat'
        legacy = f'/Library/LaunchAgents/{coreimage}.plist'
        add(legacy, plistlib.dumps({'Label': coreimage, 'Disabled': True,
                                   'ProgramArguments': ['/bin/sh', '/usr/local/bin/piano-coreimage-compat']}))
        daemon = '/Library/LaunchDaemons/com.unixnu.piano-fixture.plist'
        helper = '/usr/local/libexec/piano-fixture'
        add(helper, b'#!/bin/sh\nexit 0\n', mode='0755')
        add(daemon, plistlib.dumps({'Label': 'com.unixnu.piano-fixture', 'ProgramArguments': ['/bin/sh', helper]}))
        before = tmp / 'before'
        stage.sync_tree(before, stage.staging_tree({}, staged))

        prepare(before, tmp / 'prepared', None)
        rows, files = stage.read_staging(tmp / 'prepared/staging')
        by_dest = {r[8]: r for r in rows}
        self.assertNotIn(legacy, by_dest)
        self.assertEqual(by_dest[stage.AGENT_DIR + coreimage + '.plist'][2], '0')
        self.assertEqual(sum(r[2] == '1' for r in rows if stage.BUNDLED_AGENT.fullmatch(r[8])), 9)
        self.assertEqual(files[by_dest[stage.MONITOR][7]], (app / 'Contents/MacOS/PianoMonitor').read_bytes())
        self.assertEqual(by_dest['/Library/LaunchDaemons/com.unixnu.piano-first-login.plist'][1:3], ['daemon', '1'])
        self.assertEqual(by_dest[daemon][1], 'daemon')
        job = plistlib.loads(files[by_dest[daemon][7]])
        self.assertEqual(job['Program'], stage.MONITOR_JOB)
        self.assertEqual(job['ProgramArguments'], ['PianoJob', helper, helper])
        for name in ('osk-watch', 'rotated'):
            row = by_dest[f'/Library/LaunchAgents/com.unixnu.piano-{name}-loginwindow.plist']
            self.assertEqual(row[1:3], ['agent', '1'])
            job = plistlib.loads(files[row[7]])
            self.assertEqual(job['AssociatedBundleIdentifiers'], ['com.unixnu.piano-monitor'])
            self.assertEqual(job['Program'], stage.MONITOR_JOB)
            self.assertTrue(job['ProgramArguments'][1].startswith('/usr/local/libexec/piano-'))


if __name__ == '__main__':
    unittest.main()
