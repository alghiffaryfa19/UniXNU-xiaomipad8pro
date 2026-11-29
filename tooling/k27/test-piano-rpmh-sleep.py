#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Apply k27 patch 0086 to scratch copies of its files and check where the DRV2 sleep / wake sets sit in the suspend.

The XNU source is read only. It must carry the k27 series through 0085 as the 27.3 line builds it (0062/0064's piano_pm.c as
built on 2026-11-12, 0082). Checked: the round trip; the new header is the host-tested copy; without piano-sleep-rpmh the
suspend is 0062's (every line of the entry and of the loop is still there in order, each new statement is behind the argument or
a policy function that returns the old value for mode 0); the flush comes after the freeze and the platform quiesce actions and
before the loop, the disarm right after the loop and before anything else, and nothing prints between the freeze and the
release of the CPUs; the parked CPUs' level and the loop's level come from the policy; a new sleep empties the table under the
window's lock; the new OID is read only and root only, machdep.piano_sleep keeps its OID; IOPMrootDomain's function sits in the
native arm64 block; a kernel without the sleep has the stubs. The decisions themselves and the register sequence:
tooling/k27/piano-pm/test_piano_rpmh_sleep_policy.c.
"""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0086-k27-piano-sleep-rpmh-the-drv2-sleep-wake-sets-and-ss3.patch'
# k27 0087 changes only the new header (the wake set's command words): applied after 0086, it gives the host-tested copy
PATCHES = [PATCH] + sorted(REPO.glob('patches/k27/0087-*.patch'))
PM, PMH, SYSCTL, ROOT = (Path('osfmk/arm64/piano_pm.c'), Path('osfmk/arm64/piano_pm.h'), Path('bsd/dev/arm64/sysctl.c'),
                         Path('iokit/Kernel/IOPMrootDomain.cpp'))
FILES = [PM, PMH, SYSCTL, ROOT]
NEW = Path('osfmk/arm64/piano_rpmh_sleep_policy.h')


def code_lines(source):
    source = re.sub(r'/\*.*?\*/', '', source, flags=re.S)
    return [' '.join(code.split()) for line in source.splitlines()
            if (code := line.partition('//')[0].strip())]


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


def added_lines(old, new):
    """The lines of NEW that are not OLD's, OLD's all being there in order."""
    it, added = iter(range(len(new))), []
    for want in old:
        for i in it:
            if new[i] == want:
                break
            added.append(new[i])
        else:
            raise AssertionError(f'line lost: {want}')
    return added + [new[i] for i in it]


class RpmhSleepTests(unittest.TestCase):
    xnu = None

    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(prefix='piano-rpmh-sleep-')
        root = Path(cls.scratch.name)
        cls.base, cls.new = {}, {}
        for f in FILES:
            data = (cls.xnu / f).read_bytes()
            cls.base[f] = data
            (root / f).parent.mkdir(parents=True, exist_ok=True)
            (root / f).write_bytes(data)
        apply = ['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all']
        for patch in PATCHES:
            subprocess.run([*apply, '--check', patch], cwd=root, check=True)
            subprocess.run([*apply, patch], cwd=root, check=True)
        for f in FILES + [NEW]:
            cls.new[f] = (root / f).read_bytes()
        reverse = root / 'reverse'
        for f in FILES + [NEW]:
            (reverse / f).parent.mkdir(parents=True, exist_ok=True)
            (reverse / f).write_bytes(cls.new[f])
        for patch in reversed(PATCHES):
            subprocess.run([*apply, '--reverse', patch], cwd=reverse, check=True)
        cls.round_trip = ({f: cls.base[f] for f in FILES}, {f: (reverse / f).read_bytes() for f in FILES},
                          (reverse / NEW).exists())
        cls.pm0 = code_lines(cls.base[PM].decode())
        cls.pm1 = code_lines(cls.new[PM].decode())

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def test_round_trip(self):
        before, after, new_left = self.round_trip
        self.assertEqual(before, after)
        self.assertFalse(new_left)

    def test_header_is_the_host_tested_copy(self):
        self.assertEqual(self.new[NEW], (REPO / 'tooling/k27/piano-pm/piano_rpmh_sleep_policy.h').read_bytes())

    def test_untouched_functions(self):
        for name in ('piano_idle_pick', 'piano_idle_do', 'piano_park_here', 'piano_sleep_level', 'piano_take_pending',
                     'piano_wake_poll', 'piano_s2idle_cancel', 'piano_cancel_take', 'piano_sleep_system_up',
                     'piano_llcc_island_now', 'piano_pm_domains_setup', 'piano_cpuidle_init', 'piano_cpuidle_enter'):
            self.assertEqual(function_body(self.pm1, name), function_body(self.pm0, name), name)

    def test_argument_is_off_by_default_and_bounded(self):
        self.assertIn('static uint32_t piano_sleep_rpmh;', self.pm1)
        init = function_body(self.pm1, 'piano_sleep_init')
        i = init.index('PE_parse_boot_argn("piano-sleep-rpmh", &piano_sleep_rpmh, sizeof(piano_sleep_rpmh));')
        self.assertEqual(init[i + 2:i + 5], ['if (piano_sleep_rpmh > 2) {', 'piano_sleep_rpmh = 0;', '}'])
        # every other line of the init is as before; what is new is the two arguments and their boot lines
        added = added_lines(function_body(self.pm0, 'piano_sleep_init'), init)
        text = ' '.join(added)
        self.assertNotIn('piano_sleep_state =', text)
        self.assertNotIn('piano_sleep_on =', text)
        for line in added:
            self.assertFalse(line.startswith('piano_pm_') or line.startswith('piano_llcc_'), line)

    def test_loop_only_counts_and_keeps_the_ping(self):
        old = function_body(self.pm0, 'piano_s2idle_loop')
        new = function_body(self.pm1, 'piano_s2idle_loop')
        added = added_lines(old, new)
        self.assertEqual(added, [
            'piano_sleep_last_ss3_asked = 0;',
            'if (piano_sleep_wdt_test == 0 || piano_sleep_wdt_test != piano_sleep_count) {',
            '}',
            'if (l == 3) {',
            'piano_sleep_last_ss3_asked++;',
            '}',
        ])
        i = new.index('if (piano_sleep_wdt_test == 0 || piano_sleep_wdt_test != piano_sleep_count) {')
        self.assertEqual(new[i + 1:i + 3], ['piano_wdt_ping();', '}'])

    def test_entry_without_the_argument_is_0062s(self):
        old = function_body(self.pm0, 'piano_s2idle_enter')
        new = function_body(self.pm1, 'piano_s2idle_enter')
        # the two statements that changed, as the policy makes them for mode 0: the suspend's own level
        old[old.index('piano_park_level = level;')] = 'piano_park_level = piano_rpmh_park_level(level, piano_sleep_rpmh);'
        old[old.index('int reason = piano_s2idle_loop(&base, cdp, pc, level, cnt0, &ipi);')] = \
            'int reason = piano_s2idle_loop(&base, cdp, pc, loop_level, cnt0, &ipi);'
        added = added_lines(old, new)
        self.assertTrue(added)
        self.assertIn('int loop_level = level;', added)
        # the calls into the new code are each behind the argument
        for call in ('piano_rpmh_precheck(n);', 'loop_level = piano_rpmh_flush_now(n, level);', 'piano_rpmh_after_wake();'):
            i = new.index(call)
            self.assertEqual(new[i - 1], 'if (piano_sleep_rpmh != 0) {', call)
        i = new.index('loop_level = piano_rpmh_flush_now(n, level);')
        # the clusters are asked again only on the way to ss3, inside the argument's block
        self.assertEqual(new[i + 1:i + 5], ['if (loop_level == 3) {', 'piano_rpmh_clusters_again(want, pc->cluster_mask);', '}', '}'])
        # the parked CPUs' counters are read (never written) before the park and after the wake
        self.assertEqual(sum('piano_park_cluster_counts(want, &' in line for line in new), 2)
        # and nothing else new stores to the suspend's state, parks, signals or touches a timer
        for line in added:
            for word in ('piano_park_frozen', 'piano_park_release', 'piano_park_signal', 'CNTV_', 'rtclock_base_abstime',
                         'ml_set_interrupts_enabled', 'thread_bind', 'piano_wdt_arm', 'piano_cancel_'):
                self.assertNotIn(word, line)

    def test_flush_after_the_freeze_disarm_right_after_the_loop_and_no_console_while_frozen(self):
        body = function_body(self.pm1, 'piano_s2idle_enter')
        frozen = body.index('piano_park_frozen = 1;')
        quiesce = body.index('quiesce();')
        flush = body.index('loop_level = piano_rpmh_flush_now(n, level);')
        loop = body.index('int reason = piano_s2idle_loop(&base, cdp, pc, loop_level, cnt0, &ipi);')
        disarm = body.index('piano_rpmh_after_wake();')
        release_key = body.index('piano_wait_power_release(&ipi);')
        active = body.index('active();')
        release = max(i for i, line in enumerate(body) if line == 'piano_park_release = 1;')
        unmask = max(i for i, line in enumerate(body) if line == 'ml_set_interrupts_enabled(istate);')
        self.assertLess(frozen, quiesce)
        self.assertLess(quiesce, flush)
        self.assertLess(flush, loop)
        self.assertLess(loop, disarm)
        self.assertLess(disarm, release_key)
        self.assertLess(disarm, active)
        self.assertLess(disarm, release)
        self.assertLess(release, unmask)
        # the clusters are asked again between the flush and the loop, by a signal to the CPUs the policy names
        again = function_body(self.pm1, 'piano_rpmh_clusters_again')
        self.assertIn('const uint32_t wakers = piano_rpmh_cluster_wakers(want, boot_cluster, cluster, MAX_CPUS);', again)
        self.assertIn('(void)cpu_signal(cpu_datap(cpu), SIGPnop, NULL, NULL);', again)
        self.assertLess(flush, body.index('piano_rpmh_clusters_again(want, pc->cluster_mask);'))
        self.assertLess(body.index('piano_rpmh_clusters_again(want, pc->cluster_mask);'), loop)
        # between the loop and the disarm only the wake's time stamp and the argument's guard
        self.assertEqual(body[loop + 1:disarm], ['const uint64_t cnt1 = piano_counter();', 'if (piano_sleep_rpmh != 0) {'])
        # the abort path (a CPU did not freeze, a driver cancelled) returns before the flush: nothing was written, nothing to disarm
        abort = body.index('if (abort_why != NULL) {', quiesce - 40)
        self.assertLess(abort, flush)
        returns = [i for i, line in enumerate(body) if line == 'return why;']
        self.assertTrue(returns and all(i < flush for i in returns))
        # no console from the freeze (the acknowledged one: past the abort's return) to the unmasking
        self.assertFalse([line for line in body[returns[-1]:unmask] if 'printf(' in line or 'panic(' in line])
        for name in ('piano_rpmh_flush_now', 'piano_rpmh_after_wake', 'piano_rpmh_gate_now', 'piano_rsc_rd', 'piano_rsc_wr',
                     'piano_rsc_pause', 'piano_rpmh_clusters_again', 'piano_idle_returns'):
            text = ' '.join(function_body(self.pm1, name))
            for word in ('printf', 'panic', 'ml_io_map', 'lock', 'thread_', 'delay('):
                self.assertNotIn(word, text, name)
        # the one line after the wake comes when the console may print again
        line = next(i for i, text in enumerate(body) if 'rpmh sets: %s%s; ss3 asked' in text)
        self.assertGreater(line, unmask)

    def test_levels_come_from_the_policy(self):
        flush = function_body(self.pm1, 'piano_rpmh_flush_now')
        self.assertEqual(flush[-1], 'return piano_rpmh_loop_level(level, piano_sleep_rpmh, reason);')
        i = flush.index('int reason = piano_rpmh_gate_now();')
        self.assertEqual(flush[i + 1:i + 4], [
            'if (reason == PIANO_FLUSH_OK) {',
            'reason = piano_rpmh_flush(&piano_drv2, &piano_rpmh_votes, piano_sleep_rpmh, &piano_rpmh_last);',
            '}',
        ])
        gate = ' '.join(function_body(self.pm1, 'piano_rpmh_gate_now'))
        # the island as read at this decision, never the override; OS-initiated mode; the stale flag
        self.assertIn('(void)piano_llcc_island_now();', gate)
        self.assertIn('reserved = os_atomic_load(&piano_llcc_live_seen, relaxed) == 1;', gate)
        self.assertNotIn('piano_llcc_override', gate)
        for field in ('.sleep_state = piano_sleep_state', '.stale = piano_rpmh_stale', '.osi = piano_osi',
                      '.psci = piano_psci_suspend_features >= 0', '.island_live = piano_llcc_live != 0',
                      '.island_now = reserved', '.mapped = piano_rsc != NULL'):
            self.assertIn(field, gate)
        after = function_body(self.pm1, 'piano_rpmh_after_wake')
        self.assertEqual(after[:3], ['if (!piano_rpmh_last.wrote) {', 'return;', '}'])
        self.assertIn('piano_rpmh_disarm_ok = piano_rpmh_sets_disarm(&piano_drv2, &piano_rpmh_disarm);', after)
        self.assertIn('piano_rpmh_stale = true;', after)

    def test_table_follows_the_window(self):
        window = function_body(self.pm1, 'piano_s2idle_cancel_window')
        take, drop = window.index('boolean_t istate = piano_cancel_lock_take();'), window.index('piano_cancel_lock_drop(istate);')
        reset = window.index('piano_rpmh_table_reset(&piano_rpmh_votes, piano_sleep_count + 1);')
        self.assertTrue(take < reset < drop)
        self.assertEqual(window[reset - 1], 'if (fresh) {')
        vote = function_body(self.pm1, 'piano_rpmh_sleep_vote')
        take, drop = vote.index('boolean_t istate = piano_cancel_lock_take();'), vote.index('piano_cancel_lock_drop(istate);')
        request = next(i for i, line in enumerate(vote) if 'piano_rpmh_vote_request(&piano_rpmh_votes, piano_sleep_rpmh != 0, '
                       'piano_cancel.window, who, addr, sleep_value,' in line)
        self.assertTrue(take < request < drop)
        self.assertFalse([line for line in vote[take:drop] if 'printf(' in line])
        self.assertEqual(vote[vote.index('if (!piano_sleep_on) {') + 1], 'return PIANO_VOTE_OFF;')

    def test_sysctls(self):
        s0 = code_lines(self.base[SYSCTL].decode())
        s1 = code_lines(self.new[SYSCTL].decode())
        i = s1.index('SYSCTL_PROC(_machdep, OID_AUTO, piano_rpmh_tcs,')
        self.assertEqual(s1[i + 1], 'CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_KERN | CTLFLAG_LOCKED,')
        handler = function_body(s1, 'sysctl_piano_rpmh_tcs SYSCTL_HANDLER_ARGS')
        self.assertEqual(handler[1:4], ['if (!kauth_cred_issuser(kauth_cred_get())) {', 'return EPERM;', '}'])
        self.assertIn('kfree_data(buf, len);', handler)
        j0, j1 = s0.index('SYSCTL_PROC(_machdep, OID_AUTO, piano_sleep,'), s1.index('SYSCTL_PROC(_machdep, OID_AUTO, piano_sleep,')
        self.assertEqual(s1[j1:j1 + 4], s0[j0:j0 + 4])
        old = function_body(s0, 'sysctl_piano_sleep SYSCTL_HANDLER_ARGS')
        new = function_body(s1, 'sysctl_piano_sleep SYSCTL_HANDLER_ARGS')
        self.assertEqual([line.replace('buf[512]', 'buf[1024]') for line in old], new)
        fmt = function_body(self.pm1, 'piano_sleep_format')
        # one more guarded field before the final newline (the guard's lines equal their neighbours': compare sorted)
        self.assertEqual(sorted(added_lines(function_body(self.pm0, 'piano_sleep_format'), fmt)),
                         sorted(['if (n < len) {', 'n += piano_rpmh_sets_line(buf + n, len - n);', '}']))
        i = fmt.index('n += piano_rpmh_sets_line(buf + n, len - n);')
        self.assertEqual(fmt[i - 3:i], ['n += piano_rpmh_line(buf + n, len - n);', '}', 'if (n < len) {'])
        self.assertEqual(fmt[i + 1:i + 4], ['}', 'if (n < len) {', 'n += (size_t)snprintf(buf + n, len - n, "\\n");'])
        self.assertEqual(function_body(self.pm1, 'piano_rpmh_sets_line')[:3],
                         ['if (piano_sleep_rpmh == 0) {', 'return (size_t)snprintf(buf, len, "; rpmh sets off");', '}'])

    def test_root_domain_function_is_native_only(self):
        r0 = self.base[ROOT].decode()
        r1 = self.new[ROOT].decode()
        self.assertNotIn('piano-rpmh-sleep-vote', r0)
        at = r1.index('functionName->isEqualTo("piano-rpmh-sleep-vote")')
        guard = r1.rindex('#if defined(XNU_VM_GUEST) && defined(__arm64__)', 0, at)
        self.assertNotIn('#endif', r1[guard:at])
        self.assertLess(r1.index('functionName->isEqualTo("piano-sleep-cancel")'), at)
        tail = r1[at:r1.index('#endif', at)]
        for answer in ('kIOReturnSuccess', 'kIOReturnUnsupported', 'kIOReturnNotReady', 'kIOReturnBusy', 'kIOReturnBadArgument',
                       'kIOReturnNoSpace', 'kIOReturnExclusiveAccess'):
            self.assertIn(answer, tail)

    def test_stubs_for_a_kernel_without_the_sleep(self):
        self.assertEqual(len([line for line in self.pm1 if line.startswith('piano_rpmh_sleep_vote(const char *owner')]), 2)
        self.assertEqual(len([line for line in self.pm1 if line == 'piano_rpmh_tcs_format(char *buf, size_t len)']), 2)
        h = code_lines(self.new[PMH].decode())
        self.assertIn('int piano_rpmh_sleep_vote(const char *owner, uint32_t addr, uint32_t sleep_value, uint32_t wake_value);', h)
        self.assertIn('size_t piano_rpmh_tcs_format(char *buf, size_t len);', h)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, help='read-only k27 XNU source through 0085, before 0086')
    args = parser.parse_args()
    RpmhSleepTests.xnu = args.xnu.resolve()
    unittest.main(argv=[__file__], verbosity=2)
