#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests of piano-battery-saver (docs/policy.md section 4.2).

The real script runs under /bin/sh (and /bin/dash where present) against stub tools on PATH (pmset, mdutil, launchctl, stat, id,
dscl, pgrep, taskpolicy, notifyutil, sysctl, sleep, logger) and a scratch root (PIANO_USERLAND_ROOT). Never calls the host's
mdutil, launchctl or taskpolicy. Every test also checks the unit's limits: no persistent launchd override, no signal tool, no
pmset or sysctl write (the CPU/GPU performance mode is not this unit's), mdutil only as -s / -i on / -i off.
"""
import os
import plistlib
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
AGENT = HERE / 'piano-battery-saver.sh'
SHELLS = [s for s in ('/bin/sh', '/bin/dash') if Path(s).exists()]
FORBIDDEN = ('launchctl enable', 'launchctl disable', 'launchctl bootout', 'launchctl remove', 'launchctl unload', 'pmset -a',
             'pmset -b', 'pmset -c', 'pmset displaysleepnow', 'sysctl -w', 'killall', 'pkill', 'mdutil -E', 'mdutil -X', 'mdutil -a',
             'mdutil -d')
LOG = 'printf "%s\\n" "$(basename "$0") $*" >> "$MODEL/calls"\n'
STUBS = {
    'pmset': '[ "$1 $2" = "-g batt" ] && cat "$MODEL/batt"\nexit 0\n',
    'mdutil': '''key=$(printf %s "$3$2" | tr / _)
case "$1" in
  -s) key=$(printf %s "$2" | tr / _); if [ "$(cat "$MODEL/md/$key" 2>/dev/null)" = on ]; then echo "$2:"; echo "	Indexing enabled. "; else echo "$2:"; echo "	Indexing disabled."; fi ;;
  -i) key=$(printf %s "$3" | tr / _); [ -e "$MODEL/md-fail-$2" ] && exit 1; echo "$2" > "$MODEL/md/$key" ;;
esac
exit 0
''',
    'launchctl': '[ -e "$MODEL/launchctl-fail" ] && exit 3\nexit 0\n',
    'stat': 'cat "$MODEL/console-user"\n',
    'id': 'case "$1" in -u) echo 501 ;; -g) echo 20 ;; esac\n',
    'dscl': 'echo "NFSHomeDirectory: /Users/user"\n',
    'pgrep': 'cat "$MODEL/pgrep/$2" 2>/dev/null\nexit 0\n',
    'taskpolicy': 'exit 0\n',
    'notifyutil': 'n=$(cat "$MODEL/events" 2>/dev/null || echo 0)\ni=0\nwhile [ "$i" -lt "$n" ]; do echo "com.apple.system.powersources.source 0"; i=$((i+1)); done\nexit 0\n',
    'sysctl': 'echo "{ sec = 1000, usec = 0 } Thu Jan  1 00:16:40 1970"\n',
    'sleep': 'if [ -e "$MODEL/after-sleep-batt" ]; then cp "$MODEL/after-sleep-batt" "$MODEL/batt"; fi\nexit 0\n',
    'logger': 'exit 0\n',
    'chown': 'exit 0\n',
}
AERIAL = plistlib.dumps({'AllSpacesAndDisplays': {'Desktop': {'Content': {'Choices': [
    {'Provider': 'com.apple.wallpaper.choice.aerials', 'Files': [], 'Configuration': b'aerial-config'}]}}}}, fmt=plistlib.FMT_BINARY)
STILL = plistlib.dumps({'AllSpacesAndDisplays': {'Desktop': {'Content': {'Choices': [
    {'Provider': 'com.apple.wallpaper.choice.image', 'Files': [{'relative': 'file:///System/Library/CoreServices/DefaultDesktop.heic'}]}]}}}},
    fmt=plistlib.FMT_BINARY)
USERS = plistlib.dumps({'AllSpacesAndDisplays': {'Desktop': {'Content': {'Choices': [
    {'Provider': 'com.apple.wallpaper.choice.image', 'Files': [{'relative': 'file:///Users/user/Pictures/mine.png'}]}]}}}},
    fmt=plistlib.FMT_BINARY)
BATTERY = "Now drawing from 'Battery Power'\n -InternalBattery-0 (id=1)\t71%; discharging; 5:00 remaining present: true\n"
AC = "Now drawing from 'AC Power'\n -InternalBattery-0 (id=1)\t97%; AC attached; not charging present: true\n"


class Saver(unittest.TestCase):
    shell = SHELLS[0]

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='piano-saver-test.'))
        self.root, self.model, self.bin = self.tmp / 'root', self.tmp / 'model', self.tmp / 'bin'
        for d in (self.root, self.model / 'md', self.model / 'pgrep', self.bin):
            d.mkdir(parents=True)
        for name, body in STUBS.items():
            p = self.bin / name
            p.write_text('#!/bin/sh\n' + LOG + body)
            p.chmod(0o755)
        self.state = self.root / 'private/var/db/piano-userland/battery-saver'
        self.store = self.root / 'Users/user/Library/Application Support/com.apple.wallpaper/Store'
        self.store.mkdir(parents=True)
        self.index = self.store / 'Index.plist'
        self.index.write_bytes(AERIAL)
        still = self.root / 'usr/local/share/piano/wallpaper'
        still.mkdir(parents=True)
        (still / 'Index.plist').write_bytes(STILL)
        (self.model / 'console-user').write_text('user\n')
        (self.model / 'md/_').write_text('off\n')                       # "/": Indexing disabled (the installed system today)
        (self.model / 'md/_System_Volumes_Data').write_text('on\n')
        self.power(BATTERY)

    def tearDown(self):
        calls = self.calls()
        for bad in FORBIDDEN:
            self.assertFalse([c for c in calls if c.startswith(bad)], bad)
        for c in calls:
            if c.startswith('pmset'):
                self.assertEqual(c, 'pmset -g batt')
            if c.startswith('sysctl'):
                self.assertEqual(c, 'sysctl -n kern.boottime')
            if c.startswith('mdutil'):
                self.assertIn(c.split()[1], ('-s', '-i'))
            if c.startswith('launchctl'):
                self.assertEqual(c, 'launchctl kickstart -k gui/501/com.apple.wallpaper.agent')
        shutil.rmtree(self.tmp)

    def power(self, text):
        (self.model / 'batt').write_text(text)

    def calls(self):
        f = self.model / 'calls'
        return f.read_text().splitlines() if f.exists() else []

    def run_agent(self, *args, env=None):
        e = {'PATH': f'{self.bin}:/usr/bin:/bin', 'MODEL': str(self.model), 'PIANO_USERLAND_ROOT': str(self.root),
             'PIANO_SAVER_NOCHOWN': '1', 'TMPDIR': str(self.tmp)}
        e.update(env or {})
        return subprocess.run([self.shell, str(AGENT), *args], env=e, capture_output=True, text=True, timeout=60)

    def md(self, volume):
        return (self.model / 'md' / volume.replace('/', '_')).read_text().strip()

    def test_battery_then_ac(self):
        self.assertEqual(self.run_agent('--event').returncode, 0)
        self.assertEqual(self.index.read_bytes(), STILL)
        self.assertEqual((self.state / 'wallpaper.501.plist').read_bytes(), AERIAL)
        self.assertEqual((self.state / 'state').read_text().strip(), 'battery')
        self.assertEqual(self.md('/System/Volumes/Data'), 'off')
        self.assertEqual(self.md('/'), 'off')
        self.assertEqual((self.state / 'spotlight.volumes').read_text(), '/System/Volumes/Data\n')
        calls = self.calls()
        self.assertEqual(calls.count('launchctl kickstart -k gui/501/com.apple.wallpaper.agent'), 1)
        self.assertNotIn('mdutil -i off /', calls)   # found disabled: not ours
        # a second battery event changes nothing
        self.run_agent('--event')
        self.assertEqual(self.calls().count('mdutil -i off /System/Volumes/Data'), 1)
        self.assertEqual(self.calls().count('launchctl kickstart -k gui/501/com.apple.wallpaper.agent'), 1)
        # external power: back, byte for byte, and only what was paused
        self.power(AC)
        self.run_agent('--event')
        self.assertEqual(self.index.read_bytes(), AERIAL)
        self.assertFalse((self.state / 'wallpaper.501.plist').exists())
        self.assertFalse((self.state / 'spotlight.volumes').exists())
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')
        self.assertEqual(self.md('/'), 'off')
        self.assertNotIn('mdutil -i on /', self.calls())
        self.assertEqual((self.state / 'state').read_text().strip(), 'ac')
        self.assertEqual(self.calls().count('launchctl kickstart -k gui/501/com.apple.wallpaper.agent'), 2)

    def test_still_choice_is_never_touched(self):
        self.index.write_bytes(USERS)
        self.run_agent('--event')
        self.assertEqual(self.index.read_bytes(), USERS)
        self.assertFalse((self.state / 'wallpaper.501.plist').exists())
        self.assertFalse([c for c in self.calls() if c.startswith('launchctl')])
        self.power(AC)
        self.run_agent('--event')
        self.assertEqual(self.index.read_bytes(), USERS)

    def test_user_changed_wallpaper_on_battery(self):
        self.run_agent('--event')
        self.index.write_bytes(USERS)
        self.power(AC)
        self.run_agent('--event')
        self.assertEqual(self.index.read_bytes(), USERS)
        self.assertFalse((self.state / 'wallpaper.501.plist').exists())

    def test_no_console_user_or_login_window(self):
        for user in ('root', 'loginwindow', '_mbsetupuser'):
            (self.model / 'console-user').write_text(user + '\n')
            self.run_agent('--event')
            self.assertEqual(self.index.read_bytes(), AERIAL)
            self.run_agent('--restore')

    def test_kill_switch(self):
        self.state.mkdir(parents=True)
        (self.state / 'off').write_text('')
        self.run_agent('--event')
        self.assertEqual(self.index.read_bytes(), AERIAL)
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')
        self.assertNotEqual(self.run_agent('--apply').returncode, 0)
        (self.state / 'off').unlink()
        self.run_agent('--event')
        self.assertEqual(self.index.read_bytes(), STILL)
        (self.state / 'off').write_text('')
        self.run_agent('--event')                      # still on battery: the switch puts everything back
        self.assertEqual(self.index.read_bytes(), AERIAL)
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')
        self.assertEqual((self.state / 'state').read_text().strip(), 'ac')

    def test_conf_switches(self):
        self.state.mkdir(parents=True)
        (self.state / 'conf').write_text('spotlight=0\n')
        self.run_agent('--event')
        self.assertEqual(self.index.read_bytes(), STILL)
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')
        self.assertFalse([c for c in self.calls() if c.startswith('mdutil')])
        self.run_agent('--restore')
        (self.state / 'conf').write_text('wallpaper = 0\nspotlight=1\n')
        self.run_agent('--event')
        self.assertEqual(self.index.read_bytes(), AERIAL)
        self.assertEqual(self.md('/System/Volumes/Data'), 'off')

    def test_defer_list(self):
        self.run_agent('--event')
        self.assertFalse([c for c in self.calls() if c.startswith('taskpolicy')])   # no list by default
        self.run_agent('--restore')
        (self.state / 'defer').write_text('# measured 2026-xx\nphotoanalysisd\nmediaanalysisd\n')
        (self.model / 'pgrep/photoanalysisd').write_text('411\n')
        self.run_agent('--event')
        self.assertIn('taskpolicy -b -p 411', self.calls())
        self.assertEqual((self.state / 'deferred.pids').read_text(), '411 photoanalysisd\n')
        self.power(AC)
        self.run_agent('--event')
        self.assertIn('taskpolicy -B -p 411', self.calls())
        self.assertFalse((self.state / 'deferred.pids').exists())

    def test_defer_pid_reused_is_left_alone(self):
        (self.state).mkdir(parents=True)
        (self.state / 'defer').write_text('suggestd\n')
        (self.model / 'pgrep/suggestd').write_text('500\n')
        self.run_agent('--event')
        (self.model / 'pgrep/suggestd').write_text('777\n')    # it restarted: pid 500 is someone else now
        self.power(AC)
        self.run_agent('--event')
        self.assertNotIn('taskpolicy -B -p 500', self.calls())

    def test_mdutil_on_failure_is_retried(self):
        self.run_agent('--event')
        (self.model / 'md-fail-on').write_text('')
        self.power(AC)
        self.run_agent('--event')
        self.assertEqual((self.state / 'spotlight.volumes').read_text(), '/System/Volumes/Data\n')
        (self.model / 'md-fail-on').unlink()
        self.run_agent('--event')
        self.assertFalse((self.state / 'spotlight.volumes').exists())
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')

    def test_deferred_spotlight_init_finishes_on_ac(self):
        # Data init can finish on AC. Only the index unit can finish a pending boot-volume init.
        sdir = self.root / 'private/var/db/piano-userland/spotlight-index'
        sdir.mkdir(parents=True)
        marker = sdir / 'init.deferred'
        marker.write_text('/\n/System/Volumes/Data\n')
        (self.model / 'md/_System_Volumes_Data').write_text('off\n')
        self.power(AC)
        (self.model / 'md-fail-on').touch()
        self.run_agent('--event')
        self.assertTrue(marker.exists())
        (self.model / 'md-fail-on').unlink()
        self.run_agent('--event')
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')
        self.assertEqual(self.md('/'), 'off')
        self.assertEqual(marker.read_text(), '/\n')
        (self.model / 'md/_System_Volumes_Data').write_text('off\n')  # owner's subsequent choice
        (self.model / 'md/_').write_text('on\n')  # index unit finished the boot volume
        self.run_agent('--event')
        self.assertFalse(marker.exists())
        self.assertEqual(self.md('/System/Volumes/Data'), 'off')
        self.assertEqual(self.calls().count('mdutil -i on /System/Volumes/Data'), 2)
        self.assertNotIn('mdutil -i on /', self.calls())

    def test_legacy_pause_receipt_and_enabled_union_root(self):
        self.state.mkdir(parents=True)
        (self.state / 'spotlight.volumes').write_text('/\n/Volumes/other\n/System/Volumes/Data\n')
        (self.model / 'md/_').write_text('on\n')
        self.power(AC)
        self.assertEqual(self.run_agent().returncode, 0)
        self.assertFalse((self.state / 'spotlight.volumes').exists())
        self.assertIn('mdutil -i on /System/Volumes/Data', self.calls())
        self.assertEqual(self.run_agent('--apply', 'spotlight').returncode, 0)
        self.assertEqual(self.md('/'), 'on')
        self.assertEqual(self.md('/System/Volumes/Data'), 'off')
        for call in ('mdutil -i off /', 'mdutil -i on /', 'mdutil -i on /Volumes/other'):
            self.assertNotIn(call, self.calls())

    def test_unknown_source_keeps_what_is_in_force(self):
        self.run_agent('--event')
        self.power('')
        self.run_agent('--event')
        self.assertEqual(self.index.read_bytes(), STILL)
        self.assertEqual((self.state / 'state').read_text().strip(), 'battery')

    def test_apply_and_restore_by_hand_on_ac(self):
        self.power(AC)
        self.assertEqual(self.run_agent('--apply').returncode, 0)
        self.assertEqual(self.index.read_bytes(), STILL)
        self.assertEqual(self.md('/System/Volumes/Data'), 'off')
        self.assertIn('state battery', self.run_agent('--status').stdout)
        self.assertEqual(self.run_agent('--restore').returncode, 0)
        self.assertEqual(self.index.read_bytes(), AERIAL)
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')

    def test_apply_one_part(self):
        self.power(AC)
        self.assertEqual(self.run_agent('--apply', 'wallpaper').returncode, 0)
        self.assertEqual(self.index.read_bytes(), STILL)
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')
        self.run_agent('--restore')
        self.assertEqual(self.index.read_bytes(), AERIAL)
        self.assertEqual(self.run_agent('--apply', 'spotlight').returncode, 0)
        self.assertEqual(self.index.read_bytes(), AERIAL)
        self.assertEqual(self.md('/System/Volumes/Data'), 'off')
        self.run_agent('--event')                      # the agent's next look on external power puts it back
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')
        self.assertEqual(self.run_agent('--apply', 'bogus').returncode, 2)

    def test_agent_start_puts_back_leftovers_then_applies(self):
        self.run_agent('--event')                       # an earlier run left battery applied, then the tablet rebooted on AC
        self.power(AC)
        (self.model / 'events').write_text('0\n')
        r = self.run_agent()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.index.read_bytes(), AERIAL)
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')
        # a start on battery: put back first, then (debounced) applied again; sleep is the stub
        self.power(BATTERY)
        r = self.run_agent()
        self.assertEqual(self.index.read_bytes(), STILL)
        self.assertEqual((self.state / 'state').read_text().strip(), 'battery')
        self.assertTrue([c for c in self.calls() if c.startswith('sleep ')])

    def test_debounce_a_short_unplug_changes_nothing(self):
        (self.model / 'after-sleep-batt').write_text(AC)   # the source is back on AC when the debounce ends
        (self.model / 'events').write_text('1\n')
        r = self.run_agent()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(self.index.read_bytes(), AERIAL)
        self.assertEqual(self.md('/System/Volumes/Data'), 'on')
        self.assertFalse([c for c in self.calls() if c.startswith('mdutil -i')])

    def test_min_uptime_holds_the_first_minutes(self):
        (self.bin / 'sysctl').write_text('#!/bin/sh\n' + LOG + 'echo "{ sec = $(($(date +%s) - 20)), usec = 0 }"\n')
        (self.model / 'events').write_text('0\n')
        self.run_agent(env={'PIANO_SAVER_DEBOUNCE': '30', 'PIANO_SAVER_MIN_UP': '120'})
        sleeps = [int(c.split()[1]) for c in self.calls() if c.startswith('sleep ')]
        self.assertTrue(sleeps and 95 <= sleeps[0] <= 100, sleeps)

    def test_usage(self):
        self.assertEqual(self.run_agent('--bogus').returncode, 2)


def load_tests(loader, tests, pattern):
    suite = unittest.TestSuite()
    for shell in SHELLS:
        cls = type('Saver_' + Path(shell).name, (Saver,), {'shell': shell})
        suite.addTests(loader.loadTestsFromTestCase(cls))
    return suite


if __name__ == '__main__':
    unittest.main()
