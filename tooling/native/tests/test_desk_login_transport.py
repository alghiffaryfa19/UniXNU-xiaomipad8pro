#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""desk-login.sh --device / --ssh: the chosen tablet's HID port and the caller's own SSH transport.

Install run 20261207-111836-pad1 stopped at the login window although it had --login-secret and --input-device: the
script's session read went through /tmp/tssh (the default tablet) and its HID commands reached piano-input.py without
--device, so it typed nothing while the chosen tablet waited. Now the caller names both: every HID command carries
--device, and the remote read is the last argument of --ssh 'CMD'. The real script runs unmodified; only the commands it
finds on PATH are fakes (the camera's timeout is the script's own).
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

W = Path(__file__).resolve().parents[3]
DEVICE = '/dev/cu.fixture-input'
SSH = 'sshto -i fixture-key -o BatchMode=yes leo@tablet.test'
SECRET_TEXT = 'fixture-only'

# The session read as the script sends it, the last argument of every ssh call: each field of the state line comes from it.
REMOTE = (r'''printf 'C=%s ' "$(/usr/bin/stat -f %u /dev/console)"; r=$(/usr/sbin/ioreg -n Root -d1 -w0); '''
          r'''case "$r" in *IOConsoleUsers*) printf 'U=1 ';; *) printf 'U=0 ';; esac; '''
          r'''case "$r" in *'"CGSSessionScreenIsLocked"=Yes'*) printf 'L=1 ';; *) printf 'L=0 ';; esac; '''
          r'''printf 'S=%s ' "$(/usr/bin/pgrep -x SecurityAgent | /usr/bin/wc -l | /usr/bin/tr -d ' ')"; '''
          r'''printf 'F='; /usr/bin/pgrep -u 501 -x Finder | /usr/bin/tr '\n' ','; echo''')

# hid: piano-input.py's stand-in. Every call is traced with its full argument list; the password must arrive on stdin.
HID = """echo "hid $*" >> "$TRACE"
[ "$1" != --device ] || shift 2
[ "$MODE" != nokey ] || [ "$1" != key ] || exit 1
case "$1" in
  status) exit 0 ;;
  type) text=$(cat); [ "$text" = fixture-only ] || exit 9
        [ "$MODE" != echoerr ] || printf '%s\\n' "$text" >&2 ;;
esac
"""
# sshto: the caller's transport. Its last argument is the remote read; the state follows the password count so far.
SSHTO = """echo ssh >> "$TRACE"; printf '%s\\n' "$@" >> "$TRACE"
[ "$MODE" != nossh ] || exit 255
n=$(grep -c '^hid .*type --stdin --enter$' "$TRACE" 2>/dev/null || :); n=${n:-0}
case "$MODE:$n" in already:*|echoerr:[12]|ready:[12]) echo 'C=501 U=1 L=0 S=0 F=81,';; *) echo 'C=0 U=1 L=0 S=1 F=';; esac
"""
TOOLS = {
    'hid': HID, 'sshto': SSHTO,
    'date': 'cat "$STATE/clock"\n',
    # Whole seconds before arithmetic; the polling loops advance a fake clock instead of waiting.
    'sleep': """seconds=${1%%.*}
echo $(( $(cat "$STATE/clock") + 3 * ${seconds:-0} + 1 )) > "$STATE/clock"
""",
    'touch': """epoch=$(cat "$STATE/clock")
/usr/bin/touch -t "$(/bin/date -r "$epoch" +%Y%m%d%H%M.%S)" "$@"
""",
    'imagesnap': """for photo in "$@"; do :; done
echo "camera ${photo##*/}" >> "$TRACE"
echo image > "$photo"
sleep 0.1 || exit 1
epoch=$(cat "$STATE/clock")
/usr/bin/touch -t "$(/bin/date -r "$epoch" +%Y%m%d%H%M.%S)" "$photo"
""",
    'ffmpeg': """echo "lavfi.signalstats.YAVG=130"
""",
}


class TransportTests(unittest.TestCase):
    def run_case(self, mode, *extra, device=DEVICE, ssh=SSH, env_extra=None, expect=0):
        """Runs the real script once. env_extra: environment additions, or a callable given the fixture folder (its
        files are gone once this returns: what a test needs of them is snapshotted in self.files)."""
        out = W / 'out'
        out.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=out) as directory:
            p = Path(directory)
            # Under the repository's out/: the one place besides private/ where the script accepts a secret from.
            secret = p / f'{mode}.secret'
            secret.write_text(SECRET_TEXT + '\n')
            (p / 'clock').write_text('1700000000\n')
            trace = p / 'trace'
            for name, body in TOOLS.items():
                tool = p / name
                tool.write_text('#!/bin/sh\n' + body)
                tool.chmod(0o700)
            env = dict(PATH=str(p) + ':' + os.environ['PATH'], TZ='UTC', TMPDIR=str(p), TRACE=str(trace), STATE=str(p),
                       MODE=mode, DESK_LOGIN_INPUT='hid', DESK_LOGIN_UID='501', DESK_LOGIN_BRIGHTEN='0')
            env.pop('DESK_LOGIN_PROBE', None)
            env.update(env_extra(p) if callable(env_extra) else (env_extra or {}))
            argv = ['/bin/bash', str(W / 'tooling/native/desk-login.sh'), '--timeout', '300', '--secret', str(secret),
                    '--webcam-dir', str(p / 'camera'), '--now']
            if device is not None:
                argv += ['--device', device]
            if ssh is not None:
                argv += ['--ssh', ssh]
            result = subprocess.run([*argv, *extra], env=env, capture_output=True, text=True, stdin=subprocess.DEVNULL,
                                    timeout=60)
            self.files = {name: (p / name).read_text() if (p / name).is_file() else '' for name in ('trace', 'input.err')}
            self.assertEqual(result.returncode, expect, (result.stdout, result.stderr, self.hid_calls()))
            self.assertNotIn(SECRET_TEXT, result.stdout + result.stderr)
            return result

    def hid_calls(self):
        return [line[4:] for line in self.files['trace'].splitlines() if line.startswith('hid ')]

    def ssh_calls(self):
        calls, current = [], None
        for line in self.files['trace'].splitlines():
            if line == 'ssh':
                current = []
                calls.append(current)
            elif current is not None and not line.startswith(('hid ', 'camera ')):
                current.append(line)
        return calls

    def test_device_and_ssh_reach_the_chosen_tablet(self):
        result = self.run_case('ready')
        prefix = f'--device {DEVICE} '
        calls = self.hid_calls()
        self.assertEqual(calls[-5:], [prefix + 'status', prefix + 'key shift', prefix + 'key cmd+a', prefix + 'key backspace',
                                      prefix + 'type --stdin --enter'])
        self.assertTrue(all(call.startswith(prefix) for call in calls), calls)
        self.assertEqual(calls.count(prefix + 'type --stdin --enter'), 1)
        remote = self.ssh_calls()
        self.assertEqual(len(remote), 2)      # --now: the state before typing, then the proof after it
        for call in remote:      # the fake's own name is not in its "$@"
            self.assertEqual(call, ['-i', 'fixture-key', '-o', 'BatchMode=yes', 'leo@tablet.test', REMOTE])
        self.assertIn('the desktop: the Finder opened (new PID and console user confirmed)', result.stdout)
        self.assertNotIn('/tmp/tssh', self.files['trace'])

    def test_without_device_the_hid_command_is_unchanged(self):
        self.run_case('ready', device=None)
        self.assertEqual(self.hid_calls()[-4:], ['key shift', 'key cmd+a', 'key backspace', 'type --stdin --enter'])

    def test_desktop_is_left_alone(self):
        result = self.run_case('already')
        self.assertIn('Finder runs already and console user confirmed (screen not locked)', result.stdout)
        self.assertEqual([call for call in self.hid_calls() if ' type ' in call or ' key ' in call], [])

    def test_failed_transport_types_nothing(self):
        result = self.run_case('nossh', expect=2)
        self.assertEqual([call for call in self.hid_calls() if not call.endswith(' status')], [])
        self.assertIn('input or session state unavailable; nothing typed', result.stderr)

    def test_state_read_through_the_callers_transport(self):
        result = self.run_case('ready', '--state', expect=4)
        self.assertIn('desk-login: state loginwindow (console uid 0, lock flag 0, SecurityAgent 1, Finder none)',
                      result.stdout)
        self.assertEqual(self.hid_calls(), [])

    def test_quoted_transport_words_and_a_split_device_are_refused(self):
        # An empty --ssh names no tablet: the desk's default transport is never taken in its place (so no test here
        # runs without --ssh: that path is the owner's /tmp/tssh).
        words = '--ssh takes whitespace-separated plain words'
        cases = [(dict(ssh="sshto 'leo@tablet.test'"), words), (dict(ssh='sshto $KEY leo@tablet.test'), words),
                 (dict(ssh='sshto a\\b'), words), (dict(ssh=''), '--ssh takes the ssh command for the chosen tablet'),
                 (dict(device='one two'), '--device takes one port path')]
        for options, message in cases:
            with self.subTest(**options):
                result = self.run_case('refused', expect=2, **options)
                self.assertEqual(self.hid_calls(), [])
                self.assertEqual(self.ssh_calls(), [])
                self.assertIn('desk-login: ' + message, result.stderr)

    def test_input_stderr_is_withheld_unless_a_file_is_named(self):
        # piano-input's stderr can echo typed data: it never joins the script's own diagnostics, which a caller logs.
        result = self.run_case('echoerr')
        self.assertNotIn(SECRET_TEXT, result.stderr)
        self.assertIn('password and Return sent for attempt 1', result.stdout)
        self.run_case('echoerr', env_extra=lambda p: {'DESK_LOGIN_INPUT_ERR': str(p / 'input.err')})
        self.assertEqual(self.files['input.err'], SECRET_TEXT + '\n')

    def test_a_refused_key_stops_before_the_password(self):
        result = self.run_case('nokey', expect=2)
        self.assertEqual(self.hid_calls(), ['--device ' + DEVICE + ' status', '--device ' + DEVICE + ' key shift'])
        self.assertEqual(result.stdout.count('non-text wake sent'), 0)
        self.assertIn('desk-login: the HID port did not take key shift', result.stderr)


if __name__ == '__main__':
    unittest.main()
