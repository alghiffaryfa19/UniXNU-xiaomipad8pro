#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Apply k27 patch 0088 to scratch copies of its files and check the platform side of macOS's scheduled wakes and dark wake.

The XNU source is read only. It must carry the k27 series through 0086 as the 27.3 line builds it. Checked on the patched source:

- the round trip, and that nothing changes without piano-sleep-sched=1 (the table refuses every write when off; the suspend's
  timer is 0062 / 0082's when no scheduled wake comes first);
- the suspend: the scheduled wake is taken at the entry before the cancel check, the loop itself is unchanged, the reason becomes
  "rtc" only through piano_sched_after, which every exit path (cancel, abort, wake) calls;
- dark-wake capability: IOPMrootDomain's scheduled-wake branch publishes the WakeType through kPowerEventPublishWakeType with the
  Maintenance / SleepService / WakeRelativeToSleep keys and never calls requestUserActive, never sets fullWakeReason or
  wranglerTickled; every other piano wake keeps 0062's full wake. The stock mechanisms it relies on are present unchanged: the
  wake's desired capability is CPU + Network unless fullWakeReason is set, the WakeType handler asks for user activity only for
  User and (without kDarkWakeFlagAlarmIsDark) Alarm, never for Maintenance or SleepService;
- re-sleep: the stock dark wake's darkWakeToSleepASAP is set at every wake and its evaluation sleeps again (privateSleepSystem
  with kIOPMSleepReasonMaintenance / SleepServiceExit), and the patch does not touch it;
- the critical shutdown: once per request, a cancel (NULL, NULL), powerd's message first, the kernel's halt (RB_HALT) only from
  the grace thread and only when the generation is unchanged;
- the two new OIDs: machdep.piano_sleep_sched read only and CTLFLAG_KERN, the test OID root-only (no CTLFLAG_ANYBODY).
The decisions themselves: tooling/k27/piano-pm/test_piano_sleep_sched_policy.c.
"""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCH = next((REPO / 'patches/k27').glob('0088-k27-piano-sleep-sched-*.patch'))
FILES = [Path('osfmk/arm64/piano_pm.c'), Path('osfmk/arm64/piano_pm.h'), Path('bsd/dev/arm64/sysctl.c'),
         Path('iokit/Kernel/IOPMrootDomain.cpp')]
NEW = Path('osfmk/arm64/piano_sleep_sched_policy.h')


def strip_comments(source):
    """C / C++ comments removed, string and character literals kept (IOPMrootDomain.cpp has "/*" inside strings)."""
    out, i, n = [], 0, len(source)
    while i < n:
        c = source[i]
        if c in '"\'':
            j = i + 1
            while j < n and source[j] != c:
                j += 2 if source[j] == '\\' else 1
            out.append(source[i:j + 1])
            i = j + 1
        elif source.startswith('/*', i):
            j = source.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append('\n' * source.count('\n', i, j))
            i = j
        elif source.startswith('//', i):
            j = source.find('\n', i)
            i = n if j < 0 else j
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def code_lines(source):
    return [' '.join(code.split()) for line in strip_comments(source).splitlines() if (code := line.strip())]


def function_body(lines, name, nth=0):
    starts = [i for i, line in enumerate(lines) if line == name or line.startswith(name + '(')]
    start = starts[nth]
    while lines[start] != '{':
        start += 1
    depth, end = 0, start
    for end in range(start, len(lines)):
        depth += lines[end].count('{') - lines[end].count('}')
        if depth == 0:
            break
    return lines[start + 1:end]


def block_after(lines, marker):
    """The lines of the brace block that opens on the line containing MARKER (from the marker to its closing brace)."""
    start = next(i for i, line in enumerate(lines) if marker in line)
    out, depth, opened = [], 0, False
    for i in range(start, len(lines)):
        line = lines[i][lines[i].index(marker):] if i == start else lines[i]
        for j, ch in enumerate(line):
            if ch == '{':
                depth += 1
                opened = True
            elif ch == '}':
                depth -= 1
                if opened and depth == 0:
                    out.append(line[:j + 1])
                    return out
        out.append(line)
    return out


class SleepSchedTests(unittest.TestCase):
    xnu = None

    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(prefix='piano-sleep-sched-')
        root = Path(cls.scratch.name)
        cls.base, cls.new = {}, {}
        for f in FILES:
            data = (cls.xnu / f).read_bytes()
            cls.base[f] = data
            (root / f).parent.mkdir(parents=True, exist_ok=True)
            (root / f).write_bytes(data)
        apply = ['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all']
        subprocess.run([*apply, '--check', PATCH], cwd=root, check=True)
        subprocess.run([*apply, PATCH], cwd=root, check=True)
        for f in FILES + [NEW]:
            cls.new[f] = (root / f).read_bytes()
        reverse = root / 'reverse'
        for f in FILES + [NEW]:
            (reverse / f).parent.mkdir(parents=True, exist_ok=True)
            (reverse / f).write_bytes(cls.new[f])
        subprocess.run([*apply, '--reverse', PATCH], cwd=reverse, check=True)
        cls.round_trip = ({f: cls.base[f] for f in FILES}, {f: (reverse / f).read_bytes() for f in FILES},
                          (reverse / NEW).exists())
        cls.pm0 = code_lines(cls.base[FILES[0]].decode())
        cls.pm1 = code_lines(cls.new[FILES[0]].decode())
        cls.rd0 = code_lines(cls.base[FILES[3]].decode())
        cls.rd1 = code_lines(cls.new[FILES[3]].decode())
        cls.sysctl1 = cls.new[FILES[2]].decode()

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def test_round_trip(self):
        before, after, new_left = self.round_trip
        self.assertEqual(before, after)
        self.assertFalse(new_left)

    def test_header_is_the_host_tested_copy(self):
        self.assertEqual(self.new[NEW], (REPO / 'tooling/k27/piano-pm/piano_sleep_sched_policy.h').read_bytes())

    def test_loop_unchanged(self):
        self.assertEqual(function_body(self.pm0, 'piano_s2idle_loop'), function_body(self.pm1, 'piano_s2idle_loop'))

    def test_entry_takes_schedule_before_cancel(self):
        body = function_body(self.pm1, 'piano_s2idle_enter')
        take = next(i for i, l in enumerate(body) if 'piano_sched_take_now(&sched_kind)' in l)
        limit = next(i for i, l in enumerate(body) if 'piano_sched_limit(timer_s, sched_s, sched_kind, &sched_first)' in l)
        cancel = next(i for i, l in enumerate(body) if 'piano_cancel_take(true, cancel_who, cancel_why)' in l)
        next_take = next(i for i, l in enumerate(body) if 'piano_sleep_next_take_now()' in l)
        self.assertLess(next_take, take)
        self.assertLess(take, limit)
        self.assertLess(limit, cancel)

    def test_every_exit_reports_the_schedule(self):
        body = function_body(self.pm1, 'piano_s2idle_enter')
        calls = [l for l in body if 'piano_sched_after(' in l]
        self.assertEqual(len(calls), 3, calls)   # cancelled before the park, aborted / cancelled in it, the wake
        loop = next(i for i, l in enumerate(body) if 'piano_s2idle_loop(&base' in l)
        after = next(i for i, l in enumerate(body) if 'piano_sched_after(reason)' in l)
        self.assertGreater(after, loop)
        assign = [l for l in body if re.search(r'\breason = PIANO_WAKE_SCHED\b', l)]
        self.assertEqual(len(assign), 1)

    def test_off_by_default(self):
        init = function_body(self.pm1, 'piano_sleep_init')
        self.assertTrue(any('"piano-sleep-sched"' in l for l in init))
        self.assertTrue(any(l.startswith('static uint32_t piano_sleep_sched_on;') for l in self.pm1))
        set_body = function_body(self.pm1, 'piano_sleep_sched_set')
        self.assertTrue(any('piano_sleep_on && piano_sleep_sched_on == 1' in l for l in set_body))
        take = function_body(self.pm1, 'piano_sched_take_now')
        self.assertTrue(any('if (piano_sleep_sched_on != 1)' in l for l in take))

    def test_scheduled_wake_is_dark(self):
        branch = block_after(self.rd1, 'if (piano_wake && piano_kind != 0) {')
        text = '\n'.join(branch)
        self.assertNotIn('requestUserActive', text)
        self.assertNotIn('fullWakeReason', text)
        self.assertNotIn('wranglerTickled', text)
        self.assertIn('submitPowerEvent(kPowerEventPublishWakeType, (void *) piano_type)', text)
        for key in ('gIOPMSettingMaintenanceWakeCalendarKey', 'gIOPMSettingSleepServiceWakeCalendarKey',
                    'gIOPMSettingDebugWakeRelativeKey'):
            self.assertIn(key, text)
        self.assertIn('claimSystemWakeEvent(this, kIOPMWakeEventSource, "rtc", NULL)', text)

    def test_other_piano_wakes_stay_full(self):
        branch = block_after(self.rd1, '} else if (piano_wake) {')
        text = '\n'.join(branch)
        self.assertIn('requestUserActive(this, piano_name)', text)
        self.assertIn('fullWakeReason = kFullWakeReasonLocalUser', text)

    def test_stock_dark_wake_mechanisms_unchanged(self):
        # the wake's capability: CPU + Network, Graphics / Audio only with a full wake reason
        start0 = function_body(self.rd0, 'IOPMrootDomain::handleOurPowerChangeStart')
        start1 = function_body(self.rd1, 'IOPMrootDomain::handleOurPowerChangeStart')
        self.assertEqual(start0, start1)
        i = start1.index('_desiredCapability = kIOPMSystemCapabilityCPU | kIOPMSystemCapabilityNetwork;')
        self.assertEqual(start1[i + 1], 'if (kFullWakeReasonNone != fullWakeReason) {')
        # the WakeType handler: user activity only for User and an Alarm without kDarkWakeFlagAlarmIsDark
        disp0 = function_body(self.rd0, 'IOPMrootDomain::dispatchPowerEvent')
        disp1 = function_body(self.rd1, 'IOPMrootDomain::dispatchPowerEvent')
        self.assertEqual(disp0, disp1)
        case = block_after(disp1, 'if ((arg0 == gIOPMWakeTypeUserKey) ||')
        ua = [l for l in case if 'requestUserActive' in l]
        self.assertEqual(ua, ['requestUserActive(this, "WakeTypeUser");', 'requestUserActive(this, "WakeTypeAlarm");'])
        maint = case.index('} else if (arg0 == gIOPMSettingMaintenanceWakeCalendarKey) {')
        self.assertEqual(case[maint + 1], 'wakeType = kIOPMRootDomainWakeTypeMaintenance;')
        alarm = case.index('} else if (arg0 == gIOPMSettingDebugWakeRelativeKey) {')
        self.assertEqual(case[alarm + 1], 'if (!(gDarkWakeFlags & kDarkWakeFlagAlarmIsDark)) {')

    def test_stock_resleep_unchanged(self):
        pol0 = function_body(self.rd0, 'IOPMrootDomain::evaluatePolicy')
        pol1 = function_body(self.rd1, 'IOPMrootDomain::evaluatePolicy')
        self.assertEqual(pol0, pol1)
        text = '\n'.join(pol1)
        self.assertIn('if (darkWakeToSleepASAP ||', text)
        self.assertIn('newSleepReason = kIOPMSleepReasonMaintenance;', text)
        self.assertIn('newSleepReason = kIOPMSleepReasonSleepServiceExit;', text)
        self.assertIn('privateSleepSystem(newSleepReason);', text)
        done = function_body(self.rd1, 'IOPMrootDomain::powerChangeDone')
        self.assertIn('darkWakeToSleepASAP = true;', done)

    def test_critical_shutdown(self):
        thread = function_body(self.rd1, 'piano_crit_halt_thread')
        self.assertEqual(sum('reboot_kernel(PIANO_RB_HALT, gPianoCritMessage)' in l for l in thread), 1)
        gens = [i for i, l in enumerate(thread) if 'if (gen != gPianoCritGen) {' in l]
        halt = next(i for i, l in enumerate(thread) if 'reboot_kernel(' in l)
        self.assertEqual(len(gens), 2)
        self.assertTrue(all(g < halt for g in gens))
        self.assertTrue(any('#define PIANO_RB_HALT 0x08' in l for l in self.rd1))
        cpf = function_body(self.rd1, 'IOPMrootDomain::callPlatformFunction')
        crit = block_after(cpf, 'else if (functionName && functionName->isEqualTo("piano-critical-shutdown")) {')
        text = '\n'.join(crit)
        self.assertIn('if (param1 == NULL && param2 == NULL) {', text)
        self.assertIn('OSCompareAndSwap(0, 1, &gPianoCritActive)', text)
        self.assertIn('messageClients(kIOPMMessageRequestSystemShutdown);', text)
        self.assertLess(text.index('messageClients(kIOPMMessageRequestSystemShutdown);'), text.index('kernel_thread_start('))
        self.assertNotIn('reboot_kernel', text)
        # only these two places know reboot_kernel
        self.assertEqual(sum('reboot_kernel(' in l for l in self.rd1), 2)   # the declaration and the thread's call

    def test_sysctls(self):
        self.assertRegex(self.sysctl1, r'SYSCTL_PROC\(_machdep, OID_AUTO, piano_sleep_sched,\s*CTLTYPE_STRING \| CTLFLAG_RD \| '
                                       r'CTLFLAG_KERN \| CTLFLAG_LOCKED,')
        m = re.search(r'SYSCTL_PROC\(_machdep, OID_AUTO, piano_sleep_sched_test,\s*([^,]+),', self.sysctl1)
        self.assertIsNotNone(m)
        self.assertNotIn('ANYBODY', m.group(1))
        self.assertIn('CTLFLAG_RW', m.group(1))

    def test_reason_names(self):
        self.assertTrue(any('"rtc",' in l for l in self.pm1))
        self.assertIn(b'#define PIANO_WAKE_SCHED        10', self.new[FILES[1]])
        self.assertTrue(any('static uint64_t piano_sleep_reasons[12];' == l for l in self.pm1))


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('xnu', type=Path, help='a k27 XNU source through 0086 (read only)')
    args, rest = parser.parse_known_args()
    SleepSchedTests.xnu = args.xnu
    unittest.main(argv=[__file__, *rest], verbosity=2)


if __name__ == '__main__':
    main()
